#include "kernel/mm/vma.h"
#include "kernel/mm/shmem.h"
#include "kernel/mm/slab.h"
#include "kernel/mm/page_cache.h"
#include "kernel/arch/x86_64/paging.h"
#include "kernel/mm/pmm.h"
#include "kernel/proc/scheduler.h"
#include "kernel/proc/thread.h"
#include "kernel/lib/string.h"
#include "kernel/lib/kprintf.h"
#include "kernel/lib/spinlock.h"
#include "kernel/lib/errno.h"
#include "kernel/boot_info.h"
#include "kernel/mm/aspace.h"

static slab_cache_t *vma_cache = NULL;

static void vma_retain_file(uint32_t flags, struct ofd *file) {
    if ((flags & VMA_FILE) && file) vfs_ofd_get(file);
}

static void vma_drop_file(uint32_t flags, struct ofd *file) {
    if ((flags & VMA_FILE) && file) vfs_ofd_put(file);
}

/* Acquire the backing-object reference represented by one VMA node. */
static int vma_retain_backing(uint32_t flags, struct ofd *file, int shmid) {
    if (flags & VMA_SHMEM) {
        if ((flags & VMA_FILE) || file || shmid <= 0)
            return -1;
        return shmem_get(shmid);
    }
    if ((flags & VMA_FILE) && !file)
        return -1;
    vma_retain_file(flags, file);
    return 0;
}

/* Drop exactly one backing-object reference owned by a VMA node. */
static void vma_drop_backing(uint32_t flags, struct ofd *file, int shmid) {
    if (flags & VMA_SHMEM)
        shmem_put(shmid);
    else
        vma_drop_file(flags, file);
}

static vma_t *vma_find_nolock(vma_t *list, uint64_t va) {
    vma_t *curr = list;
    while (curr) {
        if (va >= curr->va_start && va < curr->va_end)
            return curr;
        curr = curr->next;
    }
    return NULL;
}

/*
 * Link a VMA into the sorted list.
 *
 * The caller must serialize the destination list: the owning
 * address_space::vma_lock for a live list, or exclusive ownership for a
 * detached scratch list. Rejects overlaps with either neighbour; adjacent
 * VMAs are allowed.
 */
static int vma_link_sorted(vma_t **list_head, vma_t *node) {
    if (!list_head || !node || node->va_start >= node->va_end)
        return -EINVAL;

    vma_t **link = list_head;
    vma_t *prev = NULL;

    while (*link && (*link)->va_start < node->va_start) {
        prev = *link;
        link = &(*link)->next;
    }

    if (prev && prev->va_end > node->va_start)
        return -EINVAL;

    if (*link && node->va_end > (*link)->va_start)
        return -EINVAL;

    node->next = *link;
    *link = node;
    return 0;
}

static uint64_t vma_align_up(uint64_t value) {
    if (value > UINT64_MAX - 4095ULL)
        return 0;

    return (value + 4095ULL) & ~4095ULL;
}

int vma_range_is_free(vma_t *list, uint64_t start, uint64_t end) {
    if (start >= end ||
        (start & 4095ULL) ||
        (end & 4095ULL))
        return 0;

    for (vma_t *v = list; v; v = v->next) {
        if (v->va_start >= end)
            break;

        if (v->va_end > start)
            return 0;
    }

    for (uint64_t va = start; va < end; va += 4096ULL) {
        if (paging_get_phys(va) != 0)
            return 0;

        if (end - va <= 4096ULL)
            break;
    }

    return 1;
}

static uint64_t vma_find_free_range_between(vma_t *list,
                                            uint64_t start,
                                            uint64_t limit,
                                            uint64_t len) {
    uint64_t candidate = vma_align_up(start);
    if (!candidate)
        return 0;

    while (candidate <= limit && len <= limit - candidate) {
        uint64_t end = candidate + len;
        vma_t *overlap = NULL;

        for (vma_t *v = list; v; v = v->next) {
            if (v->va_end <= candidate)
                continue;

            if (v->va_start >= end)
                break;

            overlap = v;
            break;
        }

        if (overlap) {
            candidate = vma_align_up(overlap->va_end);
            if (!candidate)
                return 0;
            continue;
        }

        uint64_t next_candidate = 0;

        for (uint64_t va = candidate; va < end; va += 4096ULL) {
            if (paging_get_phys(va) != 0) {
                next_candidate = va + 4096ULL;
                break;
            }

            if (end - va <= 4096ULL)
                break;
        }

        if (!next_candidate)
            return candidate;

        candidate = vma_align_up(next_candidate);
        if (!candidate)
            return 0;
    }

    return 0;
}

uint64_t vma_find_free_range(vma_t *list, uint64_t hint, uint64_t len,
                             uint64_t min, uint64_t max) {
    if (len == 0 ||
        (len & 4095ULL) ||
        (min & 4095ULL) ||
        (max & 4095ULL) ||
        min >= max ||
        len > max - min)
        return 0;

    uint64_t first = hint;

    if (first < min || first >= max)
        first = min;

    first = vma_align_up(first);
    if (!first || first < min || first >= max)
        first = min;

    uint64_t result =
        vma_find_free_range_between(list, first, max, len);

    if (result)
        return result;

    if (first > min)
        return vma_find_free_range_between(list, min, first, len);

    return 0;
}

static void fill_page(uint64_t phys, void *arg) {
    struct {
        struct ofd *file;
        uint64_t offset;
        uint32_t flags;
    } *ctx = arg;

    if (!ctx) return;
    if (ctx->flags & VMA_FILE) {
        vfs_read_at_phys(ctx->file, ctx->offset, phys, 4096);
    } else {
        uint64_t hhdm = boot_get_hhdm_offset();
        memset((void *)(uintptr_t)(hhdm + phys), 0, 4096);
    }
}

void vma_init(void) {
    if (!vma_cache)
        vma_cache = slab_create("vma", sizeof(vma_t), 0);
}

vma_t *vma_alloc(void) {
    if (!vma_cache) vma_init();
    return (vma_t *)slab_alloc(vma_cache);
}

void vma_free(vma_t *v) {
    if (!vma_cache) vma_init();
    slab_free(vma_cache, v);
}

vma_t *vma_find(vma_t *list, uint64_t va) {
    return vma_find_nolock(list, va);
}

int vma_insert(vma_t **list_head, uint64_t start, uint64_t end,
               uint32_t flags, struct ofd *file, uint64_t file_off) {
    if (!list_head ||
        start >= end ||
        (start & 4095ULL) ||
        (end & 4095ULL) ||
        (flags & VMA_SHMEM) ||
        ((flags & VMA_FILE) && !file) ||
        (!(flags & VMA_FILE) && file) ||
        ((flags & VMA_FILE) && (flags & VMA_ANON)) ||
        file_off > UINT64_MAX - (end - start)) {
        return -EINVAL;
    }

    vma_t *new_vma = vma_alloc();
    if (!new_vma)
        return -ENOMEM;

    new_vma->va_start = start;
    new_vma->va_end = end;
    new_vma->flags = flags;
    new_vma->file = file;
    new_vma->file_off = file_off;
    new_vma->shmid = 0;
    new_vma->next = NULL;

    vma_retain_file(flags, file);

    int rc = vma_link_sorted(list_head, new_vma);
    if (rc != 0) {
        vma_drop_backing(flags, file, 0);
        vma_free(new_vma);
        return rc;
    }

    return 0;
}

/* Insert a VMA backed by an anonymous shared-memory object. The VMA owns one
 * object reference from the moment it is linked into the list. */
int vma_insert_shmem(vma_t **list_head, uint64_t start, uint64_t end,
                     uint32_t flags, int shmid) {
    if (!list_head ||
        start >= end ||
        (start & 4095ULL) ||
        (end & 4095ULL) ||
        (flags & VMA_FILE) ||
        shmid <= 0) {
        return -EINVAL;
    }

    if (shmem_get(shmid) != 0)
        return -EINVAL;

    uint64_t object_size = shmem_size(shmid);
    if (object_size == 0 || end - start > object_size) {
        shmem_put(shmid);
        return -EINVAL;
    }

    vma_t *new_vma = vma_alloc();
    if (!new_vma) {
        shmem_put(shmid);
        return -ENOMEM;
    }

    new_vma->va_start = start;
    new_vma->va_end = end;
    new_vma->flags = flags | VMA_SHMEM | VMA_SHARED;
    new_vma->file = NULL;
    new_vma->file_off = 0;
    new_vma->shmid = shmid;
    new_vma->next = NULL;

    int rc = vma_link_sorted(list_head, new_vma);
    if (rc != 0) {
        vma_free(new_vma);
        shmem_put(shmid);
        return rc;
    }

    return 0;
}

/* Clone one complete VMA record, preserving shmid and non-zero backing
 * offsets. The caller serializes the destination list. */
int vma_clone_entry(vma_t **list_head, const vma_t *source) {
    if (!list_head ||
        !source ||
        source->va_start >= source->va_end ||
        (source->va_start & 4095ULL) ||
        (source->va_end & 4095ULL) ||
        source->file_off >
            UINT64_MAX - (source->va_end - source->va_start)) {
        return -EINVAL;
    }

    vma_t *copy = vma_alloc();
    if (!copy)
        return -ENOMEM;

    *copy = *source;
    copy->next = NULL;

    if (vma_retain_backing(copy->flags, copy->file, copy->shmid) != 0) {
        vma_free(copy);
        return -EINVAL;
    }

    int rc = vma_link_sorted(list_head, copy);
    if (rc != 0) {
        vma_drop_backing(copy->flags, copy->file, copy->shmid);
        vma_free(copy);
        return rc;
    }

    return 0;
}

/* Discard staged VMA fragments without modifying the live VMA list. */
static void vma_discard_staged(vma_t *head) {
    while (head) {
        vma_t *next = head->next;

        vma_drop_backing(head->flags, head->file, head->shmid);
        vma_free(head);

        head = next;
    }
}

int vma_remove_range(vma_t **list_head, uint64_t start, uint64_t end) {
    if (!list_head ||
        start >= end ||
        (start & 4095ULL) ||
        (end & 4095ULL)) {
        return -EINVAL;
    }

    /*
     * Phase 1: allocate and retain every replacement fragment.
     * The live list is not modified in this phase.
     */
    vma_t *staged_head = NULL;
    vma_t **staged_tail = &staged_head;
    int error = -ENOMEM;

    for (vma_t *v = *list_head; v && v->va_start < end; v = v->next) {
        if (v->va_end <= start)
            continue;

        uint64_t v_start = v->va_start;
        uint64_t v_end = v->va_end;
        uint32_t flags = v->flags;
        struct ofd *file = v->file;
        uint64_t off = v->file_off;
        int sid = v->shmid;

        int need_left = v_start < start;
        int need_right = v_end > end;

        if (need_right) {
            uint64_t delta = end - v_start;
            if (off > UINT64_MAX - delta) {
                error = -EINVAL;
                goto rollback;
            }
        }

        if (need_left) {
            vma_t *left = vma_alloc();
            if (!left)
                goto rollback;

            left->va_start = v_start;
            left->va_end = start;
            left->flags = flags;
            left->file = file;
            left->file_off = off;
            left->shmid = sid;
            left->next = NULL;

            if (vma_retain_backing(flags, file, sid) != 0) {
                vma_free(left);
                error = -EINVAL;
                goto rollback;
            }

            *staged_tail = left;
            staged_tail = &left->next;
        }

        if (need_right) {
            vma_t *right = vma_alloc();
            if (!right)
                goto rollback;

            right->va_start = end;
            right->va_end = v_end;
            right->flags = flags;
            right->file = file;
            right->file_off = off + (end - v_start);
            right->shmid = sid;
            right->next = NULL;

            if (vma_retain_backing(flags, file, sid) != 0) {
                vma_free(right);
                error = -EINVAL;
                goto rollback;
            }

            *staged_tail = right;
            staged_tail = &right->next;
        }
    }

    /*
     * Phase 2: commit. The caller holds vma_lock, so the original list
     * cannot have changed since the staging pass.
     */
    vma_t *staged = staged_head;
    vma_t **link = list_head;

    while (*link) {
        vma_t *v = *link;

        if (v->va_start >= end)
            break;

        if (v->va_end <= start) {
            link = &v->next;
            continue;
        }

        int need_left = v->va_start < start;
        int need_right = v->va_end > end;

        vma_t *left = NULL;
        vma_t *right = NULL;

        if (need_left) {
            left = staged;
            staged = staged->next;
            left->next = NULL;
        }

        if (need_right) {
            right = staged;
            staged = staged->next;
            right->next = NULL;
        }

        vma_t *after = v->next;

        if (left) {
            left->next = right ? right : after;
            *link = left;

            if (right) {
                right->next = after;
                link = &right->next;
            } else {
                link = &left->next;
            }
        } else if (right) {
            right->next = after;
            *link = right;
            link = &right->next;
        } else {
            *link = after;
        }

        vma_drop_backing(v->flags, v->file, v->shmid);
        vma_free(v);
    }

    return 0;

rollback:
    vma_discard_staged(staged_head);
    return error;
}

void vma_free_all(vma_t **list_head) {
    if (!list_head) return;
    vma_t *curr = *list_head;
    while (curr) {
        vma_t *next = curr->next;
        vma_drop_backing(curr->flags, curr->file, curr->shmid);
        vma_free(curr);
        curr = next;
    }
    *list_head = NULL;
}

__attribute__((unused)) static void vma_release_fault_snapshot(const vma_t *snapshot,
                                       int file_retained,
                                       int shmem_retained) {
    if (file_retained) vfs_ofd_put(snapshot->file);
    if (shmem_retained) shmem_put(snapshot->shmid);
}

/*
 * handle_user_page_fault() — resolve a #PF for a lazy VMA.
 * Returns 0 on success, -1 on failure (SIGSEGV).
 */
int handle_user_page_fault(uint64_t cr2, uint64_t err_code) {
    tcb_t *cur = sched_current();
    if (!cur) return -1;

    address_space_t *as = cur->aspace;
    if (!as) return -1;

    uint64_t page_va = cr2 & ~0xFFFULL;
    vma_t snapshot;
    int file_ref = 0;
    int shmem_ref = 0;

    /* Snapshot the descriptor and pin every backing object before dropping
     * vma_lock. munmap/exec can then remove the VMA without invalidating the
     * in-flight I/O or SHMEM lookup. */
    uint64_t vf = spinlock_acquire_irqsave(&as->vma_lock);
    vma_t *vma = vma_find_nolock(as->vma_list, page_va);
    if (!vma) {
        spinlock_release_irqrestore(&as->vma_lock, vf);
        return -1;
    }

    snapshot = *vma;
    if ((snapshot.flags & VMA_FILE) && snapshot.file) {
        vfs_ofd_get(snapshot.file);
        file_ref = 1;
    }
    if (snapshot.flags & VMA_SHMEM) {
        if (shmem_get(snapshot.shmid) != 0) {
            spinlock_release_irqrestore(&as->vma_lock, vf);
            if (file_ref) vfs_ofd_put(snapshot.file);
            return -1;
        }
        shmem_ref = 1;
    }
    spinlock_release_irqrestore(&as->vma_lock, vf);

    /* Present write/execute bits in the x86 page-fault error code describe
     * the access which must be authorised by the VMA. A plain data read is
     * rejected for PROT_NONE and write-only mappings. */
    if ((err_code & 0x02) && !(snapshot.flags & VMA_WRITE)) goto fault_fail;
    if ((err_code & 0x10) && !(snapshot.flags & VMA_EXEC))  goto fault_fail;
    if (!(err_code & (0x02 | 0x10)) && !(snapshot.flags & VMA_READ))
        goto fault_fail;

    uint64_t page_delta = page_va - snapshot.va_start;
    if (snapshot.file_off > UINT64_MAX - page_delta)
        goto fault_fail;

    uint64_t offset = snapshot.file_off + page_delta;
    uint64_t phys = 0;

    if (snapshot.flags & VMA_SHMEM) {
        if (shmem_get_or_alloc(snapshot.shmid, offset, &phys) != 0)
            goto fault_fail;
    } else if ((snapshot.flags & VMA_SHARED) &&
               (snapshot.flags & VMA_FILE)) {
        if (!snapshot.file) goto fault_fail;

        struct {
            struct ofd *file;
            uint64_t offset;
            uint32_t flags;
        } fill_ctx = { snapshot.file, offset, snapshot.flags };

        if (page_cache_get_or_alloc(snapshot.file, offset, &phys,
                                     fill_page, &fill_ctx) != 0)
            goto fault_fail;
    } else {
        phys = pmm_alloc_frame();
        if (!phys) goto fault_fail;
        if (snapshot.flags & VMA_FILE) {
            if (!snapshot.file) {
                pmm_free_frame(phys);
                goto fault_fail;
            }
            vfs_read_at_phys(snapshot.file, offset, phys, 4096);
        } else {
            uint64_t hhdm = boot_get_hhdm_offset();
            memset((void *)(uintptr_t)(hhdm + phys), 0, 4096);
        }
    }

    uint64_t pte_flags = PAGE_FLAG_PRESENT | PAGE_FLAG_USER;
    if (snapshot.flags & VMA_WRITE) pte_flags |= PAGE_FLAG_WRITABLE;
    if (!(snapshot.flags & VMA_EXEC)) pte_flags |= PAGE_FLAG_NO_EXEC;

    /* A shared writable file page is initially mapped read-only. Its first
     * store faults again and marks the page-cache entry dirty. */
    if ((snapshot.flags & VMA_SHARED) && (snapshot.flags & VMA_FILE) &&
        !(err_code & 0x02))
        pte_flags &= ~PAGE_FLAG_WRITABLE;

    /* Revalidate under vma_lock before publishing the PTE. If munmap or
     * MAP_FIXED removed/replaced this VMA while backing I/O ran, do not
     * resurrect the old mapping. Comparing logical backing offset also
     * permits a concurrent split which leaves this page in a surviving
     * fragment of the same mapping. */
    vf = spinlock_acquire_irqsave(&as->vma_lock);
    vma_t *live = vma_find_nolock(as->vma_list, page_va);
    int same = 0;
    if (live && live->flags == snapshot.flags &&
        live->file == snapshot.file && live->shmid == snapshot.shmid &&
        page_va >= live->va_start && page_va < live->va_end) {
        uint64_t live_delta = page_va - live->va_start;

        if (live->file_off <= UINT64_MAX - live_delta) {
            uint64_t live_off = live->file_off + live_delta;
            same = (live_off == offset);
        }
    }

    if (!same) {
        spinlock_release_irqrestore(&as->vma_lock, vf);
        pmm_free_frame(phys);
        goto fault_fail;
    }

    int shared_file_write =
        (err_code & 0x02) &&
        (snapshot.flags & VMA_SHARED) &&
        (snapshot.flags & VMA_FILE) &&
        (snapshot.flags & VMA_WRITE);

    /*
     * Mark dirty only after the VMA has been revalidated.
     * Do this before publishing a writable PTE, so another CPU cannot
     * write through the new mapping before the dirty state is recorded.
     */
    if (shared_file_write)
        page_cache_mark_dirty(snapshot.file, offset);

    int map_rc = paging_map_if_absent(page_va, phys, pte_flags);
    if (map_rc == 0) {
        /*
         * Another fault may have installed the mapping while this fault
         * was doing I/O or allocating its backing frame.
         */
        uint64_t existing = paging_get_phys(page_va);
        uint64_t existing_flags = paging_get_flags(page_va);

        int resolved =
            existing != 0 &&
            (existing_flags & PAGE_FLAG_PRESENT) &&
            (existing_flags & PAGE_FLAG_USER);

        /*
         * Shared mappings must resolve to the same backing frame.
         * Private anonymous/file mappings may legitimately lose a race
         * to another fault which installed its own freshly allocated page.
         */
        if (resolved &&
            (snapshot.flags & VMA_SHARED) &&
            existing != phys) {
            resolved = 0;
        }

        /*
         * A write fault must end with a writable PTE. The only mapping
         * this handler may promote is a shared writable file page, and
         * only when the existing PTE points to the same page-cache frame.
         */
        if (resolved &&
            (err_code & 0x02) &&
            !(existing_flags & PAGE_FLAG_WRITABLE)) {
            if (shared_file_write && existing == phys) {
                if (paging_protect(page_va,
                                   existing_flags | PAGE_FLAG_WRITABLE) == 0) {
                    existing_flags = paging_get_flags(page_va);
                    if (!(existing_flags & PAGE_FLAG_WRITABLE))
                        resolved = 0;
                } else {
                    resolved = 0;
                }
            } else {
                resolved = 0;
            }
        }

        /* An instruction-fetch fault cannot resume through an NX mapping. */
        if (resolved &&
            (err_code & 0x10) &&
            (existing_flags & PAGE_FLAG_NO_EXEC)) {
            resolved = 0;
        }

        spinlock_release_irqrestore(&as->vma_lock, vf);

        /* map_rc == 0 means this fault still owns its extra frame reference. */
        pmm_free_frame(phys);

        if (file_ref) vfs_ofd_put(snapshot.file);
        if (shmem_ref) shmem_put(snapshot.shmid);

        return resolved ? 0 : -1;
    }

    spinlock_release_irqrestore(&as->vma_lock, vf);
    if (map_rc < 0) pmm_free_frame(phys);
    /* map_rc == 1 transfers this PMM reference to the installed PTE. */
    if (file_ref) vfs_ofd_put(snapshot.file);
    if (shmem_ref) shmem_put(snapshot.shmid);
    return map_rc == 1 ? 0 : -1;

fault_fail:
    if (file_ref) vfs_ofd_put(snapshot.file);
    if (shmem_ref) shmem_put(snapshot.shmid);
    return -1;
}