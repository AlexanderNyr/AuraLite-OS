#include "kernel/arch/x86_64/mprotect.h"
#include "kernel/arch/x86_64/cpu.h"
#include "kernel/arch/x86_64/lapic.h"
#include "kernel/arch/x86_64/tlb_shootdown.h"
#include "kernel/arch/x86_64/paging.h"
#include "kernel/lib/errno.h"

#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4

static uint32_t mprotect_build_vma_flags(uint32_t old_flags, uint64_t prot) {
    uint32_t vflags = old_flags & ~(VMA_READ | VMA_WRITE | VMA_EXEC);
    /* x86 has no independent read-disable bit for a user PTE. Any
     * accessible mapping is readable, including PROT_WRITE/PROT_EXEC-only
     * requests. PROT_NONE is represented by clearing the leaf USER bit. */
    if (prot & (PROT_READ | PROT_WRITE | PROT_EXEC))
        vflags |= VMA_READ;
    if (prot & PROT_WRITE) vflags |= VMA_WRITE;
    if (prot & PROT_EXEC)  vflags |= VMA_EXEC;
    return vflags;
}

static uint64_t mprotect_build_pte_flags(uint64_t prot) {
    uint64_t pte_flags = PAGE_FLAG_PRESENT;
    if (prot != 0) pte_flags |= PAGE_FLAG_USER;
    if (prot & PROT_WRITE) pte_flags |= PAGE_FLAG_WRITABLE;
    if (!(prot & PROT_EXEC)) pte_flags |= PAGE_FLAG_NO_EXEC;
    return pte_flags;
}

/*
 * Append a piece of an existing VMA to a new list.
 * The source is not modified. vma_clone_entry() retains the backing object.
 */
static int mprotect_clone_piece(vma_t **destination,
                                const vma_t *source,
                                uint64_t start,
                                uint64_t end,
                                uint32_t flags) {
    if (!destination || !source || start >= end ||
        start < source->va_start || end > source->va_end) {
        return -EINVAL;
    }

    uint64_t delta = start - source->va_start;

    if (source->file_off > UINT64_MAX - delta)
        return -EINVAL;

    vma_t piece = *source;
    piece.va_start = start;
    piece.va_end = end;
    piece.file_off = source->file_off + delta;
    piece.flags = flags;
    piece.next = NULL;

    return vma_clone_entry(destination, &piece);
}

/*
 * Change permissions in [addr, addr + len).
 *
 * The operation is transactional:
 *  - first verify that the entire range is covered;
 *  - build a complete replacement list;
 *  - only then replace the original list.
 *
 * Caller must hold address_space::vma_lock.
 */
int mprotect_update_vma_range(vma_t **list_head,
                              uint64_t addr,
                              uint64_t len,
                              uint64_t prot) {
    if (!list_head || len == 0 ||
        (addr & (PAGE_SIZE_BYTES - 1ULL)) ||
        (len & (PAGE_SIZE_BYTES - 1ULL)) ||
        addr > UINT64_MAX - len) {
        return -EINVAL;
    }

    uint64_t end = addr + len;

    /*
     * First ensure that every address in the requested interval belongs
     * to a VMA. A gap must not result in partial permission changes.
     */
    uint64_t covered = addr;

    for (vma_t *v = *list_head; v && covered < end; v = v->next) {
        if (v->va_end <= covered)
            continue;

        if (v->va_start > covered)
            return -ENOMEM;

        if (v->va_end > covered)
            covered = v->va_end < end ? v->va_end : end;
    }

    if (covered < end)
        return -ENOMEM;

    /*
     * Construct a new complete list. Unaffected VMAs are cloned too,
     * so no original node has to be modified before allocation succeeds.
     */
    vma_t *new_list = NULL;

    for (vma_t *v = *list_head; v; v = v->next) {
        if (v->va_end <= addr || v->va_start >= end) {
            int rc = mprotect_clone_piece(&new_list, v,
                                          v->va_start, v->va_end,
                                          v->flags);
            if (rc != 0) {
                vma_free_all(&new_list);
                return rc;
            }

            continue;
        }

        uint64_t middle_start =
            v->va_start > addr ? v->va_start : addr;

        uint64_t middle_end =
            v->va_end < end ? v->va_end : end;

        /* Left fragment: old permissions. */
        if (v->va_start < middle_start) {
            int rc = mprotect_clone_piece(&new_list, v,
                                          v->va_start, middle_start,
                                          v->flags);
            if (rc != 0) {
                vma_free_all(&new_list);
                return rc;
            }
        }

        /* Middle fragment: requested permissions. */
        uint32_t middle_flags =
            mprotect_build_vma_flags(v->flags, prot);

        {
            int rc = mprotect_clone_piece(&new_list, v,
                                          middle_start, middle_end,
                                          middle_flags);
            if (rc != 0) {
                vma_free_all(&new_list);
                return rc;
            }
        }

        /* Right fragment: old permissions. */
        if (middle_end < v->va_end) {
            int rc = mprotect_clone_piece(&new_list, v,
                                          middle_end, v->va_end,
                                          v->flags);
            if (rc != 0) {
                vma_free_all(&new_list);
                return rc;
            }
        }
    }

    /* Commit only after every replacement node and backing ref exists. */
    vma_t *old_list = *list_head;
    *list_head = new_list;
    vma_free_all(&old_list);

    return 0;
}

#ifndef MPROTECT_INVLPG
#define MPROTECT_INVLPG(va) invlpg(va)
#endif

void mprotect_remap_present_pages(vma_t *list,
                                  uint64_t addr,
                                  uint64_t len,
                                  uint64_t prot) {
    if (!list || len == 0 || addr > UINT64_MAX - len)
        return;

    uint64_t end = addr + len;
    int changed = 0;

    for (uint64_t va = addr; va < end; va += PAGE_SIZE_BYTES) {
        uint64_t phys = paging_get_phys(va);
        if (!phys)
            continue;

        uint64_t old_flags = paging_get_flags(va);
        uint64_t new_flags = mprotect_build_pte_flags(prot);

        /*
         * A private page shared after fork must remain read-only while
         * it still carries the COW marker. mprotect must not turn it
         * into a writable shared physical page.
         */
        if (old_flags & PAGE_FLAG_COW) {
            new_flags &= ~PAGE_FLAG_WRITABLE;
            new_flags |= PAGE_FLAG_COW;
            if (prot & PROT_WRITE)
                new_flags |= PAGE_FLAG_COW_WRITABLE;
            else
                new_flags &= ~PAGE_FLAG_COW_WRITABLE;
        }

        /*
         * Shared writable file pages use write faults to establish
         * page-cache dirty state. Do not make them directly writable
         * through mprotect().
         */
        vma_t *v = vma_find(list, va);

        if (v &&
            (v->flags & VMA_SHARED) &&
            (v->flags & VMA_FILE) &&
            !(v->flags & VMA_SHMEM) &&
            (prot & PROT_WRITE)) {
            new_flags &= ~PAGE_FLAG_WRITABLE;
        }

        if (paging_protect(va, new_flags) == 0) {
            MPROTECT_INVLPG(va);
            changed = 1;
        }
    }

    if (changed) {
        uint64_t np = (len + PAGE_SIZE_BYTES - 1) / PAGE_SIZE_BYTES;

        if (np > 0xFFFFFFFFULL)
            np = 0;

        tlb_shootdown_range(tlb_current_asid(), addr, (uint32_t)np);
    }
}