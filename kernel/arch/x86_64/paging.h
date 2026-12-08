#ifndef AURALITE_ARCH_X86_64_PAGING_H
#define AURALITE_ARCH_X86_64_PAGING_H

#include <stdint.h>

/* The precise shootdown (OPT_PLAN O5) is the paging subsystem's SMP arm:
 * paging.c drives it and portable reapers (proc/thread.c) reach it through
 * this header rather than a second direct arch include. */
#include "kernel/arch/x86_64/tlb_shootdown.h"

struct address_space;

/* ---- Page-table entry flags (Intel SDM Vol.3, 4.3) ---- */
#define PAGE_FLAG_PRESENT  (1ULL << 0)   /* bit 0  */
#define PAGE_FLAG_WRITABLE (1ULL << 1)   /* bit 1  */
#define PAGE_FLAG_USER     (1ULL << 2)   /* bit 2  */
#define PAGE_FLAG_WRITE_THROUGH (1ULL << 3)  /* bit 3 (PWT) */
#define PAGE_FLAG_CACHE_DISABLE (1ULL << 4)  /* bit 4 (PCD) */
/* bit 7: Page Size on a PDPTE (1 GiB leaf) / PDE (2 MiB leaf).  On a 4 KiB
 * leaf PTE the very same bit position instead means PAT; this VMM never sets
 * PAT on 4 KiB leaves, so PAGE_FLAG_PS is only ever meaningful/tested on
 * PDPT/PD entries. */
#define PAGE_FLAG_PS       (1ULL << 7)
/* Software-owned PTE bits. Hardware ignores bits 9..11 in 4 KiB PTEs.
 * COW marks a private frame shared by address spaces. COW_WRITABLE records
 * whether this mapping currently has permission to write; it is meaningful
 * only while COW is set. Keeping these facts separate is required for
 * read-only private mappings that become writable through mprotect(). */
#define PAGE_FLAG_COW          (1ULL << 9)
#define PAGE_FLAG_COW_WRITABLE (1ULL << 10)
#define PAGE_FLAG_NO_EXEC  (1ULL << 63)  /* bit 63 (requires EFER.NXE) */

/*
 * Convenience flag set for mapping memory-mapped device registers (Local
 * APIC, PCI BARs, virtio MMIO, ...).  Real x86_64 CPUs require MMIO to be
 * accessed as strong-uncacheable (UC) memory -- caching it, or letting it
 * inherit a cacheable mapping, is an architecture violation.  QEMU's TCG
 * emulation does not model this and happily tolerates cacheable/oversized
 * MMIO accesses, but real silicon can raise a Machine Check Exception
 * (e.g. writing through a cached mapping of the Local APIC's own register
 * window). PCD+PWT together select the strong UC PAT entry regardless of
 * MTRR state for the default PAT layout.
 */
#define PAGE_FLAGS_MMIO (PAGE_FLAG_PRESENT | PAGE_FLAG_WRITABLE | \
                          PAGE_FLAG_NO_EXEC | PAGE_FLAG_CACHE_DISABLE | \
                          PAGE_FLAG_WRITE_THROUGH)

/* ---- Constants ---- */
#define PAGE_SIZE_BYTES  4096
#define PAGE_ADDR_MASK   0x000FFFFFFFFFF000ULL  /* physical addr field (12..51) */

/* Canonical user/ kernel split: PML4 entries 0-255 are user, 256-511 kernel. */
#define PML4_USER_TOP     256

/* ---- Index extraction from a virtual address ---- */
#define PML4_INDEX(addr) (((addr) >> 39) & 0x1FF)
#define PDPT_INDEX(addr) (((addr) >> 30) & 0x1FF)
#define PD_INDEX(addr)   (((addr) >> 21) & 0x1FF)
#define PT_INDEX(addr)   (((addr) >> 12) & 0x1FF)

/*
 * Initialise the VMM: record the current PML4 (from CR3) and enable the NX
 * (No-Execute) bit via EFER.NXE so that PAGE_FLAG_NO_EXEC is honoured.
 */
void paging_init(void);

/*
 * Map a single 4 KiB page: virt -> phys with the given flags (OR of
 * PAGE_FLAG_*).  Creates intermediate page tables (PML4e, PDPTe, PDe) as
 * needed, allocating frames from the PMM and zeroing them.
 */
void paging_map(uint64_t virt, uint64_t phys, uint64_t flags);

/*
 * Atomically install a 4 KiB mapping only if the leaf PTE is currently absent.
 *
 * Return values:
 *   1  - this call installed the mapping; ownership of the caller's PMM
 *        reference transfers to the PTE;
 *   0  - the address was already mapped; the caller still owns its PMM
 *        reference and must drop it;
 *  -1  - page-table allocation failed; the caller still owns its reference.
 *
 * Intended for demand-fault paths.  The caller must hold any higher-level
 * mapping lock (normally vma_lock); this function takes the VMM lock inside
 * that lock, preserving the vma_lock -> vm_lock ordering.
 *
 * NOTE: This is a declaration only.  The implementation belongs in paging.c,
 * where vm_lock, walk_pte() and invlpg() are visible.
 */
int paging_map_if_absent(uint64_t virt, uint64_t phys, uint64_t flags);

/* RESIDUE2 T1: map ONE 2 MiB page (a PDE with PS=1) for selected kernel
 * mappings — the large-page counterpart of paging_map().  Both addresses
 * must be 2 MiB aligned; a present leaf at this level is overwritten only
 * when it is the identical translation (idempotent re-map), otherwise the
 * caller must fall back to the 4 KiB loop (returns -1 — also for
 * misalignment or OOM for the intermediate table).  Kernel-half mappings
 * only: user space stays 4 KiB-granular by design. */
int paging_map_2m(uint64_t virt, uint64_t phys, uint64_t flags);

/* Unmap a single page (clear its PTE) and invalidate the TLB entry. */
void paging_unmap(uint64_t virt);

/* Update the flag bits of an existing mapping while preserving the physical
 * frame.  Returns 0 on success, -1 if the page is not mapped.
 */
int paging_protect(uint64_t virt, uint64_t flags);

/*
 * Translate a virtual address to its mapped physical address.
 * @returns the physical page base, or 0 if not present.
 * (0 is also the IVT frame, never mapped, so it doubles as "not present".)
 */
uint64_t paging_get_phys(uint64_t virt);

/* Return the raw leaf PTE flags for a mapped virtual address, or 0 if the
 * address is not mapped.  The physical address bits are stripped, leaving only
 * flag bits such as PRESENT/WRITABLE/USER/NX.
 */
uint64_t paging_get_flags(uint64_t virt);

/*
 * Allocate and initialise a fresh PML4 for a new process, copying the kernel
 * half (entries 256-511) from the current address space so the kernel remains
 * mapped.  @returns the physical address of the new PML4, or 0 on failure.
 * (Used by the ELF loader / process creation; untested until Phase 8.)
 */
uint64_t paging_new_address_space(void);

/* Switch CR3 to a different address space (updates the active per-CPU PML4). */
void paging_switch_to(uint64_t new_pml4_phys);

/* Update only the VMM's pml4 pointer (after a manual CR3 write). */
void paging_update_pml4_ptr(uint64_t phys);

/* Return the kernel's PML4 physical address (for switching back). */
uint64_t paging_get_kernel_pml4(void);

/* Enable the per-CPU architectural features the kernel relies on (NXE,
 * SMEP, SMAP, OSFXSR and CR0 write protection) on the CALLING cpu. */
void paging_cpu_features_init(void);

/* HW_PLAN H3: remap the framebuffer's HHDM range write-combining. */
void paging_fb_set_wc(void);

/* Clone parent_as's user-half PTE tree into an already-created, empty child
 * PML4. The caller MUST hold parent_as->vma_lock for the whole snapshot
 * transaction; this routine takes vm_lock inside it, preserving the
 * established vma_lock -> vm_lock order. The child root remains owned by
 * the caller on both success and failure, so address_space_release() can
 * unwind a partially cloned tree. All private leaves, including read-only
 * and PROT_NONE pages, are tagged COW; @parent_cow_changed reports any parent
 * PTE change, including when a later allocation fails. The caller must issue
 * the parent TLB shootdown only after releasing outer snapshot locks.
 * Returns 0 on success, -1 on failure. */
int paging_clone_user_space_locked(uint64_t child_pml4_phys,
                                   struct address_space *parent_as,
                                   int *parent_cow_changed);

/* Resolve a write-protection #PF on a private COW page. Both the PTE's
 * COW_WRITABLE state and the current VMA permissions must allow the write.
 * Returns 1 if handled and execution may resume, 0 otherwise. */
int paging_handle_cow_fault(uint64_t fault_addr, uint64_t err_code);

/* SMP stale-TLB check: returns 1 if the current address space's tables
 * already permit the access described by the page-fault error code (i.e. a
 * fault raised only because this CPU's TLB entry is stale after another CPU
 * resolved it).  The local TLB entry is invalidated before returning 1. */
int paging_user_fault_resolved(uint64_t fault_addr, uint64_t err_code);

/*
 * Free every user-half mapping (PML4 entries 0..PML4_USER_TOP-1) referenced
 * from the given PML4: all present leaf frames, including supervisor-only
 * PROT_NONE leaves, every PT/PD/PDPT table
 * backing them, and finally the PML4 frame itself.  The KERNEL half
 * (256..511) is shared across every address space and is left untouched
 * (those frames remain mapped through the kernel's master PML4).
 *
 * Safe to call on an address space that is NOT currently active.  If
 * pml4_phys equals the currently loaded CR3 the function refuses (returns
 * 0) so the caller never pulls the rug out from under itself.  Returns
 * the number of physical frames returned to the PMM.
 */
uint64_t paging_free_address_space(uint64_t pml4_phys);

/* Diagnostic counters incremented by paging_free_address_space(). */
uint64_t paging_reaped_frames_total(void);
uint64_t paging_reaped_spaces_total(void);

/* Gate self-test: map a page, verify R/W via both virt and HHDM, unmap,
 * confirm the translation is gone, then deliberately fault on the unmapped
 * address to demonstrate clean #PF handling. */
void paging_self_test(void);

#endif /* AURALITE_ARCH_X86_64_PAGING_H */