/* kernel/proc/wait_queue.c — True blocking wait queues (H4).
 *
 * OPT_PLAN.md O4: the queue lock is taken irqsave now.  Before, every
 * acquire ran with interrupts as-found, which made waking from IRQ
 * context a latent deadlock: an IRQ landing on a CPU that already held
 * wq->lock (any wq_wait/wq_add caller) would spin on its own lock
 * forever.  The GUI compositor's pokes come from the keyboard/mouse/PIT
 * handlers, so the primitive has to be honest about IRQ callers — and
 * O7's wait4/getrandom conversions will lean on the same guarantee. */

#include "kernel/proc/wait_queue.h"
#include "kernel/arch/arch.h"
#include "drivers/timer/pit.h"   /* timer_get_ticks: the one-tick bound */
/* SELFHOST SH5c: the __sync_* spellings above are tcc macros (kernel/lib/
 * atomic_compat.h); clang keeps its builtins. */
#include "kernel/lib/atomic_compat.h"
#include "kernel/proc/scheduler.h"
#include "kernel/proc/thread.h"
#include "kernel/lib/spinlock.h"
#include "kernel/lib/string.h"
#include <stddef.h>

void wq_init(struct wait_queue *wq) {
    if (!wq) return;
    spinlock_init(&wq->lock);
    wq->head = NULL;
}

void wq_add_entry(struct wait_queue *wq, struct wq_entry *entry) {
    if (!wq || !entry) return;
    uint64_t wqfl = spinlock_acquire_irqsave(&wq->lock);
    entry->next = wq->head;
    wq->head = entry;
    spinlock_release_irqrestore(&wq->lock, wqfl);
}

void wq_remove_entry(struct wait_queue *wq, struct wq_entry *entry) {
    if (!wq || !entry) return;
    uint64_t wqfl = spinlock_acquire_irqsave(&wq->lock);
    struct wq_entry **pp = &wq->head;
    while (*pp) {
        if (*pp == entry) {
            *pp = entry->next;
            break;
        }
        pp = &(*pp)->next;
    }
    spinlock_release_irqrestore(&wq->lock, wqfl);
}

/* One bounded wait: block until a wq_wake_* claims us OR the next timer tick,
 * whichever comes first, then return so the caller re-checks its condition.
 *
 * History, because each step fixed one thing and broke another:
 *   - the original yield-poll (state = BLOCKED; sched_yield()) never really
 *     blocked: sched_yield() re-marks the caller READY, so every waiter spun
 *     through the run queue;
 *   - b254fbf (CI fix 3) made it a true block -- schedule() until woken;
 *   - 5ff22a3 (CI fix 4) went back to the yield-poll.  Callers here re-check
 *     in a loop and some of them have no waker on every path, so a true
 *     block can sleep forever;
 *   - but the yield-poll ran with whatever IRQ state the caller had, and the
 *     GUI compositor and bc_writeback_worker wait under an irqsave lock: on
 *     one CPU they polled with interrupts OFF, the PIT never fired, no
 *     timer_sleep_ms() deadline was ever reached, and every 1-CPU boot hung
 *     in r3d_demo's 50 ms frame sleep (cpumax lane, the i386-parity x86_64
 *     control lane, IL_SMP=1 cases).  With interrupts merely enabled for the
 *     poll the hang goes, but the spin becomes visible: an idle shell reads
 *     ~30 % busy (test_perf_smoke ratchet 15 %) -- the IRQ-off poll had only
 *     hidden it from the tick accounting.
 *
 * So: a real block with a one-tick sleep_deadline.  An idle machine reaches
 * hlt, a wake-up is immediate, and a waiter whose waker never comes (or came
 * before it blocked) re-checks within one tick (10 ms at the 100 Hz PIT)
 * instead of never.  The run-up to schedule() is the timer_sleep_ms() shape:
 * IRQs off, BLOCKED published before the deadline (signal_tick runs on the
 * BSP and may race us on an AP), then schedule(); the caller's IRQ state is
 * restored before its lock is retaken so an IRQ-side waker cannot spin on
 * that lock against us on this CPU.  A wq_wait_deadline() caller's earlier
 * deadline is kept. */
static void wq_wait_bounded(struct wait_queue *wq, spinlock_t *lock,
                            uint64_t deadline_ticks) {
    tcb_t *cur = sched_current();
    if (!cur) return;

    struct wq_entry entry = { cur, NULL };
    wq_add_entry(wq, &entry);

    arch_irqflags_t caller_irq = arch_irq_save();
    if (lock) spinlock_release(lock);

    /* The yield used to be the zombie-reap cadence (5ff22a3); keep it.  No
     * lock is held now, so reap with interrupts on: freeing an address space
     * may wait on a TLB-shootdown IPI, which must not meet IRQs-off here. */
    arch_irq_enable();
    thread_reap_zombies();

    uint64_t next = timer_get_ticks() + 1;
    if (deadline_ticks == 0 || deadline_ticks > next) deadline_ticks = next;

    (void)arch_irq_save();
    __atomic_store_n(&cur->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
    __atomic_store_n(&cur->sleep_deadline, deadline_ticks, __ATOMIC_RELEASE);
    schedule();
    __atomic_store_n(&cur->sleep_deadline, 0, __ATOMIC_RELEASE);

    /* Restore the caller's IRQ state BEFORE retaking its lock.  schedule()
     * may return with interrupts on; bc_writeback_worker's lock is also
     * taken by the PIT handler (bc_wake), so holding it with IRQs on lets a
     * tick on this CPU spin on it forever -- the BSP stops ticking and the
     * whole machine freezes. */
    arch_irq_restore(caller_irq);
    if (lock) spinlock_acquire(lock);

    wq_remove_entry(wq, &entry);
}

void wq_wait(struct wait_queue *wq, spinlock_t *lock) {
    if (!wq) return;
    wq_wait_bounded(wq, lock, 0);
}

void wq_wait_deadline(struct wait_queue *wq, spinlock_t *lock,
                      uint64_t deadline_ticks) {
    if (!wq) return;
    wq_wait_bounded(wq, lock, deadline_ticks);
}

/* SMP 3.2: every wake enqueue must first claim tcb.on_queue exactly once
 * (see thread.h); the waker may run on a different cpu than the woken
 * thread, which could still be mid context-switch-out. */
void wq_wake_one(struct wait_queue *wq) {
    if (!wq) return;
    uint64_t wqfl = spinlock_acquire_irqsave(&wq->lock);
    struct wq_entry *w = wq->head;
    if (w) {
        wq->head = w->next;
        tcb_t *t = w->tcb;
        if (t && t->state == THREAD_BLOCKED) {
            t->state = THREAD_READY;
            if (__sync_lock_test_and_set(&t->on_queue, 1) == 0) {
                sched_add_thread(t);
            }
        }
    }
    spinlock_release_irqrestore(&wq->lock, wqfl);
}

void wq_wake_all(struct wait_queue *wq) {
    if (!wq) return;
    uint64_t wqfl = spinlock_acquire_irqsave(&wq->lock);
    struct wq_entry *w = wq->head;
    wq->head = NULL;
    while (w) {
        tcb_t *t = w->tcb;
        if (t && t->state == THREAD_BLOCKED) {
            t->state = THREAD_READY;
            if (__sync_lock_test_and_set(&t->on_queue, 1) == 0) {
                sched_add_thread(t);
            }
        }
        w = w->next;
    }
    spinlock_release_irqrestore(&wq->lock, wqfl);
}

int wq_wake_n(struct wait_queue *wq, int n) {
    if (!wq || n <= 0) return 0;
    uint64_t wqfl = spinlock_acquire_irqsave(&wq->lock);
    int woken = 0;
    struct wq_entry *w = wq->head;
    struct wq_entry *prev = NULL;
    while (w && woken < n) {
        tcb_t *t = w->tcb;
        if (t && t->state == THREAD_BLOCKED) {
            t->state = THREAD_READY;
            if (__sync_lock_test_and_set(&t->on_queue, 1) == 0) {
                sched_add_thread(t);
            }
            if (prev) prev->next = w->next;
            else wq->head = w->next;
            woken++;
            w = w->next;
        } else {
            prev = w;
            w = w->next;
        }
    }
    spinlock_release_irqrestore(&wq->lock, wqfl);
    return woken;
}
