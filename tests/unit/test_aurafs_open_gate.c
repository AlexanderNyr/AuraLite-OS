/* M6v: exact admission + VFS wrapper, actual driver lookup, modeled OFD ref.
 * POSIX threads only in host test; not a kernel-scheduler/SMP proof. */
#define main aurafs_historical_main
#include "test_aurafs_m6.c"
#undef main
#include "kernel/fs/vfs_open_guard.h"
#include <pthread.h>

static struct vfs_mount table[VFS_MAX_MOUNTS];
int vfsm_slots(void) { return VFS_MAX_MOUNTS; }
const struct vfs_mount *vfsm_get(int i) {
    return i >= 0 && i < VFS_MAX_MOUNTS && table[i].in_use ? &table[i] : NULL;
}
static void mounts(void) {
    memset(table, 0, sizeof(table)); table[0].in_use = 1; table[0].ops = &btrfs_ops;
    table[1] = table[0]; /* identical ops/data acquired just once */
}
static unsigned bodies, left, entered;
static int fault_enter(void *p) { (void)p; entered++; return -EIO; }
static void fault_leave(void *p) { (void)p; left++; }
static const struct vfs_ops fault_ops = { .open_enter = fault_enter, .open_leave = fault_leave };
static const struct vfs_ops broken_ops = { .open_enter = fault_enter };
static int error_body(const char *p, int f, int m) {
    (void)p; (void)f; (void)m; bodies++;
    assert(aurafs_open_admission.state == AURAFS_ADMISSION_WRITER); return -ENOENT;
}
static void test_unwind(void) {
    mounts(); bodies = left = entered = 0;
    assert(vfs_open_with_guard("absent", 0, 0, error_body) == -ENOENT);
    assert(bodies == 1 && aurafs_open_admission.state == 0);
    table[2].in_use = 1; table[2].ops = &fault_ops;
    assert(vfs_open_with_guard("absent", 0, 0, error_body) == -EIO);
    assert(bodies == 1 && entered == 1 && left == 0 && aurafs_open_admission.state == 0);
    table[2].ops = &broken_ops;
    assert(vfs_open_with_guard("absent", 0, 0, error_body) == -EINVAL);
    assert(bodies == 1 && entered == 1 && aurafs_open_admission.state == 0);
    mounts(); assert(aurafs_admission_exclusive(&aurafs_open_admission) == 0);
    assert(vfs_open_with_guard("absent", 0, 0, error_body) == -EBUSY && bodies == 1);
    assert(aurafs_admission_end_exclusive(&aurafs_open_admission) == 0);
    assert(aurafs_admission_leave(&aurafs_open_admission) < 0);
    assert(aurafs_admission_end_exclusive(&aurafs_open_admission) < 0);
    aurafs_open_admission.state = AURAFS_ADMISSION_READERS;
    assert(btrfs_ops.open_enter(NULL) == -EBUSY && aurafs_open_admission.state == AURAFS_ADMISSION_READERS);
    aurafs_open_admission.state = 0;
    /* AuraFS is a singleton gate: distinct data aliases cannot nest an
     * exclusive lease. Fail closed and unwind the first; never reset it. */
    table[1].fs_data = table + 1;
    struct vfs_open_guard g;
    assert(vfs_open_guard_begin(&g) == -EBUSY && g.count == 0 && aurafs_open_admission.state == 0);
}
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int phase, go;
static struct vnode *opened;
static int handoff_body(const char *path, int flags, int mode) {
    (void)flags; (void)mode;
    assert(aurafs_open_admission.state == AURAFS_ADMISSION_WRITER);
    opened = btrfs_lookup(NULL, path); assert(opened && !opened->vfs_refs);
    pthread_mutex_lock(&lock); phase = 1; pthread_cond_broadcast(&cond);
    while (!go) pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    /* Same ordering as actual ofd_new: increment before returning an FD. */
    __atomic_add_fetch(&opened->vfs_refs, 1, __ATOMIC_SEQ_CST);
    return 7;
}
static void *opening(void *p) {
    (void)p; assert(vfs_open_with_guard("open-live", 0, 0, handoff_body) == 7); return NULL;
}
static void test_handoff(int dual) {
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
    struct vnode *v = btrfs_create(NULL, "open-live");
    assert(v && btrfs_write(v, 0, "LIVE", 4) == 4 && btrfs_sync(NULL) == 0);
    mounts(); phase = go = 0;
    pthread_t thread; assert(!pthread_create(&thread, NULL, opening, NULL));
    pthread_mutex_lock(&lock);
    while (!phase) pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    /* Deterministically pause after actual lookup, before first OFD ref. */
    remount_must_be_busy(0); remount_must_be_busy(-1);
    assert(opened && !opened->vfs_refs && aurafs_open_admission.state == AURAFS_ADMISSION_WRITER);
    pthread_mutex_lock(&lock); go = 1; pthread_cond_broadcast(&cond); pthread_mutex_unlock(&lock);
    assert(!pthread_join(thread, NULL));
    assert(aurafs_open_admission.state == 0 && opened->vfs_refs == 1);
    remount_must_be_busy(0); /* lease now handed over to M6u's vnode owner */
    char out[8]; assert(btrfs_read(opened, 0, out, sizeof(out)) == 4 && !memcmp(out, "LIVE", 4));
    __atomic_sub_fetch(&opened->vfs_refs, 1, __ATOMIC_SEQ_CST);
    uint64_t epoch = aurafs_mount_epoch;
    assert(btrfs_init(0) == 0 && aurafs_mount_epoch == epoch + 1);
    assert(aurafs_open_admission.state == 0);
    /* Real admitted error must release exclusive state too. */
    bc_init(); fail_super_read = 1;
    assert(btrfs_init(0) < 0 && aurafs_open_admission.state == 0); fail_super_read = 0;
    assert(btrfs_init(0) == 0);
}
static struct aurafs_admission stress_gate;
static unsigned active_readers, active_writer, successes;
static void *stress_reader(void *p) {
    (void)p;
    for (unsigned i = 0; i < 20000; i++) {
        if (aurafs_admission_enter(&stress_gate)) continue;
        __atomic_add_fetch(&active_readers, 1, __ATOMIC_SEQ_CST);
        assert(!__atomic_load_n(&active_writer, __ATOMIC_SEQ_CST));
        __atomic_sub_fetch(&active_readers, 1, __ATOMIC_SEQ_CST);
        assert(!aurafs_admission_leave(&stress_gate));
    }
    return NULL;
}
static void *stress_writer(void *p) {
    (void)p;
    for (unsigned i = 0; i < 20000; i++) {
        if (aurafs_admission_exclusive(&stress_gate)) continue;
        assert(!__atomic_load_n(&active_readers, __ATOMIC_SEQ_CST));
        assert(!__atomic_exchange_n(&active_writer, 1, __ATOMIC_SEQ_CST));
        successes++;
        __atomic_store_n(&active_writer, 0, __ATOMIC_SEQ_CST);
        assert(!aurafs_admission_end_exclusive(&stress_gate));
    }
    return NULL;
}
int main(void) {
    const struct blkdev_ops ops = { .read = rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-open-gate", &ops, NULL, 512) == 0);
    test_unwind(); test_handoff(0); test_handoff(1);
    pthread_t workers[5];
    for (int i = 0; i < 5; i++) assert(!pthread_create(&workers[i], NULL, i == 4 ? stress_writer : stress_reader, NULL));
    for (int i = 0; i < 5; i++) assert(!pthread_join(workers[i], NULL));
    assert(!stress_gate.state && !active_readers && !active_writer);
    /* Try-only admission intentionally provides no fairness/progress bound. */
    printf("AuraFS M6v: PASS (legacy/v2 deterministic lookup-to-OFD handoff, exclusive open refusal, unwind/dedup/counter bounds, 100000 threaded admission attempts; writer successes=%u, no fairness claim)\n", successes);
    return 0;
}
