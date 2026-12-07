#ifndef AURALITE_PROC_THREAD_H
#define AURALITE_PROC_THREAD_H

#include <stdint.h>
#include <stddef.h>
#include "kernel/proc/thread_stack.h"
#include "kernel/fs/vfs.h"
#include "kernel/proc/signal.h"
#include "kernel/time_types.h"
#include "kernel/lib/spinlock.h"

/*
 * Thread Control Block (also serves as the Process Control Block).
 *
 * The TCB's first field MUST be `rsp` (offset 0) so that context_switch
 * (context.asm) can save/load it with a single [rdi]/[rsi] access.
 *
 * G1b: user threads own one reference to address_space.  The scheduler uses
 * aspace as the sole source of the user PML4.  Kernel threads keep aspace NULL.
 * aspace_lock serializes pointer replacement with transient reference grabs.
 */

#define THREAD_NAME_MAX    64
/* Stack geometry (size/slots/region) lives in kernel/proc/thread_stack.h. */
#define SCHED_QUANTUM      5              /* default tick slice (50ms @100Hz) */

/* Max processes (for the wait/child-tracking arrays). */
#define MAX_PROCS 64

enum thread_state {
    THREAD_READY,
    THREAD_RUNNING,
    THREAD_BLOCKED,
    THREAD_STOPPED,   /* job-control stop (SIGTSTP/SIGSTOP/TTIN/TTOU): not
                         on any run queue until SIGCONT (or SIGKILL) wakes it */
    THREAD_DEAD,
};

struct tty;   /* kernel/tty/tty.h — controlling terminal */

/* W32A-14: thread-group shared program break (see tcb::sh_brk).  A whole
 * thread group reads and advances ONE cell so a worker's sbrk() is visible
 * to its peers and survives the worker's exit.  The global group lock below
 * protects lazy publication of tcb::sh_brk and the cell's TCB reference count;
 * the per-cell lock serialises brk syscalls and fork's PTE/brk snapshot. */
struct sh_brk {
    uint64_t   brk;             /* authoritative break for the whole group */
    int        refs;            /* protected by sh_brk_group_lock */
    spinlock_t lock;
};

/* Serialises first CLONE_VM publication of a group's shared break cell with
 * fork snapshot acquisition and final TCB reference drops.  Lock order is
 * group lock -> optional sh_brk::lock; never acquire the group lock while
 * already holding a cell lock. */
extern spinlock_t sh_brk_group_lock;

struct fdtab;

struct address_space;

typedef struct tcb {
    uint64_t  rsp;               /* offset 0: saved stack pointer            */
    void     *kernel_stack;      /* base of the usable stack                 */
    void     *kernel_stack_region; /* full mapped slot incl. guard pages      */
    int       kernel_stack_slot; /* guarded-stack allocator slot, or -1      */
    uint64_t  kernel_stack_phys[THREAD_STACK_PAGES]; /* backing frames       */
    uint64_t  id;                /* unique thread/process ID (= PID)         */
    char      name[THREAD_NAME_MAX];
    int       state;             /* enum thread_state                        */
    uint64_t  quantum;           /* remaining ticks before preemption        */
    void    (*entry)(void *);    /* thread function                          */
    void     *arg;               /* argument passed to entry                 */
    struct tcb *next;            /* run-queue linkage (singly-linked)        */
    /* ---- Process fields (per-process address spaces) ---- */
    struct address_space *aspace; /* sole owning reference; NULL for kernel threads */
    int       exit_code;         /* exit status for wait4                    */
    struct tcb *parent;          /* parent process (NULL for kernel threads) */
    /*
     * Zombie / wait4 bookkeeping.  When a child enters THREAD_DEAD it stays
     * on the global zombie list until its parent calls wait4(); only then is
     * `waited` flipped to 1 and the next thread_reap_zombies() pass actually
     * releases the TCB/stack and address space.  Orphaned children (whose
     * parent exited first) get `waited` set as part of the parent's exit
     * path so they are eligible for immediate reaping.
     */
    volatile int waited;
    struct fdtab *fdtab;               /* shared FD table (CLONE_FILES groups
                                          share one; see struct fdtab in vfs.h) */
    
    /* Program break (brk) / heap tracking. */
    uint64_t  brk;               /* Current user heap end.  For a task that
                                  * never cloned a thread this IS the break.
                                  * For a thread group the shared cell below
                                  * is authoritative and this field is a
                                  * private snapshot nobody reads. */
    struct sh_brk *sh_brk;       /* W32A-14: thread-group shared program
                                  * break.  The old do_clone() copied
                                  * parent->brk into the child, giving every
                                  * thread a PRIVATE high-water mark: sbrk()
                                  * performed by a worker never propagated
                                  * back, and after the worker exited the
                                  * main thread's stale brk re-issued its
                                  * memory (observed: 7zFM's 320-byte
                                  * CAgentFolder block 0x41e0f020, allocated
                                  * by the archive-open thread, handed to
                                  * the main thread again as a 46-byte
                                  * UString path buffer -> GP#0 in
                                  * GetArcProp).  Created lazily on the
                                  * first clone(CLONE_VM), refcounted, freed
                                  * when the last group member is reaped. */

    /* Saved user-mode return frame used by fork()'s child to re-enter user
     * space at the exact instruction that issued the SYSCALL.  Recorded by
     * do_fork() at the moment the syscall_saved_* globals are still valid;
     * read by fork_child_entry() once the scheduler activates this TCB. */
    uint64_t  fork_user_rip;
    uint64_t  fork_user_rflags;
    uint64_t  fork_user_rsp;
    /* Q12 (POSIX2024_PLAN.md phase Q12): the SysV syscall ABI promises the
     * callee-saved registers (rbx/rbp/r12-r15) survive the SYSCALL itself,
     * so compilers legitimately keep live values in them across fork().
     * fork_child_sysret() restores these in the child; without them the
     * child resumes with whatever the kernel's thread entry left in the
     * registers (observed: posix_spawn's attr pointer held in r12 became a
     * kernel address and the child faulted before execve).  Snapshot from
     * saved_user_* in do_fork()/do_clone(). */
    uint64_t  fork_user_rbx;
    uint64_t  fork_user_rbp;
    uint64_t  fork_user_r12;
    uint64_t  fork_user_r13;
    uint64_t  fork_user_r14;
    uint64_t  fork_user_r15;
    /* Per-thread copy of the SYSCALL entry frame (RCX/R11).  Captured at the
     * very top of syscall_dispatch() so that another thread which runs while
     * we are blocked inside the syscall (e.g. via wait4 yields) can safely
     * overwrite the GLOBAL syscall_saved_* without losing OUR return
     * destination.  syscall_get_saved_return() reads these back at sysret. */
    uint64_t  saved_user_rip;
    /* WR-2 spin diagnosis: last interrupt-time sample of this thread's user
     * RIP, taken on every IRQ entry while the thread is on the CPU.  For a
     * CPU-bound user loop this is the only in-kernel view of where it is. */
    uint64_t  sampled_rip;
    /* WR-2 diagnosis: the syscall entry point records the RIP/RSP that made
     * the call plus the number and first four argument words, so /proc/PID/
     * status can name the very last syscall a wedged thread made. */
    uint64_t  last_syscall_rip;
    uint64_t  last_syscall_rsp;
    uint64_t  last_syscall;
    uint64_t  last_syscall_args[4];
    uint64_t  saved_user_rflags;
    uint64_t  saved_user_rsp;
    /* Live user callee-saved (SysV-preserved) registers captured at the SYSCALL
     * boundary.  Snapshotted into the TCB at the top of syscall_dispatch() so a
     * context switch while blocked inside the syscall cannot lose them; used to
     * build a faithful signal frame when a signal is delivered at syscall exit. */
    uint64_t  saved_user_rbx;
    uint64_t  saved_user_rbp;
    uint64_t  saved_user_r12;
    uint64_t  saved_user_r13;
    uint64_t  saved_user_r14;
    uint64_t  saved_user_r15;

    /* ---- P4: signal state (see kernel/proc/signal.h) ---- */
    uint32_t  sig_pending;            /* bitmask: bit (signo-1) pending */
    uint32_t  sig_mask;               /* blocked signals */
    struct sigaction sig_actions[NSIG]; /* per-signal disposition (index by signo) */
    uint64_t  alarm_deadline;         /* PIT tick at which SIGALRM fires (0 = off) */
    uint64_t  sleep_deadline;         /* PIT tick at which nanosleep wakes (0 = off) */
    int       sig_suspend_active;     /* 1 while in sigsuspend(): use sig_suspend_restore */
    uint32_t  sig_suspend_restore;    /* mask to record in the next signal frame */
    uint64_t  syscall_restart_num;
    uint64_t  syscall_restart_args[6];
    int       syscall_restart_pending;

    /* ---- P6: process groups / sessions (POSIX §4.8) ---- */
    int64_t   pgid;                   /* process group ID (leader: pgid == id) */
    int64_t   sid;                    /* session ID (leader: sid == id) */
    int       is_session_leader;
    struct tty *ctty;                 /* controlling terminal (NULL if none) */
    int       n_children;             /* live children (fork/spawn ++, reap --) */
    int       term_signal;            /* signal that killed this task (0 = exited) */
    /* Job-control stop bookkeeping (FIX_R6).  stop_signal records which
     * signal put the thread into THREAD_STOPPED (0 = not stopped); it backs
     * WSTOPSIG.  stop_notified is set by do_waitpid(WUNTRACED) once that stop
     * has been reported to the parent — each stop reports exactly once. */
    int       stop_signal;
    int       stop_notified;

    /* ---- P7: POSIX user/group credentials ---- */
    uint32_t  uid,  euid,  suid;            /* real, effective, saved-set UID */
    uint32_t  gid,  egid,  sgid;            /* real, effective, saved-set GID */
    uint32_t  supplementary_gids[32];       /* supplementary groups */
    int       ngroups;                      /* count of supplementary_gids[] */
    uint16_t  umask;                        /* file creation mask, default 0022 */

    /* ---- P8: per-process interval timers ---- */
    struct itimer_state itimers[3]; /* [0]=ITIMER_REAL, [1]=ITIMER_VIRTUAL, [2]=ITIMER_PROF */
    uint64_t cpu_ticks;           /* ticks this process spent RUNNING */

    /* ---- P9: pthread / thread-group ---- */
    uint64_t  tgid;                /* thread group ID = PID of main thread */
    uint64_t  tls_base;            /* FS.base — MSR load on context switch */
    /* W32A-3: the thread's USER GS.base (its Win32 TEB-lite, set via
     * ARCH_SET_GS; 0 until set).  The kernel never maps this address
     * itself: context_switch loads it into the KERNEL_GS_BASE shadow,
     * and swapgs makes it live exactly while Ring 3 runs.  fork()
     * inherits it (address space is cloned whole); clone() threads and
     * exec() start at 0 — every w32 thread installs its own TEB,
     * including the main thread at process init. */
    uint64_t  user_gs_base;
    int       detached;            /* 1 = pthread_detach() called */
    uint64_t  join_value;          /* pthread_exit() value */
    int       is_pthread;          /* 1 = userspace thread */
    uint64_t clear_tid_addr;      /* *ctid = 0 + futex_wake on exit */
    /* RESIDUE3 C2: this TCB was reparented to init (PID 1) when its own parent
     * exited, and PID 1 in this tree is a shell that only ever waits for the
     * children IT spawned.  Without this flag such a thread became an
     * unreapable zombie: measured on the C2 branch, running /tests/fpustress
     * (4 pthreads) left FOUR TCBs + 4 x 32 KiB kernel stacks queued and never
     * reaped (boot log: "zombies queued 8, reaped 4").  An adopted thread is
     * therefore auto-collected at exit: `waited` is set before the reaper can
     * see it.  Live orphans keep their place on init's child list (so a
     * shell-side waitpid still works if one is ever issued). */
    int       orphan_adopted;

    /* ---- LX_COMPAT L1: process personality ----
     * Which syscall NUMBER MAP this process speaks.  PERSONA_NATIVE (0)
     * is the AuraLite map and the default; PERSONA_LX (1) is the Linux
     * x86-64 map, selected by the /linux/ exec path-prefix rule and
     * translated at the top of syscall_dispatch() (kernel/lx/).  Copied
     * by fork/clone with the rest of the process state; reselected on
     * every execve by the path of the NEW image. */
    uint8_t   persona;
#define PERSONA_NATIVE 0u
#define PERSONA_LX     1u
    /* LX_COMPAT L1: the robust-list head glibc registers at startup
     * (set_robust_list).  Stored, not walked — the exit-time futex
     * walk is L4's pthread business. */
    uint64_t  robust_list_head;
    uint64_t  robust_list_len;

    /* ---- P10: working directory ---- */
    char cwd[VFS_PATH_MAX];

    /* ---- Q14: System V IPC per-thread state ---- */
    struct sem_undo   *sem_undo_list;    /* SEM_UNDO records applied at exit */

    /* ---- SMP step 3.2: context-switch parking flag ----
     * 1 = the thread's saved context block (at ->rsp) is COMPLETE and the
     *     thread may safely be picked up by ANY cpu's schedule();
     * 0 = the thread has been published on a run queue but the cpu that is
     *     switching it out has not finished saving its registers yet.
     * schedule() clears this before enqueueing a still-running thread and
     * context_switch() sets it in asm immediately after the final save
     * (`mov [old], rsp`); pickers spin on it, which is bounded by the few
     * instructions of the save tail.  Without it, a second cpu could start
     * executing the thread off a HALF-SAVED frame -- the pre-SMP derived
     * corruption observed as garbage saved-RFLAGS (TF/DF set) and returns
     * into data.  Threads are born parked (1): first-run stacks are fully
     * crafted before they are ever enqueued.
     *
     * Invariant (SMP 3.2): parked == 0 while the thread runs on any cpu,
     * parked == 1 once its context save completed.  schedule() clears the
     * flag when it picks a thread (right after the bounded spin, i.e. as
     * soon as the save tail is known to have finished) and context_switch
     * re-sets it when saving.  This is what lets REMOTE wakers
     * (signal_tick() sleep wakeups, wait-queue wakes issued on another
     * cpu) safely enqueue a thread that just wrote THREAD_BLOCKED but has
     * not reached its context switch yet: during that window the flag
     * legitimately reads 0, so the picker spins until the save lands
     * instead of restoring a torn frame. */
    volatile uint32_t switch_parked;
    /* Queue-membership bit (SMP 3.2), manipulated ONLY with __sync atomics:
     * set by whoever successfully claims the thread for enqueueing
     * (__sync_lock_test_and_set), cleared by the picker that dequeues it
     * (__sync_lock_release).  Enqueueing without the claim is forbidden.
     * This closes the double-enqueue race between a remote waker that just
     * flipped THREAD_BLOCKED->READY and the scheduler publish path on the
     * thread's own cpu observing the same READY state: exactly one of them
     * wins the claim and performs sched_add_thread().  Without it the same
     * thread could land on two run queues, be picked by two cpus and have
     * its saved context torn by interleaved save/restore (observed live:
     * #DB from garbage saved-RFLAGS TF|DF restored inside context_switch). */
    volatile uint32_t on_queue;

    /* ---- M1 (MATURITY_PLAN.md): per-thread FPU/SSE context-save area ----
     *
     * The H8 scheduler is real SMP (per-CPU run queues + work stealing), but
     * until M1 the context switch saved NO FPU/SSE state: a thread resumed on
     * another CPU continued its floating-point computation with that CPU's
     * stale xmm registers.  gltest's 373 FP-heavy checks failed randomly
     * under -smp 2 (13/16 boots) and passed cleanly under -smp 1 (7/7) --
     * the textbook signature of a missing FPU context switch.
     *
     * context_switch() now eagerly FXSAVEs the outgoing thread's state and
     * FXRSTORs the incoming thread's.  fpu_valid is 0 on a freshly-zeroed
     * TCB: the first switch-IN initialises a clean FPU (fninit + the default
     * MXCSR) rather than restoring a stranger's registers, and the first
     * switch-OUT FXSAVEs live state and sets fpu_valid=1, after which every
     * switch-IN FXRSTORs a known-valid image (FXRSTOR of an uninitialised
     * area is #GP).  Because memset leaves fpu_valid==0, the four TCB
     * allocation sites need no FPU initialisation of their own.
     *
     * fpu_area MUST be 16-byte aligned for FXSAVE/FXRSTOR; the TCB slab cache
     * is created with align=16 so the absolute address is 16-aligned.
     *
     * SELFHOST SH5c: the alignment used to ride
     * __attribute__((aligned(16))) on the member -- which tcc silently
     * ignores (on members and member types alike), landing fpu_area 8
     * bytes lower than clang and shifting every field after it: the two
     * compilers disagreed on the TCB layout and the asm context switch
     * (asm_offsets.inc) wrote switch_parked into the wrong slot.  A union
     * with a long double member carries natural 16-byte alignment in BOTH
     * compilers, so the layout is identical everywhere.  FXSAVE of a
     * misaligned operand is #GP; this is not cosmetic. */
    /* RESIDUE2 T1: appended at the struct TAIL, before the FPU image, so
     * context_switch's fxsave [tcb + TCB_FPU] can never clobber them.
     * child_head/sibling are the parent/child process table: every live
     * child links into parent->child_head via ->sibling under
     * children_lock (thread.c); waitpid matches through this list instead
     * of the whole registry.  continued_notified is the WCONTINUED
     * report-once flag (set when a stopped child is resumed by SIGCONT;
     * status word 0xFFFF). */
    struct tcb *child_head;
    struct tcb *sibling;
    int         continued_notified;

    uint8_t  fpu_valid;
    union fpu_image {
        uint8_t     bytes[512];
        long double align16;   /* natural align 16; never accessed */
    } fpu_area;

    /* Temporary references held by thread_get_by_pid()/thread_get_all().
     * Protected for acquisition by thread_registry_lock; released atomically
     * by thread_put_ref().  Appended after the FPU image so all assembly-used
     * TCB offsets remain unchanged. */
    volatile uint32_t lookup_refs;
    uint8_t lookup_blocked;   /* reaper has closed the registry to new pins */
    uint64_t parent_pid;      /* stable PPID snapshot; never dereference parent */
    spinlock_t aspace_lock;   /* protects aspace pointer + transient ref acquisition */
} tcb_t;

/* Allocate/free a guarded kernel stack for an already-zeroed TCB. */
int  thread_alloc_kernel_stack(tcb_t *tcb);
void thread_free_kernel_stack(tcb_t *tcb);

/*
 * wait4(pid, *exit_code):
 *   pid <  0 : reap any one exited child of the current thread/process.
 *   pid >= 0 : reap that specific child (if it has exited or once it does).
 *   *exit_code receives the child's exit code if non-NULL.
 * Returns the reaped child's PID, or -1 if no matching child exists.
 */
int64_t do_wait4_pid(int64_t pid, int64_t *exit_code);

/* Find a zombie matching parent_pid + match_pid.  Internal helper for wait4. */

/*
 * Diagnostics: number of zombies queued / reaped since boot.  Used in
 * integration tests and the /proc-style status printers.
 */
uint64_t thread_zombies_queued_total(void);
uint64_t thread_zombies_reaped_total(void);

/*
 * Create a new kernel thread that will run `fn(arg)` when first scheduled.
 * The thread is added to the scheduler's ready queue.  Returns the TCB.
 */
tcb_t *kthread_create(void (*fn)(void *), void *arg, const char *name);

/* FIX_R3: two-step thread creation for callers that must initialise TCB
 * fields (aspace, fork_user_*, tls_base, user_gs_base,
 * fd tables, credentials) before the thread may be scheduled anywhere on SMP.
 * kthread_create_unstarted()
 * returns a fully-formed but UNPUBLISHED TCB; kthread_start() enqueues it.
 * After kthread_start() returns the thread can run on any cpu. */
tcb_t *kthread_create_unstarted(void (*fn)(void *), void *arg,
                                const char *name);
void kthread_start(tcb_t *tcb);

/*
 * Destroy a thread created by kthread_create_unstarted() but not yet
 * published with kthread_start().
 *
 * Releases the TCB's registry entry, FD-table reference and kernel stack.
 * Address-space and process-specific resources remain the caller's
 * responsibility.
 *
 * Returns 0 on success, -EINVAL if the TCB is not an unpublished thread.
 */
int thread_abort_unstarted(tcb_t *tcb);

/*
 * Terminate the current thread.  Marks it THREAD_DEAD, wakes any waiting
 * parent, and switches to the next runnable thread.  Never returns.
 */
void thread_exit(void) __attribute__((noreturn));

/* Same as thread_exit() but records the given exit code on the TCB so a
 * subsequent wait4() can return it. */
void thread_exit_with_code(int code) __attribute__((noreturn));
/* Terminate the current task because of signal @signo (sets the wait-status
 * WIFSIGNALED encoding).  Exit code is recorded as 128+signo for legacy paths. */
void thread_exit_with_signal(int signo) __attribute__((noreturn));

/*
 * waitpid(pid, *status, options) — POSIX child wait.
 *   pid > 0  : that child;  pid == 0 : any child in caller's pgid;
 *   pid == -1: any child;   pid < -1 : any child in group |pid|.
 *   options  : WNOHANG (1) -> return 0 if no child ready; WUNTRACED (2).
 * @status (if non-NULL) receives the POSIX wait-status word.
 * Returns the reaped PID, 0 (WNOHANG, none ready), or -ECHILD / -EINVAL.
 */
int64_t do_waitpid(int64_t pid, int *status, int options);

/* RESIDUE2 T1: do_waitpid with the wait4 extensions.
 *  - @cpu_ticks_out (optional) receives the reaped child's cpu_ticks so
 *    SYS_WAIT4 can fill a rusage without racing the reaper.
 *  - options additionally accept WCONTINUED (report a SIGCONT-resumed
 *    child once, status 0xFFFF).
 *  - a blocking wait interrupted by a CAUGHT, unblocked pending signal
 *    returns -EINTR (POSIX: "interrupted by a signal handler"). */
int64_t do_waitpid_ex(int64_t pid, int *status, int options,
                      uint64_t *cpu_ticks_out);

/* RESIDUE2 T1: waitid (the kernel side of SYS_WAITID).
 *  idtype: WAITID_P_ALL / WAITID_P_PID / WAITID_P_PGID (libc <sys/wait.h>).
 *  options: WEXITED | WSTOPPED | WCONTINUED | WNOHANG | WNOWAIT.
 *  @info (kernel-struct siginfo_t from proc/signal.h, may be NULL) is
 *  filled si_signo=SIGCHLD, si_code=CLD_*, si_pid/si_uid/si_status.
 *  WNOWAIT peeks: the child stays waitable.  Returns the child's pid,
 *  0 for WNOHANG-none-ready, or a negative errno. */
#define WAITID_P_ALL  0
#define WAITID_P_PID  1
#define WAITID_P_PGID 2
int64_t do_waitid(int idtype, int64_t id, siginfo_t *info, int options);

/* RESIDUE2 T1: parent/child process table maintenance.  All take
 * children_lock themselves; safe from any cpu. */
void proc_children_link(tcb_t *parent, tcb_t *child);
void proc_children_unlink(tcb_t *parent, tcb_t *child);
void proc_set_parent_pid(tcb_t *child, uint64_t parent_pid);
int proc_is_child(tcb_t *parent, tcb_t *child);
uint64_t proc_parent_pid(tcb_t *child);

/* Free THREAD_DEAD TCBs/stacks that have already switched off their own stack.
 * Safe to call from normal kernel-thread context; it never frees current. */
void thread_reap_zombies(void);

/* Register a TCB in the global all_threads array (called on creation/init). */
void thread_register_tcb(tcb_t *tcb);
/* Remove a TCB from lookup and wait for all previously returned references. */
void thread_deregister_tcb(tcb_t *tcb);
/*
 * Registry lookups return pinned TCBs.  Every successful
 * thread_get_by_pid(), and every element returned by thread_get_all(), must
 * be released with thread_put_ref() / thread_put_all() after the final
 * dereference.  The reaper removes a TCB from lookup before waiting for these
 * references and freeing it.
 */
tcb_t *thread_get_by_pid(uint64_t pid);
/* Get all registered TCBs, pinning each returned entry. Returns count. */
int thread_get_all(tcb_t *out_list[], int max);
void thread_put_ref(tcb_t *tcb);
void thread_put_all(tcb_t *list[], int count);

/* Address-space pointer accessors.  thread_aspace_acquire() returns a
 * transient address_space reference which the caller must release with
 * address_space_release().  thread_aspace_replace() transfers the caller's
 * existing reference for new_aspace into the TCB and returns the previous
 * TCB-owned reference (if any) to the caller. */
struct address_space *thread_aspace_acquire(tcb_t *tcb);
struct address_space *thread_aspace_replace(tcb_t *tcb,
                                             struct address_space *new_aspace);
int thread_has_aspace(tcb_t *tcb);

/* Accessors (W32A-14): route every kernel touch of a task's break through
 * the shared cell when one exists.  Single-threaded tasks (the common case,
 * and every task until its first clone) keep using the in-TCB field
 * directly. */
static inline uint64_t task_brk_get(const tcb_t *t) {
    return t->sh_brk ? t->sh_brk->brk : t->brk;
}
static inline void task_brk_set(tcb_t *t, uint64_t v) {
    if (t->sh_brk) t->sh_brk->brk = v;
    t->brk = v;   /* keep the snapshot coherent for fork() copying it */
}

#endif /* AURALITE_PROC_THREAD_H */
