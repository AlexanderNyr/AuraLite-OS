/* kernel/time.c — POSIX clocks, timers, nanosleep, itimers (P8) */

#include "kernel/time.h"
#include "drivers/timer/pit.h"
#include "kernel/lib/errno.h"
#include "kernel/proc/thread.h"
#include "kernel/proc/scheduler.h"
#include "kernel/proc/signal.h"
#include "kernel/arch/arch.h"
#include "kernel/lib/kprintf.h"
#include <stdint.h>

/* CMOS RTC ports */
#define CMOS_CMD  0x70
#define CMOS_DATA 0x71

uint64_t kernel_boot_epoch_sec = 0;

/* ---- CMOS helpers (no driver needed) ---- */
static uint8_t cmos_read(uint8_t reg) {
    outb(CMOS_CMD, 0x80 | reg);
    return inb(CMOS_DATA);
}

/* Put the index register back to a benign selector with NMI ENABLED.
 *
 * cmos_read() sets bit 7 of port 0x70, which is the NMI-disable bit, and
 * leaves it set.  Nothing in this kernel used to touch the CMOS at boot, so
 * NMI had never been switched off; doing it just before pit_init() unmasks
 * IRQ0 wedged the timer (the 1-second self-test spun forever waiting for a
 * tick that never arrived).  Leave the chip the way we found it. */
static void cmos_restore_nmi(void) {
    outb(CMOS_CMD, 0x00);
    (void)inb(CMOS_DATA);   /* complete the index/data cycle */
}

static int cmos_updating(void) {
    return cmos_read(0x0A) & 0x80;
}

static uint8_t bcd2bin(uint8_t v) {
    return ((v >> 4) * 10) + (v & 0x0F);
}

/* Read CMOS RTC and convert to Unix epoch (UTC, ignores DST) */
static uint64_t cmos_read_epoch(void) {
    /* Some virtual RTC implementations can leave the update-in-progress bit
     * asserted long enough that an unbounded early-boot spin hangs the kernel.
     * Bound the wait and fall back to reading a best-effort snapshot. */
    uint32_t spins = 1000;
    while (cmos_updating() && spins-- > 0) {
        arch_cpu_relax();
    }

    int s  = bcd2bin(cmos_read(0x00));
    int m  = bcd2bin(cmos_read(0x02));
    int h  = bcd2bin(cmos_read(0x04));
    int d  = bcd2bin(cmos_read(0x07));
    int mo = bcd2bin(cmos_read(0x08));
    int y  = bcd2bin(cmos_read(0x09)) + 2000;

    cmos_restore_nmi();

    if (s < 0 || s > 59 || m < 0 || m > 59 || h < 0 || h > 23 ||
        d < 1 || d > 31 || mo < 1 || mo > 12 || y < 1970 || y > 2099) {
        return 0;
    }

    static const int days_per_month[] = {0,31,28,31,30,31,30,31,31,30,31,30,31};

    int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));

    uint64_t days = 0;
    for (int yr = 1970; yr < y; yr++) {
        days += 365 + ((yr%4==0 && (yr%100!=0 || yr%400==0)) ? 1 : 0);
    }
    for (int mn = 1; mn < mo; mn++) {
        days += days_per_month[mn] + (mn == 2 && leap ? 1 : 0);
    }
    days += d - 1;

    return days * 86400ULL + h * 3600ULL + m * 60ULL + s;
}

void time_init_cmos(void) {
    /* cmos_read_epoch() is the "future RTC driver" this function used to
     * promise: it already bounds its update-in-progress wait (1000 relaxes,
     * then a best-effort snapshot) and already validates every field,
     * returning 0 when the RTC answers nonsense.  The stall this function
     * guarded against therefore cannot happen, and the guard was costing the
     * whole system its wall clock -- the epoch stayed 0, so every consumer
     * reported 1970.  That is what failed the W32A-2 TIME fixture:
     * "time-year" and "time-local-year" require 2020 <= year < 2100, and
     * "time-dos-back" could not round-trip because the DOS date epoch is
     * 1980, so a 1970 FILETIME has no DOS representation to come back from.
     *
     * Epoch 0 survives as the fallback for exactly the case it was written
     * for: an RTC that answers with nonsense.  Realtime still ADVANCES from
     * PIT ticks either way; this only establishes where it starts. */
    kernel_boot_epoch_sec = cmos_read_epoch();
    if (kernel_boot_epoch_sec == 0) {
        kprintf("[time] CMOS RTC epoch unavailable; using monotonic epoch 0\n");
    } else {
        kprintf("[time] CMOS RTC epoch %llu (UTC)\n",
                (unsigned long long)kernel_boot_epoch_sec);
    }
}

/* ---- clock helpers ---- */
static inline uint64_t ticks_to_ns(uint64_t ticks) {
    uint32_t freq = timer_get_frequency();
    if (freq == 0) freq = 100;
    return ticks * (1000000000ULL / freq);
}

void kernel_clock_gettime(int clockid, struct kernel_timespec *ts) {
    if (!ts) return;

    uint64_t ticks = timer_get_ticks();
    uint64_t ns    = ticks_to_ns(ticks);
    uint32_t freq  = timer_get_frequency();

    if (clockid == CLOCK_REALTIME) {
        uint64_t total_sec = kernel_boot_epoch_sec + (ticks / freq);
        uint64_t rem_ns    = ticks_to_ns(ticks % freq);
        ts->tv_sec  = (int64_t)total_sec;
        ts->tv_nsec = (int64_t)rem_ns;
    } else {
        /* MONOTONIC + fallback */
        ts->tv_sec  = (int64_t)(ns / 1000000000ULL);
        ts->tv_nsec = (int64_t)(ns % 1000000000ULL);
    }
}

void kernel_clock_getres(int clockid, struct kernel_timespec *ts) {
    (void)clockid;
    if (!ts) return;
    uint32_t freq = timer_get_frequency();
    if (freq == 0) freq = 100;

    ts->tv_sec  = 0;
    ts->tv_nsec = 1000000000L / freq;   /* 10ms @ 100Hz */
}

/* ---- nanosleep ---- */
int kernel_nanosleep(const struct kernel_timespec *req, struct kernel_timespec *rem) {
    if (!req || req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
        return -EINVAL;
    }

    uint64_t freq = timer_get_frequency();
    if (freq == 0) freq = 100;

    /* RESIDUE2 T1: a sub-tick request must still sleep — POSIX requires
     * nanosleep to suspend for AT LEAST the requested interval.  The old
     * truncating math (`nsec * freq / 1e9`) turned every sleep below one
     * tick (10 ms at 100 Hz) into 0 ticks and an instant return, which
     * silently no-op'd usleep(2ms) and let the SMP stress child burn its
     * whole wait loop before the signalling parent fired a single kill.
     * Round UP to whole ticks; any non-zero request sleeps at least one. */
    uint64_t total_ticks = (uint64_t)req->tv_sec * freq +
                           ((uint64_t)req->tv_nsec * freq + 999999999ULL) /
                               1000000000ULL;
    if (total_ticks == 0 && (req->tv_sec != 0 || req->tv_nsec != 0))
        total_ticks = 1;

    if (total_ticks == 0) return 0;

    uint64_t start = timer_get_ticks();
    uint64_t deadline = start + total_ticks;

    tcb_t *cur = sched_current();

    /* Arm the sleep deadline BEFORE any yield so signal_tick() can wake us. */
    if (cur) {
        cur->sleep_deadline = deadline;
    }

    while (timer_get_ticks() < deadline) {
        /* Check signals with interrupts disabled to close the race window
         * between the signal check and setting THREAD_BLOCKED (BUG-30). */
        arch_irqflags_t rflags = arch_irq_save();

        /* RESIDUE2 CI fix (run 92482275773): actionable signals only --
         * a pending default-ignore signal (SIGCHLD with no handler) must
         * not EINTR a nanosleep: no handler would ever run for it. */
        if (cur && signal_actionable_pending(cur)) {
            arch_irq_restore(rflags);
            cur->sleep_deadline = 0;
            cur->state = THREAD_READY;
            if (rem) {
                uint64_t now = timer_get_ticks();
                uint64_t left = (now < deadline) ? (deadline - now) : 0;
                rem->tv_sec  = (int64_t)(left / freq);
                rem->tv_nsec = (int64_t)((left % freq) * (1000000000ULL / freq));
            }
            return -EINTR;
        }

        if (cur) {
            cur->state = THREAD_BLOCKED;
        }

        schedule();   /* call directly with IRQs already off */

        arch_irq_restore(rflags);
    }

    if (cur) {
        cur->sleep_deadline = 0;
        cur->state = THREAD_READY;
    }
    return 0;
}

/* ---- gettimeofday / time ---- */
int kernel_gettimeofday(struct kernel_timeval *tv, void *tz) {
    (void)tz;
    if (!tv) return -EFAULT;

    struct kernel_timespec ts;
    kernel_clock_gettime(CLOCK_REALTIME, &ts);

    tv->tv_sec  = ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / 1000;
    return 0;
}

time_t kernel_time(time_t *t) {
    struct kernel_timespec ts;
    kernel_clock_gettime(CLOCK_REALTIME, &ts);

    if (t) *t = (time_t)ts.tv_sec;
    return (time_t)ts.tv_sec;
}

/* ---- itimer support ---- */
int kernel_getitimer(int which, struct itimer_state *val) {
    if (which < 0 || which > 2 || !val) return -EINVAL;

    tcb_t *cur = sched_current();
    if (!cur) return -ESRCH;

    val->interval_ticks = cur->itimers[which].interval_ticks;
    val->deadline_ticks = cur->itimers[which].deadline_ticks;
    return 0;
}

int kernel_setitimer(int which, const struct itimer_state *new, struct itimer_state *old) {
    if (which < 0 || which > 2 || !new) return -EINVAL;

    tcb_t *cur = sched_current();
    if (!cur) return -ESRCH;

    if (old) {
        old->interval_ticks = cur->itimers[which].interval_ticks;
        old->deadline_ticks = cur->itimers[which].deadline_ticks;
    }

    cur->itimers[which].interval_ticks = new->interval_ticks;
    cur->itimers[which].deadline_ticks = new->deadline_ticks;

    return 0;
}

/* Called from signal_tick() (PIT IRQ) for ITIMER_REAL */
void itimer_tick_real(uint64_t current_ticks) {
    tcb_t *list[64];
    int n = thread_get_all(list, 64);

    for (int i = 0; i < n; i++) {
        tcb_t *t = list[i];
        if (!t || t->state == THREAD_DEAD) continue;

        struct itimer_state *it = &t->itimers[ITIMER_REAL];
        if (it->deadline_ticks && current_ticks >= it->deadline_ticks) {
            signal_send(t, SIGALRM);

            if (it->interval_ticks) {
                it->deadline_ticks = current_ticks + it->interval_ticks;
            } else {
                it->deadline_ticks = 0; /* one-shot */
            }
        }
    }
    thread_put_all(list, n);
}

/* Called from scheduler for VIRTUAL / PROF */
void itimer_account_cpu(uint64_t ticks, int in_kernel) {
    tcb_t *cur = sched_current();
    if (!cur) return;

    cur->cpu_ticks += ticks;

    /* ITIMER_VIRTUAL: only when running in userspace */
    if (!in_kernel) {
        struct itimer_state *vit = &cur->itimers[ITIMER_VIRTUAL];
        if (vit->deadline_ticks && cur->cpu_ticks >= vit->deadline_ticks) {
            signal_send(cur, SIGVTALRM);
            if (vit->interval_ticks) {
                vit->deadline_ticks = cur->cpu_ticks + vit->interval_ticks;
            } else {
                vit->deadline_ticks = 0;
            }
        }
    }

    /* ITIMER_PROF: always (user + kernel) */
    struct itimer_state *pit = &cur->itimers[ITIMER_PROF];
    if (pit->deadline_ticks && cur->cpu_ticks >= pit->deadline_ticks) {
        signal_send(cur, SIGPROF);
        if (pit->interval_ticks) {
            pit->deadline_ticks = cur->cpu_ticks + pit->interval_ticks;
        } else {
            pit->deadline_ticks = 0;
        }
    }
}
/* R6: the time seam bodies (x86: the PIT is the tick source). */
#include "drivers/timer/pit.h"

uint64_t ktime_ticks(void)
{
    return timer_get_ticks();
}

uint32_t ktime_hz(void)
{
    return timer_get_frequency();
}
