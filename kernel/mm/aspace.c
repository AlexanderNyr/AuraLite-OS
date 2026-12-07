/* aspace.c — address-space object reference accounting.
 *
 * The object is the only reference-counting authority for a user address
 * space.  The small global lock protects reference transitions and aggregate
 * diagnostics; the per-object vma_lock protects VMA metadata independently.
 * This translation unit stays allocator/paging-independent for host tests.
 */

#include <stddef.h>
#include <stdint.h>

#include "kernel/mm/aspace.h"
#include "kernel/lib/atomic_compat.h"
#if !defined(__STDC_HOSTED__) || !__STDC_HOSTED__
#include "kernel/arch/arch.h"
#endif

static volatile uint8_t ref_lock;
static uint64_t live_spaces;
static uint64_t shared_spaces;
static uint64_t last_puts;
static uint64_t double_puts;

/* The hosted unit-test build has no privilege to mask interrupts.  Kernel
 * builds are freestanding and must save/disable local IRQs before taking this
 * global lock: otherwise a timer preemption can suspend its owner while a
 * same-CPU task spins forever on the lock. */
static uint64_t aspace_lock(void) {
#if !defined(__STDC_HOSTED__) || !__STDC_HOSTED__
    uint64_t irq_flags = (uint64_t)arch_irq_save();
#else
    uint64_t irq_flags = 0;
#endif
    while (__sync_lock_test_and_set(&ref_lock, 1)) {
#if !defined(__STDC_HOSTED__) || !__STDC_HOSTED__
        arch_cpu_relax();
#endif
    }
    return irq_flags;
}

static void aspace_unlock(uint64_t irq_flags) {
    __sync_lock_release(&ref_lock);
#if !defined(__STDC_HOSTED__) || !__STDC_HOSTED__
    arch_irq_restore((arch_irqflags_t)irq_flags);
#else
    (void)irq_flags;
#endif
}

int address_space_init(address_space_t *as, uint64_t pml4_phys) {
    if (!as || pml4_phys == 0 || (pml4_phys & 0xFFFULL) != 0)
        return -1;

    /* Caller owns fresh, unpublished storage.  Initialize every field before
     * publishing the initial reference in the accounting critical section. */
    as->pml4_phys = pml4_phys;
    as->refs = 0;
    as->vma_lock = (spinlock_t)SPINLOCK_UNLOCKED;
    as->vma_list = NULL;
    as->mmap_next = 0;               /* allocator selects USER_MMAP_BASE */
    as->shm_attachments = NULL;      /* no inherited SysV SHM mappings */

    uint64_t irq_flags = aspace_lock();
    as->refs = 1;
    live_spaces++;
    aspace_unlock(irq_flags);
    return 0;
}

int address_space_get(address_space_t *as) {
    if (!as) return -1;

    uint64_t irq_flags = aspace_lock();
    if (as->refs == 0 || as->refs == UINT32_MAX) {
        aspace_unlock(irq_flags);
        return -1;
    }
    if (as->refs == 1)
        shared_spaces++;
    as->refs++;
    aspace_unlock(irq_flags);
    return 0;
}

int address_space_put_snapshot(address_space_t *as, uint32_t *refs_after) {
    if (refs_after)
        *refs_after = 0;
    if (!as)
        return 0;

    uint64_t irq_flags = aspace_lock();
    if (as->refs == 0) {
        double_puts++;
        aspace_unlock(irq_flags);
        return 0;
    }

    if (as->refs == 2)
        shared_spaces--;
    as->refs--;
    uint32_t refs = as->refs;
    if (refs == 0) {
        if (live_spaces != 0)
            live_spaces--;
        last_puts++;
    }
    aspace_unlock(irq_flags);

    if (refs_after)
        *refs_after = refs;
    return refs == 0;
}

int address_space_put(address_space_t *as) {
    return address_space_put_snapshot(as, NULL);
}

uint32_t address_space_refs(const address_space_t *as) {
    if (!as) return 0;
    uint64_t irq_flags = aspace_lock();
    uint32_t refs = as->refs;
    aspace_unlock(irq_flags);
    return refs;
}

uint64_t aspace_shared_spaces(void) {
    uint64_t irq_flags = aspace_lock();
    uint64_t v = shared_spaces;
    aspace_unlock(irq_flags);
    return v;
}

uint64_t aspace_untracked_puts(void) {
    /* There is no longer a PML4-keyed fallback table. */
    return 0;
}

uint64_t aspace_last_puts(void) {
    uint64_t irq_flags = aspace_lock();
    uint64_t v = last_puts;
    aspace_unlock(irq_flags);
    return v;
}

uint64_t aspace_double_puts(void) {
    uint64_t irq_flags = aspace_lock();
    uint64_t v = double_puts;
    aspace_unlock(irq_flags);
    return v;
}

uint64_t aspace_live_spaces(void) {
    uint64_t irq_flags = aspace_lock();
    uint64_t v = live_spaces;
    aspace_unlock(irq_flags);
    return v;
}

void aspace_reset(void) {
    /* Test helper: call only when no live address_space objects exist. */
    uint64_t irq_flags = aspace_lock();
    live_spaces = 0;
    shared_spaces = 0;
    last_puts = 0;
    double_puts = 0;
    aspace_unlock(irq_flags);
}
