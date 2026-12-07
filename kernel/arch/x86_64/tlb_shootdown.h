/* tlb_shootdown.h — precise TLB shootdown (OPT_PLAN.md O5). */
#ifndef AURALITE_ARCH_X86_64_TLB_SHOOTDOWN_H
#define AURALITE_ARCH_X86_64_TLB_SHOOTDOWN_H

#include <stdint.h>

/* Ask every OTHER cpu that could hold translations of the given address
 * space to invalidate [va, va + npages * 4 KiB).
 *
 *   cr3_filter — physical PML4 of the affected address space, or 0 for
 *                a kernel-shared range (broadcast to everyone).
 *   npages     — 0 means "flush everything for that address space"
 *                (the sender touched too many scattered pages to list).
 *
 * Asynchronous: the caller must not assume remote CPUs have completed the
 * invalidation when this function returns. */
void tlb_shootdown_range(uint64_t cr3_filter, uint64_t va, uint32_t npages);

/* Synchronous variant for operations (notably fork COW publication) that
 * must not proceed until every targeted online CPU has completed its local
 * invalidation. The function temporarily enables local interrupts while
 * waiting, then restores the caller's original IF state. It MUST be called
 * from normal kernel/process context with no spinlocks held: a target CPU
 * may need to finish an interrupt-disabled critical section before it can
 * service the shootdown IPI. */
void tlb_shootdown_range_sync(uint64_t cr3_filter, uint64_t va,
                              uint32_t npages);

/* Record that a CPU has loaded a new CR3 (called from paging_switch_to
 * and the boot-time adopts) — the sender-side skip filter reads this. */
void tlb_note_cr3(uint32_t cpu_id, uint64_t cr3);

/* The current CPU's address-space id (CR3) — a hook rather than a raw
 * read_cr3() at the call sites, so host-side unit tests that compile
 * kernel code (test_mprotect.c) can stub it instead of executing a
 * privileged register read in user mode. */
uint64_t tlb_current_asid(void);

#endif /* AURALITE_ARCH_X86_64_TLB_SHOOTDOWN_H */
