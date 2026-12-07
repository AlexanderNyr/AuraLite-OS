/* kernel/arch/x86_64/tlb_shootdown.c — precise TLB shootdown
 * (OPT_PLAN.md O5; the pre-O5 version was Fact 4: a full CR3 reload on
 * every CPU for every shootdown, no payload, no filter).
 *
 * Shape: per-target mailboxes + asynchronous IPIs, with an acknowledged
 * barrier variant for call sites that must wait for remote invalidation.
 *
 *   - Each CPU owns a mailbox {seq, ack_seq, cr3, va, npages}. A sender
 *     takes tlb_send_lock, writes the payload, bumps seq (release), and
 *     sends a fixed IPI to that CPU. The asynchronous API then moves on;
 *     the synchronous API waits for the matching ack_seq from each target.
 *
 *   - The ordinary API remains fire-and-forget because paging_unmap()
 *     and other VM paths can send while holding vm_lock (irqsave). Waiting
 *     for an IPI from such a critical section could deadlock against a
 *     target spinning on a lock with interrupts disabled.
 *   - The synchronous API is reserved for lock-free call sites such as the
 *     post-snapshot fork barrier. It releases tlb_send_lock before waiting
 *     and temporarily enables local interrupts so two CPUs concurrently
 *     forking the same CLONE_VM address space can service each other's IPIs.
 *   - A handler snapshots its mailbox under tlb_send_lock, then drops the
 *     lock before invalidating. If one or more payloads were overwritten
 *     before the handler could snapshot them, it performs a local broadcast
 *     flush (and revokes all PCID NOFLUSH generations) before acknowledging
 *     the newest sequence. That covers every lost victim, not only the last
 *     CR3 value left in the mailbox.
 *
 *   - Fixed-vector IPIs collapse in the LAPIC (one pending bit per
 *     vector), so a handler may observe seq advance by more than one:
 *     an overwritten payload. tlb_policy_decide() answers with FULL, and
 *     the handler widens that sequence-gap case to a local broadcast so
 *     every overwritten PCID victim is covered. The policy core is pure C
 *     in tlb_policy.h and host-tested.
 *
 *   - Sender-side skip (the O5 win): without PCID, loading CR3 flushes
 *     the whole TLB — so a CPU whose current CR3 is not the affected
 *     address space CANNOT hold stale entries for it, architecturally.
 *     paging_switch_to() publishes each CPU's CR3 into cpu_cr3_shadow[];
 *     the sender skips CPUs that fail the filter and counts them into
 *     tlb_ipis_skipped.  The race is benign by the same fact: a CPU
 *     switching TO the affected space mid-send performs a CR3 load,
 *     which flushes, and the sender already updated the PTEs before
 *     calling here.
 *
 * PCID (RESIDUE R11; was "recorded, deferred" here since O5): with
 * CR4.PCIDE the "CR3 switch means flush" fact dies, exactly as this
 * header predicted.  The generation scheme it called for lives in
 * pcid_policy.h/pcid.c: the sender filter asks the target's slot
 * table for a live NOFLUSH right (D-PCID-4), and the handler serves
 * non-resident victims by DE-OWNING their slot (their next entry
 * reloads CR3 with NOFLUSH=0, which flushes that PCID before any
 * stale entry could be used — no invpcid needed, the user's machine
 * has none).  On every PCID-less boot (all of TCG, measured) the
 * historical paths run bit-for-bit.
 */

/* SELFHOST SH5c: <stdatomic.h> is where tcc's __atomic_*_n macros and the
 * __ATOMIC_* memory-order constants live (clang/gcc have them as compiler
 * builtins/predefined macros and ignore the header).  Without it tcc
 * compiles __atomic_store_n as an implicit function call and dies on
 * __ATOMIC_RELEASE. */
#include <stdatomic.h>
#include "kernel/arch/x86_64/cpu.h"
#include "kernel/arch/x86_64/cpu_local.h"
#include "kernel/arch/x86_64/paging.h"
#include "kernel/arch/x86_64/lapic.h"
#include "kernel/arch/x86_64/smp.h"
#include "kernel/arch/x86_64/tlb_policy.h"
#include "kernel/arch/x86_64/tlb_shootdown.h"
#include "kernel/arch/x86_64/pcid.h"
#include "kernel/lib/kprintf.h"
#include "kernel/lib/spinlock.h"
#include "kernel/lib/perfstat.h"

#define TLB_MAX_CPUS 32

struct tlb_mailbox {
    volatile uint64_t seq;
    volatile uint64_t ack_seq;
    volatile uint64_t cr3;
    volatile uint64_t va;
    volatile uint32_t npages;
};

static struct tlb_mailbox mailboxes[TLB_MAX_CPUS];
static uint64_t last_handled[TLB_MAX_CPUS];      /* owner-CPU private   */
static volatile uint64_t cpu_cr3_shadow[TLB_MAX_CPUS];
static spinlock_t tlb_send_lock = SPINLOCK_UNLOCKED;

static inline uint32_t tlb_online_cpu_count(void) {
    uint32_t ncpus = smp_get_cpu_count();
    return ncpus > TLB_MAX_CPUS ? TLB_MAX_CPUS : ncpus;
}

uint64_t tlb_current_asid(void) {
    return read_cr3();
}

void tlb_note_cr3(uint32_t cpu_id, uint64_t cr3) {
    if (cpu_id < TLB_MAX_CPUS) {
        /* R11: normalise to the address field — with PCIDE the loaded
         * CR3 carries a PCID in [11:0]; the filters below compare
         * ADDRESS SPACES, not raw register values. */
        cpu_cr3_shadow[cpu_id] = cr3 & PCID_CR3_ADDR_MASK;
    }
}

void tlb_shootdown_range(uint64_t cr3_filter, uint64_t va, uint32_t npages) {
    uint32_t ncpus = tlb_online_cpu_count();
    if (ncpus <= 1) {
        return;
    }
    /* R11: callers pass read_cr3(), which carries PCID bits when
     * PCIDE is on; the filter compares address spaces. */
    cr3_filter &= PCID_CR3_ADDR_MASK;

    uint64_t fl = spinlock_acquire_irqsave(&tlb_send_lock);
    uint32_t me = 0;
    if (cpu_local_ready) {
        struct cpu_local *cl = get_cpu_local();
        if (cl) me = (uint32_t)cl->cpu_id;
    }

    for (uint32_t cpu = 0; cpu < ncpus; cpu++) {
        if (cpu == me) {
            continue;                   /* caller invlpg'd locally */
        }
        /* Sender filter.  Without PCID: O5's architectural fact (a CR3
         * load flushes everything).  With PCID that fact is DEAD —
         * D-PCID-4's generalisation asks the target's slot table
         * whether the victim still holds a live NOFLUSH right there
         * (owner match + current generation); resident targets are
         * always IPI'd.  Kernel broadcasts (filter 0) reach everyone
         * in both regimes. */
        int skip;
        if (pcid_active() && cr3_filter != 0) {
            skip = pcid_sender_may_skip(cpu, cr3_filter,
                                        cpu_cr3_shadow[cpu]);
        } else {
            skip = !tlb_policy_target_wanted(cr3_filter,
                                             cpu_cr3_shadow[cpu]);
        }
        if (skip) {
            perfstat_add(PERF_TLB_IPIS_SKIPPED, 1);
            continue;
        }
        struct tlb_mailbox *mb = &mailboxes[cpu];
        mb->cr3    = cr3_filter;
        mb->va     = va;
        mb->npages = npages;
        __atomic_store_n(&mb->seq, mb->seq + 1, __ATOMIC_RELEASE);
        lapic_send_ipi_fixed(smp_get_lapic_id(cpu), IPI_TLB_SHOOTDOWN_VECTOR);
    }
    spinlock_release_irqrestore(&tlb_send_lock, fl);
}

void tlb_shootdown_range_sync(uint64_t cr3_filter, uint64_t va,
                              uint32_t npages) {
    uint32_t ncpus = tlb_online_cpu_count();
    if (ncpus <= 1) {
        return;
    }

    /* Keep the exact sequence sent to each target.  A later sender may
     * publish another request in the same mailbox while we wait; the
     * handler's sequence-gap fallback flushes broadly before acknowledging
     * a coalesced sequence, so ack_seq >= wanted still proves completion. */
    uint64_t wait_seq[TLB_MAX_CPUS] = { 0 };
    uint32_t wait_mask = 0;

    cr3_filter &= PCID_CR3_ADDR_MASK;
    uint64_t fl = spinlock_acquire_irqsave(&tlb_send_lock);
    uint32_t me = 0;
    if (cpu_local_ready) {
        struct cpu_local *cl = get_cpu_local();
        if (cl) me = (uint32_t)cl->cpu_id;
    }

    for (uint32_t cpu = 0; cpu < ncpus; cpu++) {
        if (cpu == me)
            continue; /* caller already invalidated its local translations */

        int skip;
        if (pcid_active() && cr3_filter != 0) {
            skip = pcid_sender_may_skip(cpu, cr3_filter,
                                        cpu_cr3_shadow[cpu]);
        } else {
            skip = !tlb_policy_target_wanted(cr3_filter,
                                             cpu_cr3_shadow[cpu]);
        }
        if (skip) {
            perfstat_add(PERF_TLB_IPIS_SKIPPED, 1);
            continue;
        }

        struct tlb_mailbox *mb = &mailboxes[cpu];
        uint64_t seq = __atomic_load_n(&mb->seq, __ATOMIC_RELAXED) + 1;
        mb->cr3 = cr3_filter;
        mb->va = va;
        mb->npages = npages;
        __atomic_store_n(&mb->seq, seq, __ATOMIC_RELEASE);
        wait_seq[cpu] = seq;
        wait_mask |= (1u << cpu);
        lapic_send_ipi_fixed(smp_get_lapic_id(cpu), IPI_TLB_SHOOTDOWN_VECTOR);
    }
    spinlock_release_irqrestore(&tlb_send_lock, fl);

    if (wait_mask == 0)
        return; /* every other CPU was proven unable to retain this victim */

    /* The fork caller enters with IF cleared by SYSCALL.  A target CPU can
     * itself be in another fork barrier, so it must be able to take our IPI
     * while we wait.  No address-space/VMA/SHM/brk locks are held here. */
    uint64_t wait_flags = irq_save();
    __asm__ volatile ("sti" ::: "memory");
    for (uint32_t cpu = 0; cpu < ncpus; cpu++) {
        if (!(wait_mask & (1u << cpu)))
            continue;
        uint64_t wanted = wait_seq[cpu];
        struct tlb_mailbox *mb = &mailboxes[cpu];
        while (!tlb_policy_seq_reached(
                   __atomic_load_n(&mb->ack_seq, __ATOMIC_ACQUIRE), wanted)) {
            __asm__ volatile ("pause" ::: "memory");
        }
    }

    /* irq_restore() only enables IF; explicitly put IF back to zero when
     * the caller was originally in an interrupt-disabled syscall path. */
    if (wait_flags & 0x200ULL)
        irq_restore(wait_flags);
    else
        __asm__ volatile ("cli" ::: "memory");
}

void ipi_tlb_shootdown_handler(void) {
    uint32_t me = 0;
    if (cpu_local_ready) {
        struct cpu_local *cl = get_cpu_local();
        if (cl) me = (uint32_t)cl->cpu_id;
    }
    struct tlb_mailbox *mb = &mailboxes[me % TLB_MAX_CPUS];

    /* Serialize only the mailbox snapshot with publishers.  The sender
     * releases this lock immediately after programming/sending, and the
     * handler drops it before executing INVLPG/CR3 operations. */
    uint64_t mb_flags = spinlock_acquire_irqsave(&tlb_send_lock);
    uint64_t seq = __atomic_load_n(&mb->seq, __ATOMIC_ACQUIRE);
    uint64_t previous = last_handled[me % TLB_MAX_CPUS];
    enum tlb_action act = tlb_policy_decide(seq, previous,
                                            mb->npages, TLB_INVLPG_MAX);
    uint64_t va = mb->va;
    uint32_t n = mb->npages;
    uint64_t victim = mb->cr3;          /* already address-normalised */
    int sequence_gap = tlb_policy_sequence_gap(seq, previous);
    spinlock_release_irqrestore(&tlb_send_lock, mb_flags);

    if (act != TLB_ACT_SPURIOUS) {
        /* A sequence gap means one or more payloads were overwritten.  A
         * victim-specific full flush is insufficient with PCID: an older
         * victim may be non-resident but still own a live NOFLUSH slot.
         * Broadcast revokes every cached NOFLUSH right on this CPU. */
        if (sequence_gap) {
            act = TLB_ACT_FULL;
            victim = 0;
        }

        if (!pcid_active()) {
            if (act == TLB_ACT_RANGED) {
                for (uint32_t i = 0; i < n; i++) {
                    invlpg(va + (uint64_t)i * 4096ULL);
                }
                perfstat_add(PERF_TLB_SHOOTDOWNS_RANGED, 1);
            } else {
                /* Full flush: reload CR3. */
                uint64_t cr3;
                __asm__ volatile ("mov %%cr3, %0; mov %0, %%cr3"
                                  : "=r"(cr3) :: "memory");
                perfstat_add(PERF_TLB_SHOOTDOWNS_FULL, 1);
            }
        } else {
            /* R11: with PCIDE, invlpg and a CR3 reload only reach the
             * CURRENT pcid.  Three victims, three actions:
             *   kernel broadcast (victim 0): serve the current pcid
             *     the narrow/full way, revoke everyone else's NOFLUSH
             *     (their next entry flushes their pcid before use);
             *   the current address space: the historical action is
             *     exactly right;
             *   a non-resident space: nothing we can invalidate
             *     directly without invpcid (the user's machine has
             *     none) — de-own its slot, forcing its next entry
             *     FRESH.  Cheaper than any flush and sound by
             *     pcid_policy.h's fact 1. */
            uint64_t cur = read_cr3() & PCID_CR3_ADDR_MASK;
            if (act == TLB_ACT_RANGED) {
                if (victim == 0 || victim == cur) {
                    for (uint32_t i = 0; i < n; i++) {
                        invlpg(va + (uint64_t)i * 4096ULL);
                    }
                    if (victim == 0) {
                        pcid_local_gen_bump();
                    }
                } else {
                    pcid_local_deown(victim);
                }
                perfstat_add(PERF_TLB_SHOOTDOWNS_RANGED, 1);
            } else {
                if (victim == 0 || victim == cur) {
                    uint64_t cr3;
                    __asm__ volatile ("mov %%cr3, %0; mov %0, %%cr3"
                                      : "=r"(cr3) :: "memory");
                    if (victim == 0) {
                        pcid_local_gen_bump();
                    }
                } else {
                    pcid_local_deown(victim);
                }
                perfstat_add(PERF_TLB_SHOOTDOWNS_FULL, 1);
            }
        }
        last_handled[me % TLB_MAX_CPUS] = seq;
        /* Publish completion only after all local invalidation work (and
         * any PCID de-own/generation update) has finished. */
        __atomic_store_n(&mb->ack_seq, seq, __ATOMIC_RELEASE);
    }
    lapic_eoi();
}
