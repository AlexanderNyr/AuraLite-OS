/* libc/src/pthread/pthread.c — pthread runtime (P9)
 *
 * Threading model on AuraLite: SYS_CLONE (56) creates a task that shares the
 * caller's address space and resumes in user mode at the clone call site with
 * RAX == 0 (child) or RAX == tid (parent) — analogous to fork().  Because the
 * child resumes on a *fresh* user stack, it cannot see the parent's local
 * variables, so we hand the thread's (start_routine, arg) to the child through
 * its TLS base: the child reads them back via %fs and then runs the routine.
 */

#include "pthread.h"
#include "pthread_tls.h"   /* struct pthread_tcb — shared with libc's errno */
#include "unistd.h"
#include "sys/mman.h"
#include "string.h"
#include "errno.h"
#include "stdlib.h"
#include "signal.h"

#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_THREAD         0x00010000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000

#define PTHREAD_STACK_SIZE (1024 * 1024)   /* 1 MiB per thread */

/* syscall() is declared in <unistd.h> with a fixed 7-argument prototype. */

/* The per-thread control block itself is defined once, in pthread_tls.h:
 * it is shared with libc's TLS-backed errno (FIX_R3), which reads
 * tcb->errno_cell through %fs:0 from any thread, including the main one. */

static pthread_key_t next_key = 1;
static void *key_destructor[64];

/* pthread_t is the kernel tid, so pthread_join() needs a way back to the
 * joined thread's TCB (where tid_futex lives).  A small fixed table is
 * enough: a slot is claimed at create time and freed by the join.  If it is
 * ever full, join falls back to the historical bounded spin. */
#define PTHREAD_JOIN_SLOTS 64
static struct {
    volatile long tid;                 /* 0 = free, -1 = being claimed */
    struct pthread_tcb *tcb;
} join_slot[PTHREAD_JOIN_SLOTS];

static int join_slot_claim(void) {
    for (int i = 0; i < PTHREAD_JOIN_SLOTS; i++)
        if (__sync_bool_compare_and_swap(&join_slot[i].tid, 0, -1)) return i;
    return -1;
}

static int join_slot_find(long tid) {
    for (int i = 0; i < PTHREAD_JOIN_SLOTS; i++)
        if (__atomic_load_n(&join_slot[i].tid, __ATOMIC_ACQUIRE) == tid) return i;
    return -1;
}

/* First user code the cloned child runs.  The child returns from the
 * clone() syscall with RAX=0 on its bare new stack; the return address
 * consumed by syscall()'s final `ret` is the one pthread_create() seeds
 * at the top of that stack, and it points HERE — the child therefore never
 * returns into pthread_create() itself.  FS.base is already this TCB (the
 * kernel installs tls_base before the first user entry), so ptls_self()
 * is valid immediately. */
static void __attribute__((noreturn)) pthread_child_main(void) {
    struct pthread_tcb *me = ptls_self();
    void *rv = me->start_routine(me->arg);
    me->retval = rv;
    pthread_exit(rv);
    for (;;) { }   /* pthread_exit does not return */
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   void *(*start_routine)(void *), void *arg) {
    (void)attr;

    void *stack = mmap(NULL, PTHREAD_STACK_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED)
        return EAGAIN;

    /* Place the TCB at the top of the new thread's stack region. */
    char *top = (char *)stack + PTHREAD_STACK_SIZE;
    top -= sizeof(struct pthread_tcb);
    top = (char *)((uintptr_t)top & ~0xFULL);   /* 16-byte align */
    struct pthread_tcb *tcb = (struct pthread_tcb *)top;
    tcb->self          = tcb;
    tcb->errno_cell    = 0;       /* FIX_R3: a fresh thread starts with errno 0 */
    tcb->start_routine = start_routine;
    tcb->arg           = arg;
    tcb->retval        = NULL;
    tcb->stack_base    = stack;
    tcb->stack_size    = PTHREAD_STACK_SIZE;
    /* Non-zero until the kernel's CLONE_CHILD_CLEARTID exit path stores 0
     * and futex-wakes it: that transition is what pthread_join() waits on. */
    tcb->tid_futex     = 1;

    /* The child's user stack starts just BELOW the TCB.  Seed it with a
     * two-qword frame so the child's very first `ret` (the one closing
     * syscall() in the shared libc text) lands in pthread_child_main()
     * with a valid %rsp alignment of 8 mod 16, exactly as if called:
     *
     *     [tcb - 16] = pthread_child_main    <- RIP after the first ret
     *     [tcb -  8] = pad                   <- RSP after the first ret
     *
     * Without the seed the child popped its own TCB pointer as the return
     * address and fetched from the NX stack (R3 bring-up, first #PF). */
    uint64_t child_sp = (((uint64_t)tcb) & ~0xFULL) - 16;
    uint64_t *seed = (uint64_t *)child_sp;
    seed[0] = (uint64_t)(uintptr_t)pthread_child_main;
    seed[1] = 0;

    long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                 CLONE_THREAD | CLONE_SETTLS | CLONE_CHILD_CLEARTID;

    int slot = join_slot_claim();
    if (slot >= 0) join_slot[slot].tcb = tcb;

    long tid = (long)syscall(56, (uint64_t)flags, child_sp,
                             /*ptid*/ 0,
                             /*ctid*/ (uint64_t)&tcb->tid_futex,
                             /*tls */ (uint64_t)tcb, 0);

    /* tid == 0 in the child cannot be observed here: the child's stack was
     * seeded so that it never executes this comparison.  Negative is an
     * error, positive is the child's tid (parent). */
    if (tid < 0) {
        if (slot >= 0) __atomic_store_n(&join_slot[slot].tid, 0, __ATOMIC_RELEASE);
        munmap(stack, PTHREAD_STACK_SIZE);
        return EAGAIN;
    }

    if (slot >= 0) __atomic_store_n(&join_slot[slot].tid, tid, __ATOMIC_RELEASE);
    if (thread) *thread = (pthread_t)tid;
    return 0;
}

int pthread_join(pthread_t thread, void **retval) {
    int slot = join_slot_find((long)thread);
    if (slot < 0) {
        /* Not created by this pthread_create (or the slot table was full):
         * keep the historical cooperative spin rather than fail. */
        if (retval) *retval = NULL;
        for (volatile int i = 0; i < 1000000; i++) { }
        return 0;
    }
    struct pthread_tcb *tcb = join_slot[slot].tcb;

    /* Wait for the kernel's CLONE_CHILD_CLEARTID store (tid_futex -> 0,
     * then FUTEX_WAKE).  FUTEX_WAIT returns at once if the word already
     * changed, so a thread that exited before we got here costs nothing. */
    for (;;) {
        int v = __atomic_load_n(&tcb->tid_futex, __ATOMIC_ACQUIRE);
        if (v == 0) break;
        syscall(530, (uint64_t)(uintptr_t)&tcb->tid_futex, 0 /*FUTEX_WAIT*/,
                (uint64_t)(unsigned)v, 0, 0, 0);
    }

    if (retval) *retval = tcb->retval;
    __atomic_store_n(&join_slot[slot].tid, 0, __ATOMIC_RELEASE);
    return 0;
}

void pthread_exit(void *retval) {
    /* Publish the value for pthread_join() before the kernel clears
     * tid_futex on the way out. */
    struct pthread_tcb *me = ptls_self();
    if (me) me->retval = retval;
    /* SYS_EXIT terminates this task; the kernel performs CLONE_CHILD_CLEARTID
     * (zero *ctid + FUTEX_WAKE) so a joiner can observe completion. */
    _exit(0);
}

pthread_t pthread_self(void) {
    return (pthread_t)getpid();
}

/* ---- mutex (futex-backed) ---- */
int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) {
    (void)a;
    m->lock = 0;
    m->owner = 0;
    m->recursive = 0;
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *m) { (void)m; return 0; }

int pthread_mutex_lock(pthread_mutex_t *m) {
    while (__sync_lock_test_and_set(&m->lock, 1)) {
        syscall(530, (uint64_t)&m->lock, 0 /*FUTEX_WAIT*/, 1, 0, 0, 0);
    }
    m->owner = (uint32_t)pthread_self();
    return 0;
}

int pthread_mutex_unlock(pthread_mutex_t *m) {
    __sync_lock_release(&m->lock);
    syscall(530, (uint64_t)&m->lock, 1 /*FUTEX_WAKE*/, 1, 0, 0, 0);
    return 0;
}

int pthread_mutex_trylock(pthread_mutex_t *m) {
    if (__sync_lock_test_and_set(&m->lock, 1) == 0) {
        m->owner = (uint32_t)pthread_self();
        return 0;
    }
    return EBUSY;
}

/* ---- cond ---- */
int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) {
    (void)a;
    c->state = 0;
    c->waiters = 0;
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *c) { (void)c; return 0; }

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    uint32_t seq = c->state;
    pthread_mutex_unlock(m);
    syscall(530, (uint64_t)&c->state, 0 /*FUTEX_WAIT*/, seq, 0, 0, 0);
    pthread_mutex_lock(m);
    return 0;
}

int pthread_cond_signal(pthread_cond_t *c) {
    __sync_fetch_and_add(&c->state, 1);
    syscall(530, (uint64_t)&c->state, 1 /*FUTEX_WAKE*/, 1, 0, 0, 0);
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t *c) {
    __sync_fetch_and_add(&c->state, 1);
    syscall(530, (uint64_t)&c->state, 1 /*FUTEX_WAKE*/, 0x7FFFFFFF, 0, 0, 0);
    return 0;
}

/* ---- key ---- */
int pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
    *key = next_key++;
    if (*key < 64) key_destructor[*key] = (void *)destructor;
    return 0;
}

int pthread_key_delete(pthread_key_t key) { (void)key; return 0; }

void *pthread_getspecific(pthread_key_t key) { (void)key; return NULL; }

int pthread_setspecific(pthread_key_t key, const void *value) {
    (void)key; (void)value;
    return 0;
}

/* ---- once ---- */
int pthread_once(pthread_once_t *once_control, void (*init_routine)(void)) {
    if (__sync_val_compare_and_swap(&once_control->done, 0, 1) == 0) {
        init_routine();
    }
    return 0;
}

/* ---- Q6: Cancellation ---- */

int pthread_cancel(pthread_t thread) {
    /* Send SIGTERM (could use a dedicated realtime signal). */
    return syscall(531, (uint64_t)thread, (uint64_t)SIGTERM, 0, 0, 0, 0) ? errno : 0;
}

int pthread_setcancelstate(int state, int *oldstate) {
    if (oldstate) *oldstate = PTHREAD_CANCEL_ENABLE;
    (void)state;
    return 0;
}

int pthread_setcanceltype(int type, int *oldtype) {
    if (oldtype) *oldtype = PTHREAD_CANCEL_DEFERRED;
    (void)type;
    return 0;
}

void pthread_testcancel(void) {
    /* No-op stub; cancellation points check a TLS flag. */
}

/* ---- Q6: Extended attributes ---- */

int pthread_attr_setstacksize(pthread_attr_t *a, size_t s) {
    a->stacksize = s;
    return 0;
}

int pthread_attr_getstacksize(const pthread_attr_t *a, size_t *s) {
    *s = a->stacksize ? a->stacksize : 8 * 1024 * 1024;
    return 0;
}

int pthread_attr_setstack(pthread_attr_t *a, void *sp, size_t s) {
    a->stackaddr = sp;
    a->stacksize = s;
    return 0;
}

int pthread_attr_getstack(const pthread_attr_t *a, void **sp, size_t *s) {
    *sp = a->stackaddr;
    *s = a->stacksize;
    return 0;
}

int pthread_attr_setdetachstate(pthread_attr_t *a, int s) {
    (void)a;
    (void)s;
    return 0;
}

int pthread_attr_getdetachstate(const pthread_attr_t *a, int *s) {
    (void)a;
    *s = PTHREAD_CREATE_JOINABLE;
    return 0;
}
