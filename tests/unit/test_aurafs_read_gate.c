/* M6z: actual file read paused in metadata/second data backend reads.
 * Host pthread scheduling, not kernel-SMP/all-operation synchronization. */
#define main aurafs_historical_main
#include "test_aurafs_m6.c"
#undef main
#include <pthread.h>
#include <time.h>

#define READ_LENGTH (DATA_PAYLOAD + 31)
static uint8_t pattern[READ_LENGTH], output[READ_LENGTH];
static pthread_mutex_t pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cond = PTHREAD_COND_INITIALIZER;
static int armed, paused, resume_io, fail_io;
static uint64_t pause_lba;
static int pausing_rd(void *ctx, uint64_t lba, uint32_t n, void *buf) {
    int rc = rd(ctx, lba, n, buf);
    pthread_mutex_lock(&pause_lock);
    if (armed && lba == pause_lba) {
        armed = 0; paused = 1; pthread_cond_broadcast(&pause_cond);
        while (!resume_io) pthread_cond_wait(&pause_cond, &pause_lock);
        if (fail_io) rc = -EIO;
    }
    pthread_mutex_unlock(&pause_lock);
    return rc;
}
static void busy_read(struct vnode *v) {
    uint8_t bytes[16], saved[16]; memset(bytes, 0xa5, sizeof(bytes)); memcpy(saved, bytes, sizeof(saved));
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    uint32_t gate = __atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED);
    assert(btrfs_ops.read(v, 0, bytes, sizeof(bytes)) == -EBUSY);
    assert(btrfs_ops.read(NULL, 0, bytes, sizeof(bytes)) == -EBUSY);
    assert(btrfs_ops.read(NULL, UINT64_MAX, NULL, 0) == -EBUSY);
    assert(!memcmp(bytes, saved, sizeof(saved)));
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)));
    assert(reads == all_backend_reads && probes == capacity_probes);
    assert(attempts == format_write_count && barriers == flush_calls && hits == ah && misses == am);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED) == gate);
}
static struct vnode *reading;
static int64_t read_rc;
static void *reader(void *unused) {
    (void)unused; read_rc = btrfs_ops.read(reading, 0, output, sizeof(output)); return NULL;
}
static void run_paused(struct vnode *v, int data, int fail, int pinned) {
    struct aurafs_snapshot pin = {0}; if (pinned) assert(aurafs_snapshot_create(&pin) == 0);
    pause_lba = (data ? extent_get(v->inode_id, DATA_PAYLOAD) : bm.tree_root_lba) / 512;
    assert(pause_lba); bc_init(); /* fixture writes sync'd BEFORE entering this helper */
    memset(output, 0x6c, sizeof(output)); reading = v;
    armed = 1; paused = resume_io = 0; fail_io = fail;
    int old_writes = format_write_count, old_flushes = flush_calls;
    pthread_t thread; assert(!pthread_create(&thread, NULL, reader, NULL));
    pthread_mutex_lock(&pause_lock);
    struct timespec deadline; assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&pause_cond, &pause_lock, &deadline));
    pthread_mutex_unlock(&pause_lock);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_ACQUIRE) == AURAFS_ADMISSION_WRITER);
    size_t prefix = data ? DATA_PAYLOAD : 0;
    assert(!memcmp(output, pattern, prefix));
    for (size_t i = prefix; i < sizeof(output); i++) assert(output[i] == 0x6c);
    assert(!v->vfs_refs); remount_must_be_busy(0); remount_must_be_busy(-1); busy_read(v);
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    struct aurafs_reachability report, old_report; memset(&report, 0xa5, sizeof(report)); memcpy(&old_report, &report, sizeof(report));
    const struct aurafs_snapshot original = pin;
    struct aurafs_snapshot alias = pin, candidate, saved; memset(&candidate, 0x5a, sizeof(candidate)); saved = candidate;
    char bytes[4] = {1, 2, 3, 4};
    assert(btrfs_ops.sync(NULL) == -EBUSY && btrfs_ops.open_enter(NULL) == -EBUSY);
    assert(aurafs_reachability_audit(&report) == -EBUSY && !memcmp(&report, &old_report, sizeof(report)));
    assert(aurafs_snapshot_create(&candidate) == -EBUSY && aurafs_snapshot_roots(&candidate, 1) == -EBUSY);
    assert(aurafs_snapshot_read(&pin, "read-live", 0, bytes, sizeof(bytes)) == -EBUSY);
    assert(aurafs_snapshot_release(&pin) == -EBUSY && aurafs_snapshot_release(&alias) == -EBUSY);
    assert(!memcmp(&pin, &original, sizeof(original)) && !memcmp(&alias, &original, sizeof(original)));
    assert(!memcmp(&candidate, &saved, sizeof(saved)) && bytes[0] == 1 && bytes[3] == 4);
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes);
    pthread_mutex_lock(&pause_lock); resume_io = 1; pthread_cond_broadcast(&pause_cond); pthread_mutex_unlock(&pause_lock);
    assert(!pthread_join(thread, NULL) && !aurafs_open_admission.state);
    assert(format_write_count == old_writes && flush_calls == old_flushes);
    if (fail) {
        assert(read_rc < 0); /* existing read semantics permit a copied prefix */
        assert(!memcmp(output, pattern, prefix));
        for (size_t i = prefix; i < sizeof(output); i++) assert(output[i] == 0x6c);
    } else assert(read_rc == sizeof(output) && !memcmp(output, pattern, sizeof(output)));
    assert(btrfs_ops.read(v, 0, output, sizeof(output)) == sizeof(output) && !memcmp(output, pattern, sizeof(output)));
    assert(aurafs_snapshot_release(&pin) == 0 && btrfs_sync(NULL) == 0);
}
static void test_api(int dual) {
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
    struct vnode *v = btrfs_create(NULL, "read-live");
    assert(v && btrfs_write(v, 0, pattern, DATA_PAYLOAD) == DATA_PAYLOAD);
    /* Separate data extents by >2 blocks: cache readahead must not fetch
     * extent #2 before extent #1 has been copied to the caller. Padding
     * is allocated-but-unreferenced append space, NOT reusable free space. */
    for (unsigned i = 0; i < 8; i++) assert(blk_alloc());
    assert(btrfs_write(v, DATA_PAYLOAD, pattern + DATA_PAYLOAD, 31) == 31);
    assert(btrfs_sync(NULL) == 0);
    assert(btrfs_ops.open_enter(NULL) == 0); busy_read(v); btrfs_ops.open_leave(NULL);
    assert(!aurafs_admission_exclusive(&aurafs_open_admission)); busy_read(v);
    assert(!aurafs_admission_end_exclusive(&aurafs_open_admission));
    for (int data = 0; data < 2; data++) for (int fail = 0; fail < 2; fail++) run_paused(v, data, fail, 1);
    assert(aurafs_snapshot_roots(NULL, 0) == 0); run_paused(v, 1, 0, 0);
    assert(btrfs_ops.read(NULL, 0, output, 1) < 0 && !aurafs_open_admission.state);
    assert(btrfs_ops.read(v, 0, NULL, 1) < 0 && !aurafs_open_admission.state);
    assert(btrfs_ops.read(v, 0, NULL, 0) == 0 && !aurafs_open_admission.state);
    assert(btrfs_ops.read(v, UINT64_MAX, output, 1) == 0 && !aurafs_open_admission.state);
    assert(btrfs_ops.read(v, sizeof(pattern), output, 1) == 0 && !aurafs_open_admission.state);
    assert(btrfs_ops.read(v, 0, output, UINT64_MAX) == sizeof(pattern) && !aurafs_open_admission.state);
    struct btrfs_vinfo dir = {0}; dir.is_dir = 1;
    struct vnode directory = {0}; directory.fs_data = &dir;
    assert(btrfs_ops.read(&directory, 0, output, 1) < 0 && !aurafs_open_admission.state);
    uint64_t epoch = aurafs_mount_epoch;
    assert(btrfs_init(0) == 0 && aurafs_mount_epoch == epoch + 1);
    v = btrfs_lookup(NULL, "read-live");
    assert(v && btrfs_ops.read(v, 0, output, sizeof(output)) == sizeof(output) && !memcmp(output, pattern, sizeof(output)));
}
int main(void) {
    for (size_t i = 0; i < sizeof(pattern); i++) pattern[i] = (uint8_t)(i * 29 + 7);
    const struct blkdev_ops ops = { .read = pausing_rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-read-gate", &ops, NULL, 512) == 0);
    test_api(0); test_api(1);
    puts("AuraFS M6z: PASS (legacy/v2 actual file read paused in metadata/second-data IO, zero-owner remount exclusion, lifecycle/read refusal, zero-extra-IO busy preservation, admitted partial-error unwind, EOF/invalid/clamp paths, retry and quiet remount)");
    return 0;
}
