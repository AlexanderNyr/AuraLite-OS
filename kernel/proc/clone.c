/* kernel/proc/clone.c — clone(2), arch_prctl(2), futex(2), tkill(2)  (P9)
 *
 * Real pthread support: do_clone() with CLONE_THREAD creates a task that
 * shares the caller's address_space object, runs on a caller-supplied user
 * stack, and (optionally) gets its own TLS base via CLONE_SETTLS.  The TCB
 * owns the address_space reference; scheduler and diagnostics read the root
 * from that object instead of maintaining a duplicate PML4 field.
 * The new thread returns 0 from clone() in user mode, like fork's trampoline.
 */

#include "kernel/proc/thread.h"
#include "kernel/proc/scheduler.h"
#include "kernel/proc/signal.h"
#include "kernel/proc/usercopy.h"
#include "kernel/mm/kheap.h"
#include "kernel/mm/aspace.h"
#include "kernel/lib/errno.h"
#include "kernel/lib/kprintf.h"
#include "kernel/sync/futex.h"
#include "kernel/arch/x86_64/paging.h"
#include "kernel/arch/x86_64/cpu.h"
#include "kernel/arch/x86_64/syscall.h"
#include "kernel/arch/x86_64/tss.h"
#include "kernel/proc/clone_decls.h"   /* CLONE_* flags (single definition) */
#include "kernel/lib/assert.h"
#include <stdint.h>

/* arch_prctl codes. */
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_SET_GS 0x1001
#define ARCH_GET_GS 0x1004

/* User-mode return frame captured by the syscall entry stub: reached via
 * the syscall_saved_* per-CPU accessor macros (kernel/arch/x86_64/syscall.h)
 * -- the underlying slots live in struct cpu_local since real SMP made the
 * old .data globals racy. */
extern void fork_child_sysret(uint64_t rip, uint64_t rflags, uint64_t rsp,
                              uint64_t rbx, uint64_t rbp, uint64_t r12,
                              uint64_t r13, uint64_t r14, uint64_t r15);

/* First-run trampoline for a cloned thread: enter user mode at the clone
 * return site, on the new thread's own user stack, with RAX = 0. */
static void clone_thread_entry(void *arg) {
    (void)arg;
    tcb_t *self = sched_current();
    if (!self) thread_exit();

    /* Program the kernel/syscall stack for this thread. */
    if (self->kernel_stack) {
        uint64_t kstack = (uint64_t)self->kernel_stack + THREAD_STACK_SIZE;
        tss_set_rsp0(kstack);
        set_syscall_stack(kstack);
    }

    /* FIX_R3: install this thread's FS.base BEFORE the first user entry.
     * fork_child_sysret does not touch FS, and context.asm only applies
     * tls_base on LATER switches in; without this the child's very first
     * `mov %fs:0` read whatever FS the previous tenant of this CPU left
     * behind (observed: pthread child jumping through a garbage TCB into
     * an NX page).  FS.base == current->tls_base now holds at every user
     * entry point, matching the invariant context_switch keeps. */
    write_fs_base(self->tls_base);

    /* W32A-3: install this thread's user GS into the KERNEL_GS_BASE
     * shadow BEFORE the first user entry, the same rule as FS above.  A
     * clone() child starts with user_gs_base == 0 (fresh TCB) and its
     * own trampoline installs the real TEB via ARCH_SET_GS before any
     * user code runs; the explicit write makes the first-entry state
     * independent of which thread ran on this CPU before.  fork_child_
     * sysret's swapgs then makes the shadow live on entry to Ring 3. */
    write_kernel_gs_base(self->user_gs_base);
    ASSERT(read_kernel_gs_base() == self->user_gs_base);

    /* fork_child_sysret sets RAX=0 and SYSRETs to (rip, rflags, rsp), and
     * Q12: restores the callee-saved user registers too. */
    fork_child_sysret(self->fork_user_rip, self->fork_user_rflags,
                      self->fork_user_rsp,
                      self->fork_user_rbx, self->fork_user_rbp,
                      self->fork_user_r12, self->fork_user_r13,
                      self->fork_user_r14, self->fork_user_r15);
    thread_exit();   /* not reached */
}

int64_t do_clone(uint64_t flags, uint64_t stack, uint64_t ptid,
                 uint64_t ctid, uint64_t tls) {
    tcb_t *parent = sched_current();
    if (!parent->aspace) return -EINVAL;

    /* We only implement the thread-creation path (CLONE_VM|CLONE_THREAD).
     * fork()-style clone (no CLONE_VM) is handled by SYS_FORK already. */
    if (!(flags & CLONE_THREAD) || !(flags & CLONE_VM))
        return -ENOSYS;

    /* A new thread must run on its own user stack. */
    if (stack == 0)
        return -EINVAL;

    /* Capture the user-mode return frame for the new thread.  The caller's
     * saved_user_* fields hold the SYSCALL entry frame; fall back to the live
     * globals when not yet recorded. */
    uint64_t user_rip = parent->saved_user_rip ? parent->saved_user_rip
                                               : syscall_saved_rcx;
    uint64_t user_rflags = parent->saved_user_rip ? parent->saved_user_rflags
                                                  : syscall_saved_r11;

    /* FIX_R3: this block used to rely on cli so "the scheduler can't run
     * the half-initialised TCB" — on SMP that only stops the LOCAL cpu. A
     * remote cpu could steal and run the child mid-initialisation
     * (observed: the first pthread child intermittently ran with
     * tls_base == 0 / under the kernel PML4).  The child is now created
     * UNSTARTED and published only after every field below is in place;
     * cli still guards the create→start sequence against our own
     * preemption. */
    uint64_t rflags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(rflags));

    tcb_t *child = kthread_create_unstarted(clone_thread_entry, NULL,
                                            "pthread");
    if (!child) {
        if (rflags & 0x200ULL) __asm__ volatile ("sti" ::: "memory");
        return -ENOMEM;
    }

    /* The parent is currently executing and therefore owns a live reference.
     * Take the child's sole address_space reference before publishing either
     * pointer in the unpublished TCB. */
    address_space_t *shared_aspace = parent->aspace;
    if (address_space_get(shared_aspace) != 0) {
        (void)thread_abort_unstarted(child);
        if (rflags & 0x200ULL) __asm__ volatile ("sti" ::: "memory");
        return -ESRCH;
    }
    child->aspace = shared_aspace;
    /* CLONE_THREAD tasks are not waitpid children.  Keep a scalar PPID only;
     * retaining the creator TCB pointer would outlive that TCB on exit. */
    child->parent = NULL;
    proc_set_parent_pid(child, parent->id);

    /* User return frame: resume at the clone call site, on the new stack.
     * Q12: callee-saved user registers snapshot (see thread.h). */
    child->fork_user_rip    = user_rip;
    child->fork_user_rflags = user_rflags;
    child->fork_user_rsp    = stack;
    child->fork_user_rbx    = parent ? parent->saved_user_rbx : 0;
    child->fork_user_rbp    = parent ? parent->saved_user_rbp : 0;
    child->fork_user_r12    = parent ? parent->saved_user_r12 : 0;
    child->fork_user_r13    = parent ? parent->saved_user_r13 : 0;
    child->fork_user_r14    = parent ? parent->saved_user_r14 : 0;
    child->fork_user_r15    = parent ? parent->saved_user_r15 : 0;

    /* Thread-group bookkeeping. */
    child->tgid       = parent->tgid ? parent->tgid : parent->id;
    child->is_pthread = 1;

    /* CLONE_FILES: threads SHARE one fd table (pointer + refcount), as in
     * Linux — a fork-style snapshot here once gave each thread a private
     * copy, so a file opened by one thread was EBADF in another (WR-2:
     * 7-Zip's panel thread opened the archive, its extract worker could
     * not read it).
     * FD-table fix: drop the child's creation-time table before taking the
     * shared ref (it is empty -- the child has not run -- so unref just
     * frees it); if the parent somehow has no table, the child keeps its
     * own rather than inheriting NULL. */
    if (parent->fdtab) {
        fdtab_unref(child->fdtab);
        child->fdtab = fdtab_ref(parent->fdtab);
    }

    /* Inherit credentials, pgid/sid, controlling tty, cwd, signal dispositions. */
    child->uid = parent->uid; child->euid = parent->euid; child->suid = parent->suid;
    child->gid = parent->gid; child->egid = parent->egid; child->sgid = parent->sgid;
    child->ngroups = parent->ngroups;
    for (int i = 0; i < parent->ngroups; i++)
        child->supplementary_gids[i] = parent->supplementary_gids[i];
    child->umask = parent->umask;
    child->pgid = parent->pgid;
    child->sid  = parent->sid;
    child->ctty = parent->ctty;
    child->is_session_leader = 0;
    for (int s = 0; s < NSIG; s++) child->sig_actions[s] = parent->sig_actions[s];
    child->sig_mask = parent->sig_mask;
    /* W32A-14: the program break is a THREAD-GROUP property, not a
     * per-thread snapshot.  The old `child->brk = parent->brk` copy gave
     * the child a private high-water mark: any sbrk() the child performed
     * never propagated back, and after the child exited, the parent's
     * stale brk made its next sbrk(0) hand out memory the child had
     * already allocated — observed live as 7zFM's CAgentFolder 320-byte
     * block at 0x41e0f020 (allocated by the archive-open thread) being
     * re-issued to the main thread as a 46-byte UString buffer, the second
     * vtable call then faulting GP#0 in GetArcProp.  Lazily create one
     * shared, refcounted cell per group; every member's brk syscall then
     * reads and advances the same value.  We run with interrupts off
     * (FIX_R3 section above), so the create/refs++ pair is atomic. */
    if (!parent->sh_brk) {
        parent->sh_brk = kmalloc(sizeof(struct sh_brk));
        if (!parent->sh_brk) {
            address_space_t *dead_as = child->aspace;
            child->aspace = NULL;
            (void)address_space_release(dead_as, NULL);
            child->parent = NULL;
            proc_set_parent_pid(child, 0);
            int abort_rc = thread_abort_unstarted(child);
            if (abort_rc != 0)
                kprintf("[clone] FATAL: failed to abort incomplete pthread "
                        "(rc=%d)\n", abort_rc);
            if (rflags & 0x200ULL) __asm__ volatile("sti" ::: "memory");
            return -ENOMEM;
        }
        parent->sh_brk->brk  = parent->brk;
        parent->sh_brk->refs = 1;
        spinlock_init(&parent->sh_brk->lock);
    }
    child->sh_brk = parent->sh_brk;
    child->sh_brk->refs++;
    child->brk = parent->sh_brk->brk;   /* private snapshot, kept coherent */
    child->persona = parent->persona;   /* LX_COMPAT L1: threads inherit
                                         * the process's number map */
    /* W32A-11: CLONE_VM shares one address_space object, so every sibling
     * sees the same VMA list and mmap allocator state.  This is required for
     * lazy thread-stack faults: mappings inserted by either the parent or a
     * child are visible to the whole thread group.  address_space::vma_lock
     * serializes those updates; the list is freed only when the final TCB
     * drops its address_space reference. */
    for (int i = 0; i < VFS_PATH_MAX && parent->cwd[i]; i++) child->cwd[i] = parent->cwd[i];

    /* CLONE_SETTLS: record the thread's TLS base.  It becomes FS.base at
     * the child's first user entry (clone_thread_entry) and on every later
     * context switch (context.asm) — the kernel invariant is that FS.base
     * always equals the current thread's tls_base. */
    if (flags & CLONE_SETTLS)
        child->tls_base = tls;

    /* CLONE_CHILD_CLEARTID: on thread exit, zero *ctid and futex-wake it. */
    if (flags & CLONE_CHILD_CLEARTID)
        child->clear_tid_addr = ctid;

    parent->n_children++;

    /* All fields are set: publish.  From here on the child may run on any
     * cpu — including before the SETTID stores below (it does not read
     * them). */
    kthread_start(child);

    if (rflags & 0x200ULL) __asm__ volatile ("sti" ::: "memory");

    /* CLONE_PARENT_SETTID / CLONE_CHILD_SETTID: publish the new TID. */
    if (flags & CLONE_PARENT_SETTID) {
        uint32_t tid = (uint32_t)child->id;
        (void)copy_to_user((void *)(uintptr_t)ptid, &tid, sizeof(tid));
    }
    if (flags & CLONE_CHILD_SETTID) {
        uint32_t tid = (uint32_t)child->id;
        (void)copy_to_user((void *)(uintptr_t)ctid, &tid, sizeof(tid));
    }

    return (int64_t)child->id;
}

int64_t do_arch_prctl(int code, uint64_t addr) {
    tcb_t *cur = sched_current();
    if (!cur) return -EINVAL;

    switch (code) {
    case ARCH_SET_FS:
        cur->tls_base = addr;
        write_fs_base(addr);   /* FIX_R3: MSR path; wrfsbase #UDs here */
        return 0;
    case ARCH_GET_FS:
        if (copy_to_user((void *)(uintptr_t)addr, &cur->tls_base,
                         sizeof(cur->tls_base)) != 0)
            return -EFAULT;
        return 0;
    /* W32A-3: the user GS base (the thread's Win32 TEB-lite).  Only the
     * SHADOW is written: GS.base itself is the cpu_local anchor while
     * Ring 0 runs, and writing it here would blind the kernel.  The new
     * value goes live at the next swapgs to Ring 3. */
    case ARCH_SET_GS:
        cur->user_gs_base = addr;
        write_kernel_gs_base(addr);   /* MSR path; wrgsbase #UDs here */
        ASSERT(read_kernel_gs_base() == addr);
        return 0;
    case ARCH_GET_GS:
        if (copy_to_user((void *)(uintptr_t)addr, &cur->user_gs_base,
                         sizeof(cur->user_gs_base)) != 0)
            return -EFAULT;
        return 0;
    default:
        return -EINVAL;
    }
}

int64_t do_futex(uint64_t uaddr, int op, uint32_t val, uint64_t timeout,
                 uint32_t *uaddr2, uint32_t val3) {
    (void)timeout;   /* timed waits block indefinitely; the ladder apps
                      * use only untimed internal locks (honest limit) */

    /* The op encodes the command in the low bits with FUTEX_PRIVATE_FLAG
     * (128) and FUTEX_CLOCK_REALTIME (256) or-ed on; 0x7f keeps only the
     * command (both flags are above it). */
    int cmd = op & 0x7f;
    switch (cmd) {
    case FUTEX_WAIT:
        return futex_wait((uint32_t *)(uintptr_t)uaddr, val);
    case FUTEX_WAKE:
        return futex_wake((uint32_t *)(uintptr_t)uaddr, (int)val);
    case FUTEX_WAIT_BITSET:
        return futex_wait_bitset((uint32_t *)(uintptr_t)uaddr, val, val3);
    case FUTEX_WAKE_BITSET:
        return futex_wake_bitset((uint32_t *)(uintptr_t)uaddr, (int)val, val3);
    case FUTEX_REQUEUE:
        return futex_requeue((uint32_t *)(uintptr_t)uaddr, (int)val,
                             uaddr2, 0);
    case FUTEX_CMP_REQUEUE:
        return futex_requeue((uint32_t *)(uintptr_t)uaddr, (int)val,
                             uaddr2, val3);
    default:
        return -ENOSYS;
    }
}

int64_t do_tkill(int64_t tid, int sig) {
    if (sig < 0 || sig >= NSIG) return -EINVAL;
    tcb_t *t = thread_get_by_pid((uint64_t)tid);
    if (!t) return -ESRCH;
    if (sig != 0) signal_send(t, sig);
    thread_put_ref(t);
    return 0;
}
