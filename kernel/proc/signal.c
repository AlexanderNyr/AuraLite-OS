/*
 * signal.c — POSIX.1-2017 signal subsystem (P4 core).
 *
 * Delivery model: a signal becomes "pending" (a bit in tcb_t::sig_pending) when
 * sent.  It is delivered only at a return-to-user boundary with interrupts
 * disabled (IRQ/exception return, or the syscall-exit slow path), by building a
 * signal frame on the user stack and rewriting the outgoing register frame to
 * enter the handler.  The handler "returns" through a libc trampoline that
 * invokes SYS_SIGRETURN, which restores the saved frame and sigmask atomically.
 *
 * References: POSIX.1-2017 §2.4; x86-64 SysV psABI §3.2.2 (16-byte alignment,
 * 128-byte red zone); Linux arch/x86/kernel/signal_64.c (FIX_EFLAGS, CS/SS
 * pinning, forced-default for blocked synchronous faults).
 */

#include <stdint.h>
#include "kernel/proc/signal.h"
/* SELFHOST SH5c: the __sync_* spellings above are tcc macros (kernel/lib/
 * atomic_compat.h); clang keeps its builtins. */
#include "kernel/lib/atomic_compat.h"
#include "kernel/proc/thread.h"
#include "kernel/proc/scheduler.h"
#include "kernel/proc/usercopy.h"
#include "kernel/arch/x86_64/isr.h"
#include "kernel/arch/x86_64/syscall.h"
#include "kernel/lib/errno.h"
#include "kernel/lib/kprintf.h"
#include "kernel/lib/string.h"
#include "kernel/lx/lx_sig.h"    /* LX_COMPAT L3: Linux sigaction/sigframe layouts */
#include "drivers/timer/pit.h"

#define USER_CS 0x23
#define USER_SS 0x1B

/* PIT tick rate (Hz).  alarm() converts seconds<->ticks with this. */
#define PIT_HZ  PIT_DEFAULT_FREQUENCY

/* RFLAGS bits the user is permitted to influence via sigreturn (Linux
 * FIX_EFLAGS): CF PF AF ZF SF TF DF OF RF AC.  IF/IOPL/NT/reserved are taken
 * from the kernel baseline, never from the user frame. */
#define FLAG_CF  0x00000001u
#define FLAG_PF  0x00000004u
#define FLAG_AF  0x00000010u
#define FLAG_ZF  0x00000040u
#define FLAG_SF  0x00000080u
#define FLAG_TF  0x00000100u
#define FLAG_IF  0x00000200u
#define FLAG_DF  0x00000400u
#define FLAG_OF  0x00000800u
#define FLAG_RF  0x00010000u
#define FLAG_AC  0x00040000u
#define FLAG_RESERVED1 0x00000002u   /* always 1 */
#define FIX_EFLAGS (FLAG_CF|FLAG_PF|FLAG_AF|FLAG_ZF|FLAG_SF|FLAG_TF| \
                    FLAG_DF|FLAG_OF|FLAG_RF|FLAG_AC)

/* Default action classes. */
enum { DFL_TERM, DFL_IGN, DFL_STOP, DFL_CONT };

static int default_action(int signo) {
    switch (signo) {
    case SIGCHLD: case SIGWINCH: case SIGCONT:
        return DFL_IGN;
    case SIGSTOP: case SIGTSTP: case SIGTTIN: case SIGTTOU:
        return DFL_STOP;
    default:
        return DFL_TERM;   /* HUP/INT/QUIT/ILL/ABRT/FPE/KILL/SEGV/PIPE/ALRM/TERM/... */
    }
}

/* Pick the lowest-numbered deliverable (pending & ~masked) signal, or 0. */
static int next_deliverable(tcb_t *t) {
    uint32_t deliverable = t->sig_pending & ~t->sig_mask;
    /* SIGKILL/SIGSTOP bypass the mask. */
    deliverable |= (t->sig_pending & SIG_UNCATCHABLE);
    if (!deliverable) return 0;
    for (int s = 1; s < NSIG; s++) {
        if (deliverable & sig_bit(s)) return s;
    }
    return 0;
}

void signal_send(tcb_t *target, int signo) {
    if (!target || signo < 1 || signo >= NSIG) return;

    /* POSIX 2.4.3.1 discard pairs: a stop signal discards a pending SIGCONT,
     * and SIGCONT discards every pending stop signal. */
    /* RESIDUE2 T1 (SMP sweep): sig_pending is touched from any CPU
     * (kill()/signal_send run on the SENDER's cpu), so every mutation is
     * an atomic RMW — a plain &= / |= is lost-update-prone. */
    if (signo == SIGCONT) {
        __sync_and_and_fetch(&target->sig_pending,
                             ~(sig_bit(SIGSTOP) | sig_bit(SIGTSTP) |
                               sig_bit(SIGTTIN) | sig_bit(SIGTTOU)));
    } else if (default_action(signo) == DFL_STOP) {
        __sync_and_and_fetch(&target->sig_pending, ~sig_bit(SIGCONT));
    }
    __sync_or_and_fetch(&target->sig_pending, sig_bit(signo));
    /* Q16 (pselect/ppoll): a signal that is NOT blocked by the target's
     * mask must interrupt a thread blocked in an interruptible wait
     * (select/pselect/ppoll/nanosleep/futex).  Without this, a thread
     * sleeping in select with an infinite timeout would never observe a
     * pending signal — pselect's whole point is that the mask is installed
     * atomically with the block, so the signal must be able to wake it.
     * The blocked syscall re-checks readiness and the pending set when it
     * resumes and returns -EINTR (see do_select / kernel_nanosleep).
     * RESIDUE2 CI fix (run 92482275773): only an ACTIONABLE signal wakes
     * (see signal_actionable) — an ignored or default-ignore signal
     * (SIGCHLD/SIGWINCH/SIGCONT with no handler) is dropped at delivery
     * without touching userspace, so waking for it would return -EINTR
     * from a signal no handler ever ran for. */
    if (target->state == THREAD_BLOCKED &&
        (target->sig_pending & ~target->sig_mask) &&
        signal_actionable(target, signo)) {
        target->state = THREAD_READY;
        if (__sync_lock_test_and_set(&target->on_queue, 1) == 0) {
            sched_add_thread(target);
        }
    }

    /* A stopped thread cannot deliver to itself — delivery happens at ITS
     * return-to-user boundary, which it never reaches while stopped — so the
     * sender must wake it here.  SIGCONT is the obvious case (otherwise a
     * stopped job could never receive the one signal that unstops it);
     * SIGKILL must also not wait for a voluntary continue: the thread
     * re-runs and dies in terminate_by_signal() at its next boundary,
     * before executing user code in earnest.  The pending bit stays set,
     * so a caught SIGCONT is still handed to its handler once running. */
    if ((signo == SIGCONT || signo == SIGKILL) &&
        target->state == THREAD_STOPPED) {
        target->stop_signal = 0;
        if (signo == SIGCONT) {
            /* RESIDUE2 T1: the child resumed from a real stop — a parent
             * waiting with WCONTINUED must see it reported once. */
            target->continued_notified = 1;
        }
        target->state = THREAD_READY;
        /* Same claim/enqueue protocol as the wait-queue wakers (SMP: the
         * stopped thread may still be finishing its final context save on
         * its own cpu; the picker-side parked flag covers that window). */
        if (__sync_lock_test_and_set(&target->on_queue, 1) == 0) {
            sched_add_thread(target);
        }
    }
}

int signal_caught_pending(tcb_t *t) {
    if (!t) return 0;
    uint32_t raw = __sync_fetch_and_or(&t->sig_pending, 0);
    uint32_t pend = (raw & ~t->sig_mask) | (raw & SIG_UNCATCHABLE);
    if (!pend) return 0;
    for (int sgn = 1; sgn < NSIG; sgn++) {
        if (!(pend & sig_bit(sgn))) continue;
        struct sigaction *sa = &t->sig_actions[sgn];
        if (sa->sa_handler != SIG_DFL && sa->sa_handler != SIG_IGN) return 1;
    }
    return 0;
}

/* RESIDUE2 CI fix (run 92482275773): actionable-signal predicates.
 *
 * A signal "acts on" a thread when it would run a handler, stop it, or
 * kill it.  Everything else -- an explicit SIG_IGN, or a SIG_DFL whose
 * default action is ignore (SIGCHLD/SIGWINCH/SIGCONT with no handler) --
 * is dropped at the next delivery boundary without touching userspace,
 * so it must neither WAKE a blocked thread nor EINTR one: POSIX has
 * select/pselect/nanosleep return -EINTR only when a signal handler
 * actually ran.  CI run 92482275773 lost conformtest's "pselect mask
 * blocks the signal" exactly this way: the SIGKILLed sender child's
 * exit posts SIGCHLD (DFL_IGN, no handler) one delivery slot behind a
 * final in-flight SIGUSR2; the waitpid-exit boundary delivers SIGUSR2
 * (the lower number) and leaves SIGCHLD pending, the microsecond
 * userspace gap to the next pselect carries no irq boundary that would
 * drop it, and the 300 ms timeout wake then saw sig_pending & ~sig_mask
 * nonzero -- EINTR out of a signal nobody would ever feel. */
int signal_actionable(tcb_t *t, int signo) {
    if (!t || signo < 1 || signo >= NSIG) return 0;
    if (signo == SIGKILL || signo == SIGSTOP) return 1;
    struct sigaction *sa = &t->sig_actions[signo];
    if (sa->sa_handler == SIG_IGN) return 0;
    if (sa->sa_handler == SIG_DFL) return default_action(signo) != DFL_IGN;
    return 1;
}

int signal_actionable_pending(tcb_t *t) {
    if (!t) return 0;
    uint32_t raw = __sync_fetch_and_or(&t->sig_pending, 0);
    uint32_t pend = (raw & ~t->sig_mask) | (raw & SIG_UNCATCHABLE);
    if (!pend) return 0;
    for (int s = 1; s < NSIG; s++) {
        if ((pend & sig_bit(s)) && signal_actionable(t, s)) return 1;
    }
    return 0;
}

int signal_send_group(int64_t pgid, int signo) {
    tcb_t *list[64];
    int n = thread_get_all(list, 64);
    int delivered = 0;
    for (int i = 0; i < n; i++) {
        if (!thread_has_aspace(list[i])) continue;        /* skip kernel threads */
        if (list[i]->pgid != pgid) continue;
        if (signo != 0) signal_send(list[i], signo);
        delivered = 1;
    }
    thread_put_all(list, n);
    return delivered ? 0 : -ESRCH;
}

int signal_kill(int64_t pid, int signo) {
    if (signo < 0 || signo >= NSIG) return -EINVAL;
    if (pid > 0) {
        tcb_t *t = thread_get_by_pid((uint64_t)pid);
        if (!t) return -ESRCH;
        if (signo != 0) signal_send(t, signo);   /* signo==0: existence check */
        thread_put_ref(t);
        return 0;
    }
    if (pid == 0) {
        /* Caller's own process group. */
        tcb_t *self = sched_current();
        return signal_send_group(self ? self->pgid : 0, signo);
    }
    if (pid < -1) {
        /* Process group |pid|. */
        return signal_send_group(-pid, signo);
    }
    /* pid == -1: broadcast to all user processes except the sender and init. */
    tcb_t *list[64];
    int n = thread_get_all(list, 64);
    tcb_t *self = sched_current();
    int delivered = 0;
    for (int i = 0; i < n; i++) {
        if (list[i] == self || list[i]->id == 1) continue;
        if (!thread_has_aspace(list[i])) continue;
        if (signo != 0) signal_send(list[i], signo);
        delivered = 1;
    }
    thread_put_all(list, n);
    return delivered ? 0 : -ESRCH;
}

/* ---- process groups / sessions ---- */

int64_t do_setsid(void) {
    tcb_t *t = sched_current();
    if (!t) return -EINVAL;
    /* EPERM if the caller is already a process group leader (pgid == pid). */
    if (t->pgid == (int64_t)t->id) return -EPERM;
    t->sid  = (int64_t)t->id;
    t->pgid = (int64_t)t->id;
    t->is_session_leader = 1;
    t->ctty = 0;                  /* new session has no controlling terminal */
    return (int64_t)t->id;
}

int64_t do_setpgid(int64_t pid, int64_t pgid) {
    tcb_t *self = sched_current();
    if (!self) return -EINVAL;
    if (pgid < 0) return -EINVAL;
    int pinned = (pid != 0);
    tcb_t *t = pinned ? thread_get_by_pid((uint64_t)pid) : self;
    if (!t) return -ESRCH;
    int64_t result = 0;
    /* P6a: may only setpgid on self or a direct child. */
    if (t != self && !proc_is_child(self, t)) {
        result = -EPERM;
        goto out;
    }
    /* May only change a process in the caller's own session. */
    if (t->sid != self->sid) {
        result = -EPERM;
        goto out;
    }
    /* A session leader cannot change its process group. */
    if (t->is_session_leader) {
        result = -EPERM;
        goto out;
    }
    int64_t new_pgid = (pgid == 0) ? (int64_t)t->id : pgid;
    /* If pgid != target pid, the target pgid must exist in the same session. */
    if (new_pgid != (int64_t)t->id) {
        tcb_t *list[128];
        int n = thread_get_all(list, 128);
        int found = 0;
        for (int i = 0; i < n; i++) {
            if (list[i]->pgid == new_pgid && list[i]->sid == t->sid) {
                found = 1;
                break;
            }
        }
        thread_put_all(list, n);
        if (!found) {
            result = -EPERM;
            goto out;
        }
    }
    t->pgid = new_pgid;
out:
    if (pinned) thread_put_ref(t);
    return result;
}

int64_t do_getpgid(int64_t pid) {
    tcb_t *self = sched_current();
    if (!self) return -EINVAL;
    int pinned = (pid != 0);
    tcb_t *t = pinned ? thread_get_by_pid((uint64_t)pid) : self;
    if (!t) return -ESRCH;
    int64_t pgid = t->pgid;
    if (pinned) thread_put_ref(t);
    return pgid;
}

int64_t do_getsid(int64_t pid) {
    tcb_t *self = sched_current();
    if (!self) return -EINVAL;
    int pinned = (pid != 0);
    tcb_t *t = pinned ? thread_get_by_pid((uint64_t)pid) : self;
    if (!t) return -ESRCH;
    int64_t sid = t->sid;
    if (pinned) thread_put_ref(t);
    return sid;
}

int signal_pending_current(void) {
    tcb_t *t = sched_current();
    return t ? (next_deliverable(t) != 0) : 0;
}

/* A blocking syscall loop should abort with -EINTR if a catchable, unblocked
 * signal is pending (a handler that will run on return, or a default-terminate).
 * Returns 1 if the current syscall should be interrupted. */
int signal_interrupted(void) {
    tcb_t *t = sched_current();
    if (!t) return 0;
    return next_deliverable(t) != 0;
}

void signal_tick(uint64_t now) {
    /* Fire SIGALRM on any thread whose armed deadline has elapsed. */
    tcb_t *list[64];
    int n = thread_get_all(list, 64);
    for (int i = 0; i < n; i++) {
        tcb_t *t = list[i];
        if (t->alarm_deadline != 0 && now >= t->alarm_deadline) {
            t->alarm_deadline = 0;
            signal_send(t, SIGALRM);
        }
        uint64_t sleep_deadline =
            __atomic_load_n(&t->sleep_deadline, __ATOMIC_ACQUIRE);

        if (sleep_deadline != 0 && now >= sleep_deadline) {
            __atomic_store_n(&t->sleep_deadline, 0, __ATOMIC_RELEASE);

            int state = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
            if (state == THREAD_BLOCKED) {
                __atomic_store_n(&t->state, THREAD_READY, __ATOMIC_RELEASE);

                /*
                * Remote wake: claim queue membership exactly once.
                * The thread may still be finishing its context switch on
                * another CPU; switch_parked protects the picker.
                */
                if (__sync_lock_test_and_set(&t->on_queue, 1) == 0) {
                    sched_add_thread(t);
                }
            }
        }
    }
    thread_put_all(list, n);

    /* P8: ITIMER_REAL */
    extern void itimer_tick_real(uint64_t current_ticks);
    itimer_tick_real(now);
}

unsigned do_alarm(unsigned seconds) {
    tcb_t *t = sched_current();
    if (!t) return 0;
    uint64_t now = timer_get_ticks();
    unsigned remaining = 0;
    if (t->alarm_deadline != 0 && t->alarm_deadline > now) {
        remaining = (unsigned)((t->alarm_deadline - now + (PIT_HZ - 1)) / PIT_HZ);
    }
    if (seconds == 0) {
        t->alarm_deadline = 0;            /* cancel */
    } else {
        t->alarm_deadline = now + (uint64_t)seconds * PIT_HZ;
    }
    return remaining;
}

int64_t do_pause(void) {
    /* Block until any signal is delivered, then return -EINTR (POSIX pause()).
     * Interrupts are enabled while we yield so the timer/IRQ can post signals
     * and the eventual return-to-user boundary delivers them. */
    tcb_t *t = sched_current();
    if (!t) return -EINTR;
    while (!next_deliverable(t)) {
        __asm__ volatile ("sti; hlt" ::: "memory");
        sched_yield();
    }
    return -EINTR;
}

int64_t do_sigsuspend(const sigset_t *mask) {
    tcb_t *t = sched_current();
    if (!t) return -EINTR;
    sigset_t newmask;
    if (copy_from_user(&newmask, mask, sizeof(newmask)) != 0) return -EFAULT;
    newmask &= ~SIG_UNCATCHABLE;
    sigset_t saved = t->sig_mask;
    /* Install the temporary mask and arm restore: the next handler frame built
     * for the woken signal will record @saved as its saved_mask, so sigreturn
     * restores the original mask after the handler runs (POSIX sigsuspend). */
    t->sig_mask = newmask;
    t->sig_suspend_active = 1;
    t->sig_suspend_restore = saved;
    while (!next_deliverable(t)) {
        __asm__ volatile ("sti; hlt" ::: "memory");
        sched_yield();
    }
    /* A caught pending signal is delivered at the syscall-exit boundary.  Keep
     * sig_suspend_active set and leave the temporary mask installed so
     * build_handler_frame() can record @saved in the signal frame; sigreturn
     * then restores the original mask after the handler runs.  Restoring here
     * would re-block the signal before syscall_check_signals() gets a chance to
     * build the handler frame, causing sigsuspend() to return without running
     * the handler.
     *
     * If the wakeup is for an ignored/default signal with no handler frame to
     * build, restore the original mask here instead. */
    int signo = next_deliverable(t);
    if (signo) {
        void (*h)(int) = t->sig_actions[signo].sa_handler;
        if (h != SIG_DFL && h != SIG_IGN && signo != SIGKILL && signo != SIGSTOP) {
            return -EINTR;
        }
    }
    if (t->sig_suspend_active) {
        t->sig_mask = saved;
        t->sig_suspend_active = 0;
    }
    return -EINTR;
}

/* Terminate the current thread because of an uncaught/default-terminate signal.
 * Encodes the signal in the exit code (128 + signo), matching shell convention. */
static void terminate_by_signal(int signo) {
    kprintf("[signal] terminate pid=%llu by signal %d\n",
            (unsigned long long)(sched_current() ? sched_current()->id : 0), signo);
    thread_exit_with_signal(signo);   /* records WIFSIGNALED status */
}

/* Enter THREAD_STOPPED instead of falling through to terminate_by_signal
 * (FIX_R6): the thread is taken off the scheduler — schedule() only
 * re-enqueues READY olds, so a STOPPED thread is simply not published — the
 * stop is recorded for waitpid(WUNTRACED)/WSTOPSIG, and a later SIGCONT (or
 * SIGKILL) from signal_send() re-queues it.  Runs with IRQs disabled, like
 * the nanosleep block path; after the resume we return and user space picks
 * up where it was — the stop happened at a return-to-user boundary. */
static void stop_current_thread(int signo) {
    tcb_t *t = sched_current();
    if (!t) { terminate_by_signal(signo); return; }
    kprintf("[signal] stop pid=%llu by signal %d\n",
            (unsigned long long)t->id, signo);
    t->stop_signal   = signo;
    t->stop_notified = 0;
    t->state = THREAD_STOPPED;
    uint64_t parent_pid = proc_parent_pid(t);
    if (parent_pid) {
        tcb_t *parent = thread_get_by_pid(parent_pid);
        if (parent) {
            signal_send(parent, SIGCHLD); /* SA_NOCLDSTOP is not modelled */
            thread_put_ref(parent);
        }
    }
    schedule();
}

/*
 * build_handler_frame() — common frame builder for both the IRET and syscall
 * delivery paths.  @regs is the outgoing Ring-3 register frame; on success it
 * is rewritten to enter the handler and the function returns 1.  On failure
 * (bad user stack) the process is terminated and the function does not return.
 */
/* LX_COMPAT L3: build a LINUX-shaped rt_sigframe on the user stack for an
 * lx process's caught signal.  Layout (low -> high):
 *
 *   [frame_start]     pretcode (== sa_restorer)   -- ALSO the handler's
 *   [frame_start+8]   struct lx_ucontext (936)      return address: the
 *   [.. +944]         struct lx_siginfo  (128)      handler's `ret` pops
 *                                                    pretcode and lands in
 *   frame_start % 16 == 8  (SysV: RSP%16==8 at      musl's __restore_rt,
 *   handler entry), so frame_start == handler_rsp.  which does `mov $15,
 *                                                    %eax; syscall` with
 *   rt_sigreturn then sees RSP == frame_start+8,    RSP == frame_start+8,
 *   reads the ucontext at RSP and the frame at      so the parse side is
 *   RSP-8 (musl's restorer does not touch RSP).     exactly mirrored.
 *
 * The interrupted GPRs go into uc_mcontext (Linux does not save r11 across
 * a handler), the restore mask into uc_sigmask, and the siginfo gets the
 * common prefix + SI_USER pid/uid or fault si_addr.  FPU state is NOT
 * saved/restored across an lx signal — the L3 ladder apps are terminal
 * programs that never touch the FPU, and the native path keeps its fxsave.
 */
static int build_handler_frame_lx(tcb_t *t, int signo, struct registers *regs,
                                  const siginfo_t *si) {
    struct sigaction *sa = &t->sig_actions[signo];
    int want_info = (sa->sa_flags & SA_SIGINFO) && (si != NULL);

    /* Reserve the frame below the red zone, 16-align, then place the
     * pretcode slot so the handler entry RSP is 8 mod 16. */
    uint64_t sp = regs->rsp;
    sp -= 128;                                   /* red zone */
    sp -= LX_SIGFRAME_SIZE;
    sp &= ~((uint64_t)15);
    uint64_t frame_start = sp + 8;               /* %16 == 8 */
    uint64_t handler_rsp = frame_start;          /* points at pretcode */

    if (!validate_user_range((void *)(uintptr_t)sp,
                             (frame_start - sp) + LX_SIGFRAME_SIZE, 1)) {
        kprintf("[signal] lx: bad user stack for signal %d (rsp=%llx)\n",
                signo, (unsigned long long)regs->rsp);
        terminate_by_signal(SIGSEGV);            /* no return */
        return 0;
    }

    /* musl/glibc set SA_RESTORER and hand us __restore_rt; without a usable
     * restorer there is nothing to put in pretcode. */
    uint64_t restorer = (uint64_t)(uintptr_t)sa->sa_restorer;
    if (!restorer || restorer >= USER_VADDR_TOP) {
        terminate_by_signal(SIGSEGV);            /* no usable restorer */
        return 0;
    }

    /* Assemble the ucontext + siginfo in kernel memory, then copy out. */
    struct lx_ucontext uc;
    memset(&uc, 0, sizeof(uc));
    {
        struct lx_sigcontext *m = &uc.uc_mcontext;
        m->r8 = regs->r8;   m->r9  = regs->r9;   m->r10 = regs->r10;
        m->r11 = regs->r11; m->r12 = regs->r12;  m->r13 = regs->r13;
        m->r14 = regs->r14; m->r15 = regs->r15;
        m->rdi = regs->rdi; m->rsi = regs->rsi;  m->rbp = regs->rbp;
        m->rbx = regs->rbx; m->rdx = regs->rdx;  m->rax = regs->rax;
        m->rcx = regs->rcx; m->rsp = regs->rsp;
        m->rip = regs->rip; m->eflags = regs->rflags;
        m->cs = (uint16_t)regs->cs;
        m->gs = 0; m->fs = 0;
    }
    /* Same suspend-aware restore mask the native frame records. */
    if (t->sig_suspend_active) {
        uc.uc_sigmask = (uint64_t)t->sig_suspend_restore;
        t->sig_suspend_active = 0;
    } else {
        uc.uc_sigmask = (uint64_t)t->sig_mask;
    }

    struct lx_siginfo info;
    memset(&info, 0, sizeof(info));
    if (si) {
        info.si_signo = si->si_signo;
        info.si_errno = si->si_errno;
        info.si_code  = si->si_code;
        uint8_t *payload = ((uint8_t *)&info) + 16;
        if (si->si_code == SI_USER || si->si_code == SI_KERNEL) {
            memcpy(payload, &si->si_pid, 4);      /* si_pid */
            memcpy(payload + 4, &si->si_uid, 4);  /* si_uid */
        } else {
            memcpy(payload, &si->si_addr, 8);     /* si_addr */
        }
    }

    if (copy_to_user((void *)(uintptr_t)frame_start, &restorer,
                     sizeof(restorer)) != 0 ||
        copy_to_user((void *)(uintptr_t)(frame_start + LX_SIGFRAME_UC_OFF),
                     &uc, sizeof(uc)) != 0 ||
        copy_to_user((void *)(uintptr_t)(frame_start + LX_SIGFRAME_INFO_OFF),
                     &info, sizeof(info)) != 0) {
        terminate_by_signal(SIGSEGV);
        return 0;
    }

    /* Blocking-mask arithmetic, shared with the native path. */
    uint32_t new_mask = t->sig_mask | sa->sa_mask;
    if (!(sa->sa_flags & SA_NODEFER)) new_mask |= sig_bit(signo);
    new_mask &= ~SIG_UNCATCHABLE;
    t->sig_mask = new_mask;

    if (sa->sa_flags & SA_RESETHAND) {
        sa->sa_handler = SIG_DFL;
        sa->sa_flags &= ~SA_RESETHAND;
    }
    __sync_and_and_fetch(&t->sig_pending, ~sig_bit(signo));

    /* Enter the handler: rdi = signo; for SA_SIGINFO, rsi = &info,
     * rdx = &ucontext (Linux's own ordering). */
    regs->rip = (uint64_t)(uintptr_t)sa->sa_handler;
    regs->rsp = handler_rsp;
    regs->rdi = (uint64_t)signo;
    if (want_info) {
        regs->rsi = frame_start + LX_SIGFRAME_INFO_OFF;
        regs->rdx = frame_start + LX_SIGFRAME_UC_OFF;
    } else {
        regs->rsi = 0;
        regs->rdx = 0;
    }
    regs->rax = 0;
    regs->rflags = (regs->rflags & ~(uint64_t)(FLAG_DF | FLAG_RF | FLAG_TF)) | FLAG_IF;
    regs->cs = USER_CS;
    regs->ss = USER_SS;
    return 1;
}

static int build_handler_frame(tcb_t *t, int signo, struct registers *regs,
                               const siginfo_t *si) {
    /* LX_COMPAT L3: an lx process's handler frame is Linux's rt_sigframe;
     * the native layout stays untouched for native processes. */
    if (t->persona == PERSONA_LX)
        return build_handler_frame_lx(t, signo, regs, si);

    struct sigaction *sa = &t->sig_actions[signo];
    int want_info = (sa->sa_flags & SA_SIGINFO) && (si != NULL);

    /* Subtract the 128-byte red zone, reserve the frame, 16-align, then leave
     * room for the 8-byte trampoline return address so the handler sees
     * RSP%16==8 at entry. */
    uint64_t sp = regs->rsp;
    sp -= 128;                                   /* red zone */
    sp -= sizeof(struct signal_frame);
    sp &= ~((uint64_t)15);                        /* 16-align the frame */
    uint64_t frame_addr = sp;
    sp -= 8;                                      /* trampoline return address slot */
    uint64_t handler_rsp = sp;                    /* handler RSP (points at the trampoline);
                                                   * siginfo/ucontext reserved below do NOT move it */
    /* handler_rsp%16 == 8 (frame_addr was 16-aligned), as a `call` leaves it. */

    /* M5 (MATURITY_PLAN.md): for an SA_SIGINFO handler, reserve a siginfo_t
     * and a ucontext_t BELOW the trampoline (lower addresses).  The handler
     * receives &siginfo in rsi and &ucontext in rdx; sigreturn still reads
     * the signal_frame from just above the trampoline, so these do not
     * interfere with state restoration. */
    uint64_t si_addr = 0, uc_addr = 0;
    if (want_info) {
        sp -= sizeof(ucontext_t);
        sp &= ~((uint64_t)15);
        uc_addr = sp;
        sp -= sizeof(siginfo_t);
        sp &= ~((uint64_t)15);
        si_addr = sp;
    }

    /* Validate the whole frame + trampoline (+ siginfo/ucontext) lies in user
     * space and is writable, in one range from the lowest reserved byte to the
     * top of the signal frame. */
    if (!validate_user_range((void *)(uintptr_t)sp,
                             (uint64_t)(frame_addr - sp) + sizeof(struct signal_frame),
                             1)) {
        kprintf("[signal] bad user stack for signal %d (rsp=%llx); forcing SIGSEGV\n",
                signo, (unsigned long long)regs->rsp);
        terminate_by_signal(SIGSEGV);            /* does not return */
        return 0;
    }

    /* Snapshot the interrupted context into a kernel-local frame, then copy out. */
    struct signal_frame f __attribute__((aligned(16)));
    memset(&f, 0, sizeof(f));
    /* M1/M5: snapshot the interrupted thread's LIVE FPU/SSE state into the
     * frame so sigreturn can restore it.  fxsave needs a 16-byte aligned
     * 512-byte operand.  RESIDUE2 T1: the IRQ/syscall entry stubs now
     * 16-align the stack before every C call (isr_common_stub realigns;
     * syscall_entry was already correct), so the compiler-aligned local
     * is trustworthy and the M5 runtime-aligned scratch workaround is
     * deleted.  (CR4.OSFXSR is enabled in boot.asm.) */
    __asm__ volatile("fxsave %0"
                     : "=m"(*(uint8_t(*)[512])f.fxsave_area) :: "memory");
    f.r15 = regs->r15; f.r14 = regs->r14; f.r13 = regs->r13; f.r12 = regs->r12;
    f.r11 = regs->r11; f.r10 = regs->r10; f.r9 = regs->r9;  f.r8  = regs->r8;
    f.rdi = regs->rdi; f.rsi = regs->rsi; f.rbp = regs->rbp; f.rdx = regs->rdx;
    f.rcx = regs->rcx; f.rbx = regs->rbx; f.rax = regs->rax;
    f.rip = regs->rip; f.rflags = regs->rflags; f.rsp = regs->rsp;
    f.cs = regs->cs; f.ss = regs->ss;
    /* During sigsuspend the frame must record the ORIGINAL mask so sigreturn
     * restores it after the handler (not the temporary suspend mask). */
    if (t->sig_suspend_active) {
        f.saved_mask = t->sig_suspend_restore;
        t->sig_suspend_active = 0;
    } else {
        f.saved_mask = t->sig_mask;
    }
    f.signo = (uint32_t)signo;

    if ((int64_t)regs->rax == -EINTR && (sa->sa_flags & SA_RESTART)) {
        if (is_restartable(t->syscall_restart_num)) {
            t->syscall_restart_pending = 1;
        }
    }

    if (copy_to_user((void *)(uintptr_t)frame_addr, &f, sizeof(f)) != 0) {
        terminate_by_signal(SIGSEGV);
        return 0;
    }
    /* Push the libc trampoline as the handler's return address.  When the
     * handler executes `ret`, it lands in __sigreturn, which issues
     * SYS_SIGRETURN with RSP pointing at the signal_frame just above. */
    uint64_t trampoline = (uint64_t)(uintptr_t)sa->sa_restorer;
    if (!trampoline || trampoline >= USER_VADDR_TOP) {
        terminate_by_signal(SIGSEGV);            /* no usable restorer */
        return 0;
    }
    if (copy_to_user((void *)(uintptr_t)handler_rsp, &trampoline, sizeof(trampoline)) != 0) {
        terminate_by_signal(SIGSEGV);
        return 0;
    }

    /* Compute the new blocked mask for the handler:
     *   new = old | sa_mask | {signo}   (the last term unless SA_NODEFER),
     * with SIGKILL/SIGSTOP never blockable. */
    uint32_t new_mask = t->sig_mask | sa->sa_mask;
    if (!(sa->sa_flags & SA_NODEFER)) new_mask |= sig_bit(signo);
    new_mask &= ~SIG_UNCATCHABLE;
    t->sig_mask = new_mask;

    /* SA_RESETHAND / one-shot: reset disposition to default before running. */
    if (sa->sa_flags & SA_RESETHAND) {
        sa->sa_handler = SIG_DFL;
        sa->sa_flags &= ~SA_RESETHAND;
    }

    /* Clear the pending bit for the signal we are about to deliver. */
    __sync_and_and_fetch(&t->sig_pending, ~sig_bit(signo));

    /* Rewrite the outgoing frame to enter the handler (SysV: rdi = signo). */
    regs->rip = (uint64_t)(uintptr_t)sa->sa_handler;
    regs->rsp = handler_rsp;
    regs->rdi = (uint64_t)signo;
    if (want_info) {
        /* M5: hand the handler a populated siginfo_t and ucontext_t.  The
         * siginfo carries si_code/si_addr from the fault (or SI_USER +
         * si_pid for an async signal); the ucontext's mcontext mirrors the
         * just-saved signal frame so the handler can inspect the faulting
         * register state, and uc_sigmask records the mask sigreturn restores. */
        siginfo_t ksi = *si;
        ksi.si_signo = (uint32_t)signo;
        if (copy_to_user((void *)(uintptr_t)si_addr, &ksi, sizeof(ksi)) != 0) {
            terminate_by_signal(SIGSEGV);
            return 0;
        }
        ucontext_t uc;
        memset(&uc, 0, sizeof(uc));
        uc.uc_mcontext.r8  = f.r8;  uc.uc_mcontext.r9  = f.r9;
        uc.uc_mcontext.r10 = f.r10; uc.uc_mcontext.r11 = f.r11;
        uc.uc_mcontext.r12 = f.r12; uc.uc_mcontext.r13 = f.r13;
        uc.uc_mcontext.r14 = f.r14; uc.uc_mcontext.r15 = f.r15;
        uc.uc_mcontext.rdi = f.rdi; uc.uc_mcontext.rsi = f.rsi;
        uc.uc_mcontext.rbp = f.rbp; uc.uc_mcontext.rbx = f.rbx;
        uc.uc_mcontext.rdx = f.rdx; uc.uc_mcontext.rax = f.rax;
        uc.uc_mcontext.rcx = f.rcx;
        uc.uc_mcontext.rip = f.rip; uc.uc_mcontext.rsp = f.rsp;
        uc.uc_mcontext.rflags = f.rflags; uc.uc_mcontext.cs = f.cs;
        uc.uc_mcontext.ss = f.ss;
        uc.uc_sigmask = f.saved_mask;
        if (copy_to_user((void *)(uintptr_t)uc_addr, &uc, sizeof(uc)) != 0) {
            terminate_by_signal(SIGSEGV);
            return 0;
        }
        regs->rsi = si_addr;                  /* &siginfo */
        regs->rdx = uc_addr;                  /* &ucontext */
    } else {
        regs->rsi = 0;                        /* one-arg handler */
        regs->rdx = 0;
    }
    regs->rax = 0;                       /* varargs convention */
    /* Sanitize RFLAGS for handler entry: clear DF/RF/TF, force IF set. */
    regs->rflags = (regs->rflags & ~(uint64_t)(FLAG_DF | FLAG_RF | FLAG_TF)) | FLAG_IF;
    /* Pin Ring-3 selectors. */
    regs->cs = USER_CS;
    regs->ss = USER_SS;
    return 1;
}

int signal_deliver_iret(struct registers *regs) {
    /* Only deliver when returning to Ring 3. */
    if ((regs->cs & 3) != 3) return 0;
    tcb_t *t = sched_current();
    if (!t) return 0;
    int signo = next_deliverable(t);
    if (!signo) return 0;

    /* SIGKILL / default-terminate / stop without a catcher. */
    struct sigaction *sa = &t->sig_actions[signo];
    void (*h)(int) = sa->sa_handler;

    if (signo == SIGKILL || signo == SIGSTOP || h == SIG_DFL) {
        __sync_and_and_fetch(&t->sig_pending, ~sig_bit(signo));
        switch (default_action(signo)) {
        case DFL_IGN:  return 0;                 /* default-ignore: drop */
        case DFL_STOP:                           /* job control: true stop */
            stop_current_thread(signo);
            return 0;
        case DFL_TERM:
        default:
            terminate_by_signal(signo);          /* no return */
            return 0;
        }
    }
    if (h == SIG_IGN) {
        __sync_and_and_fetch(&t->sig_pending, ~sig_bit(signo)); /* ignored */
        return 0;
    }
    /* Caught: build the handler frame.  M5: for SA_SIGINFO, supply an SI_USER
     * siginfo whose si_pid is this process (correct for raise()/self-kill and
     * SIGALRM-to-self; cross-process kill does not yet record the true sender
     * in the pending queue). */
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    si.si_signo = (uint32_t)signo;
    si.si_code  = SI_USER;
    si.si_pid   = (int)t->id;
    return build_handler_frame(t, signo, regs, &si);
}

int signal_raise_fault(struct registers *regs, int signo,
                       uint64_t fault_addr, int si_code) {
    tcb_t *t = sched_current();
    if (!t) { terminate_by_signal(signo); return 0; }
    struct sigaction *sa = &t->sig_actions[signo];
    void (*h)(int) = sa->sa_handler;

    /* Synchronous fault: if blocked or ignored, force the default action
     * (POSIX permits this; otherwise the instruction re-faults forever). */
    int blocked = (t->sig_mask & sig_bit(signo)) != 0;
    if (h == SIG_DFL || h == SIG_IGN || blocked) {
        terminate_by_signal(signo);              /* no return */
        return 0;
    }
    __sync_or_and_fetch(&t->sig_pending, sig_bit(signo));
    /* M5: build the siginfo for an SA_SIGINFO handler.  si_addr is the
     * faulting address (CR2 for #PF, the faulting RIP otherwise); si_code
     * classifies the cause (SEGV_MAPERR/ACCERR/ILL_ILLOPC/...). */
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    si.si_signo = (uint32_t)signo;
    si.si_code  = si_code;
    si.si_addr  = (void *)(uintptr_t)fault_addr;
    return build_handler_frame(t, signo, regs, &si);
}

/* ---- syscalls ---- */

/* do_sigaction_kernel() — the core, on kernel-resident pointers (no user
 * copies).  LX_COMPAT L3: the lx arm marshals Linux's 32-byte
 * kernel_sigaction into a native struct sigaction and calls this, so the
 * disposition logic exists once. */
int64_t do_sigaction_kernel(int signo, const struct sigaction *act,
                            struct sigaction *old) {
    tcb_t *t = sched_current();
    if (!t) return -EINVAL;
    if (signo < 1 || signo >= NSIG) return -EINVAL;
    /* SIGKILL/SIGSTOP cannot be caught or ignored. */
    if (act && (signo == SIGKILL || signo == SIGSTOP)) return -EINVAL;

    struct sigaction kold = t->sig_actions[signo];
    if (act) {
        t->sig_actions[signo] = *act;
    }
    if (old) {
        *old = kold;
    }
    return 0;
}

int64_t do_sigaction(int signo, const struct sigaction *act, struct sigaction *old) {
    struct sigaction kact, kold;
    if (act) {
        if (copy_from_user(&kact, act, sizeof(kact)) != 0) return -EFAULT;
    }
    int64_t r = do_sigaction_kernel(signo, act ? &kact : NULL,
                                    old ? &kold : NULL);
    if (r != 0) return r;
    if (old) {
        if (copy_to_user(old, &kold, sizeof(kold)) != 0) return -EFAULT;
    }
    return 0;
}

/* ---- LX_COMPAT L3: rt_sigaction(13) marshal ----------------------------
 *
 * Linux's rt_sigaction reads/writes a 32-byte struct kernel_sigaction
 * {handler, flags, restorer, mask(64-bit)} — glibc and musl both convert
 * their larger libc struct to this before the syscall.  The shared SA_*
 * flags are value-identical to the native ones (SA_SIGINFO 4, SA_RESTART
 * 0x10000000, SA_NODEFER 0x40000000, SA_RESETHAND 0x80000000), so they pass
 * through; SA_RESTORER (0x04000000), SA_ONSTACK, SA_NOCLDSTOP/NOCLDWAIT are
 * dropped (the restorer pointer itself is kept — musl hands us __restore_rt,
 * which the lx frame build uses as pretcode).  The 64-bit sa_mask truncates
 * to our 32-bit mask (NSIG=32; the ladder apps only use signals 1..31) and
 * zero-extends on the way out. */
#define LX_SA_SHARED (SA_SIGINFO | SA_RESTART | SA_NODEFER | SA_RESETHAND)

int64_t lx_do_sigaction(int signo, const void *act, void *old) {
    tcb_t *t = sched_current();
    if (!t) return -EINVAL;

    struct lx_kernel_sigaction lx, lx_old;
    if (act) {
        if (copy_from_user(&lx, act, sizeof(lx)) != 0) return -EFAULT;
    }
    struct sigaction kold;
    int64_t r = 0;
    if (act) {
        struct sigaction kact;
        memset(&kact, 0, sizeof(kact));
        kact.sa_handler  = (void (*)(int))(uintptr_t)lx.k_sa_handler;
        kact.sa_flags    = (int)(lx.sa_flags & LX_SA_SHARED);
        kact.sa_restorer = (void (*)(void))(uintptr_t)lx.sa_restorer;
        kact.sa_mask     = (uint32_t)(lx.sa_mask & 0xFFFFFFFFu);
        r = do_sigaction_kernel(signo, &kact, old ? &kold : NULL);
    } else {
        r = do_sigaction_kernel(signo, NULL, old ? &kold : NULL);
    }
    if (r != 0) return r;
    if (old) {
        memset(&lx_old, 0, sizeof(lx_old));
        lx_old.k_sa_handler = (uint64_t)(uintptr_t)kold.sa_handler;
        lx_old.sa_flags     = (uint64_t)kold.sa_flags;
        lx_old.sa_restorer  = (uint64_t)(uintptr_t)kold.sa_restorer;
        lx_old.sa_mask      = (uint64_t)kold.sa_mask;
        if (copy_to_user(old, &lx_old, sizeof(lx_old)) != 0) return -EFAULT;
    }
    return 0;
}

/* LX_COMPAT L3: rt_sigprocmask(14) — 8-byte kernel sigset_t both ways.
 * The native arm writes only its 32-bit sigset_t; musl passes a 128-byte
 * libc sigset_t whose first 8 bytes are the kernel mask, and busybox ash
 * passes a NON-NULL oldset (measured: `rt_sigprocmask(SIG_BLOCK, ~[RT], [], 8)`),
 * so under-writing would leave ash reading garbage in the high word.  Here
 * the mask is read/written as one 64-bit word; signals above 32 are always
 * clear on output (AuraLite has NSIG=32, no RT signals). */
int64_t lx_do_sigprocmask(int how, const void *set, void *old) {
    tcb_t *t = sched_current();
    if (!t) return -EINVAL;

    /* Read the new mask FIRST: busybox ash's sigprocmask2() aliases
     * set == old, so the in-mask must be consumed before old is written
     * back.  POSIX also demands oldset carry the mask from BEFORE this
     * call, so the snapshot (below) is the value written out — the
     * native do_sigprocmask() has the same ordering.  Writing the NEW
     * mask into oldset broke the shell's wait loop: ash's
     * `sigfillset(&oldmask); sigprocmask2(SETMASK,&oldmask);
     *  sigsuspend(&oldmask);` then suspended with SIGCHLD still blocked
     * and never woke (measured: LX3-BGJOB hang). */
    uint64_t set8 = 0;
    if (set) {
        if (copy_from_user(&set8, set, sizeof(set8)) != 0) return -EFAULT;
    }
    uint32_t old_mask = t->sig_mask;   /* snapshot BEFORE any change */
    if (old) {
        uint64_t old8 = (uint64_t)old_mask;   /* zero-extend: no RT signals */
        if (copy_to_user(old, &old8, sizeof(old8)) != 0) return -EFAULT;
    }
    if (set) {
        uint32_t cur = old_mask;
        uint32_t s = (uint32_t)set8;
        switch (how) {
        case SIG_BLOCK:   cur |= s;  break;
        case SIG_UNBLOCK: cur &= ~s; break;
        case SIG_SETMASK: cur = s;   break;
        default: return -EINVAL;
        }
        cur &= ~SIG_UNCATCHABLE;
        t->sig_mask = cur;
    }
    return 0;
}

int64_t do_sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    tcb_t *t = sched_current();
    if (!t) return -EINVAL;
    sigset_t cur = t->sig_mask;
    if (old) {
        if (copy_to_user(old, &cur, sizeof(cur)) != 0) return -EFAULT;
    }
    if (set) {
        sigset_t s;
        if (copy_from_user(&s, set, sizeof(s)) != 0) return -EFAULT;
        switch (how) {
        case SIG_BLOCK:   cur |= s;  break;
        case SIG_UNBLOCK: cur &= ~s; break;
        case SIG_SETMASK: cur = s;   break;
        default: return -EINVAL;
        }
        cur &= ~SIG_UNCATCHABLE;     /* SIGKILL/SIGSTOP can never be blocked */
        t->sig_mask = cur;
    }
    return 0;
}

int64_t do_sigpending(sigset_t *out) {
    tcb_t *t = sched_current();
    if (!t) return -EINVAL;
    /* POSIX: the set of pending-and-blocked signals. */
    sigset_t p = t->sig_pending & t->sig_mask;
    if (copy_to_user(out, &p, sizeof(p)) != 0) return -EFAULT;
    return 0;
}

int64_t do_sigreturn(struct registers *regs) {
    tcb_t *t = sched_current();
    if (!t) return -EINVAL;

    /* The frame sits just above the current user RSP (the trampoline popped the
     * return address, so RSP now points at the signal_frame). */
    uint64_t frame_addr = regs->rsp;
    if (!validate_user_range((void *)(uintptr_t)frame_addr,
                             sizeof(struct signal_frame), 0)) {
        terminate_by_signal(SIGSEGV);
        return 0;
    }
    struct signal_frame f __attribute__((aligned(16)));
    if (copy_from_user(&f, (void *)(uintptr_t)frame_addr, sizeof(f)) != 0) {
        terminate_by_signal(SIGSEGV);
        return 0;
    }

    /* Restore the blocked mask atomically with the register state. */
    t->sig_mask = f.saved_mask & ~SIG_UNCATCHABLE;

    /* Restore GPRs. */
    regs->r15 = f.r15; regs->r14 = f.r14; regs->r13 = f.r13; regs->r12 = f.r12;
    regs->r10 = f.r10; regs->r9 = f.r9;   regs->r8 = f.r8;
    regs->rdi = f.rdi; regs->rsi = f.rsi; regs->rbp = f.rbp; regs->rdx = f.rdx;
    regs->rbx = f.rbx; regs->rax = f.rax; regs->rcx = f.rcx; regs->r11 = f.r11;

    /* Validate RIP/RSP are canonical user addresses (security). */
    if (f.rip >= USER_VADDR_TOP || f.rsp >= USER_VADDR_TOP) {
        terminate_by_signal(SIGSEGV);
        return 0;
    }
    regs->rip = f.rip;
    regs->rsp = f.rsp;
    /* RFLAGS: whitelist user-settable bits; force IF set, IOPL/NT/reserved safe. */
    regs->rflags = (f.rflags & FIX_EFLAGS) | FLAG_IF | FLAG_RESERVED1;
    /* Pin Ring-3 selectors regardless of frame contents. */
    regs->cs = USER_CS;
    regs->ss = USER_SS;

    /* M1/M5: restore the FPU/SSE state captured at signal delivery.  The frame
     * came from user memory, so an attacker could set reserved MXCSR bits
     * (FXSAVE image offset 24) that would make fxrstor #GP -- a kernel fault
     * caused by user input.  Mask MXCSR to its defined low 16 bits (the named
     * IE/DE/ZE/OE/UE/PE flags, masks, DAZ, RC, FTZ) before restoring, which
     * keeps the user able to set its own rounding mode/exception masks but
     * cannot trip a reserved-bit #GP.  As above, fxrstor of a stack-local can
     * #GP under the misaligned entry stack, so use a runtime-aligned scratch. */
    {
        uint8_t  fpu_raw[512 + 16];
        uintptr_t base = (uintptr_t)fpu_raw;
        __asm__ volatile("" : "+r"(base) :: "memory");   /* runtime-align (see save path) */
        uint8_t *fpu = (uint8_t *)((base + 15) & ~(uintptr_t)15);
        memcpy(fpu, f.fxsave_area, 512);
        uint32_t *mxcsr = (uint32_t *)(fpu + 24);
        *mxcsr &= 0x0000FFFFu;
        __asm__ volatile("fxrstor %0" :: "m"(*(uint8_t(*)[512])fpu) : "memory");
    }

    if (t->syscall_restart_pending) {
        t->syscall_restart_pending = 0;
        /* The syscall_saved_* per-CPU accessor macros come from
         * kernel/arch/x86_64/syscall.h (included above): the slots live in
         * struct cpu_local since real SMP made the .data globals racy. */
        t->saved_user_rip    = regs->rip;
        t->saved_user_rflags = regs->rflags;
        t->saved_user_rsp    = regs->rsp;
        syscall_saved_rcx    = regs->rip;
        syscall_saved_r11    = regs->rflags;
        syscall_saved_rsp    = regs->rsp;
        regs->rax = syscall_dispatch(t->syscall_restart_num,
                                     t->syscall_restart_args[0],
                                     t->syscall_restart_args[1],
                                     t->syscall_restart_args[2],
                                     t->syscall_restart_args[3],
                                     t->syscall_restart_args[4],
                                     t->syscall_restart_args[5]);
    }

    /* The dispatcher will route this return through the iret path; the return
     * value in RAX has already been restored to the interrupted RAX above. */
    return (int64_t)regs->rax;
}

/* LX_COMPAT L3: rt_sigreturn(15) for an lx process.  musl's __restore_rt
 * issues the syscall with RSP == frame_start+8 (it popped pretcode), so the
 * ucontext sits exactly AT regs->rsp and the frame at regs->rsp-8 — the
 * mirror of build_handler_frame_lx().  Restores the GPRs from uc_mcontext,
 * the mask from uc_sigmask, and returns via the same iret path the native
 * rt_sigreturn uses.  r11 has no Linux slot (it is caller-saved there); the
 * FPU is not restored (see the frame builder's deviation note). */
void lx_do_sigreturn(struct registers *regs) {
    tcb_t *t = sched_current();
    if (!t) return;

    uint64_t uc_addr = regs->rsp;   /* == frame_start + 8 */
    if (!validate_user_range((void *)(uintptr_t)uc_addr,
                             sizeof(struct lx_ucontext), 0)) {
        terminate_by_signal(SIGSEGV);
        return;
    }
    struct lx_ucontext uc;
    if (copy_from_user(&uc, (void *)(uintptr_t)uc_addr, sizeof(uc)) != 0) {
        terminate_by_signal(SIGSEGV);
        return;
    }

    t->sig_mask = (uint32_t)(uc.uc_sigmask & 0xFFFFFFFFu) & ~SIG_UNCATCHABLE;

    const struct lx_sigcontext *m = &uc.uc_mcontext;
    regs->r15 = m->r15; regs->r14 = m->r14; regs->r13 = m->r13;
    regs->r12 = m->r12; regs->r11 = m->r11; regs->r10 = m->r10;
    regs->r9  = m->r9;  regs->r8  = m->r8;
    regs->rdi = m->rdi; regs->rsi = m->rsi; regs->rbp = m->rbp;
    regs->rdx = m->rdx; regs->rcx = m->rcx; regs->rbx = m->rbx;
    regs->rax = m->rax;

    if (m->rip >= USER_VADDR_TOP || m->rsp >= USER_VADDR_TOP) {
        terminate_by_signal(SIGSEGV);
        return;
    }
    regs->rip = m->rip;
    regs->rsp = m->rsp;
    regs->rflags = (m->eflags & FIX_EFLAGS) | FLAG_IF | FLAG_RESERVED1;
    regs->cs = USER_CS;
    regs->ss = USER_SS;

    /* SA_RESTART: mirror the native restart tail.  For an lx process the
     * restart number is the ORIGINAL Linux number (recorded before
     * translation), and lx_translate runs again on the re-dispatch — every
     * restartable row mapped today is an identity, so this stays symmetric. */
    if (t->syscall_restart_pending) {
        t->syscall_restart_pending = 0;
        t->saved_user_rip    = regs->rip;
        t->saved_user_rflags = regs->rflags;
        t->saved_user_rsp    = regs->rsp;
        syscall_saved_rcx    = regs->rip;
        syscall_saved_r11    = regs->rflags;
        syscall_saved_rsp    = regs->rsp;
        regs->rax = syscall_dispatch(t->syscall_restart_num,
                                     t->syscall_restart_args[0],
                                     t->syscall_restart_args[1],
                                     t->syscall_restart_args[2],
                                     t->syscall_restart_args[3],
                                     t->syscall_restart_args[4],
                                     t->syscall_restart_args[5]);
    }
}
