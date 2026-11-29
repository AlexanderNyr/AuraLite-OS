/* M6aa: actual CoW write paused before/after first private append.
 * Host pthread scheduling, not kernel-SMP/all-operation exclusion. */
#define main aurafs_historical_main
#include "test_aurafs_m6.c"
#undef main
#include <pthread.h>
#include <time.h>
#define OLD_LENGTH (DATA_PAYLOAD + 31)
#define NEW_LENGTH (DATA_PAYLOAD + 63)
static uint8_t old_bytes[OLD_LENGTH], new_bytes[NEW_LENGTH], out[NEW_LENGTH];
static pthread_mutex_t pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cond = PTHREAD_COND_INITIALIZER;
static uint64_t pause_lba;
static int armed, paused, resume_io, fail_io;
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
static void busy_write(struct vnode *v) {
    uint8_t saved[NEW_LENGTH]; memcpy(saved, new_bytes, sizeof(saved));
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    uint32_t gate = __atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED);
    assert(btrfs_ops.write(v, 0, new_bytes, sizeof(new_bytes)) == -EBUSY);
    assert(btrfs_ops.write(NULL, UINT64_MAX, NULL, 0) == -EBUSY);
    assert(!memcmp(new_bytes, saved, sizeof(saved)));
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)));
    assert(reads == all_backend_reads && probes == capacity_probes);
    assert(attempts == format_write_count && barriers == flush_calls && hits == ah && misses == am);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED) == gate);
}
static struct vnode *writing;
static int64_t write_rc;
static void *writer(void *unused) {
    (void)unused; write_rc = btrfs_ops.write(writing, 0, new_bytes, sizeof(new_bytes)); return NULL;
}
static void prepare_old(struct vnode *v) {
    /* Quiescent raw truncate is fixture setup ONLY, not covered by .write. */
    assert(btrfs_truncate(v, 0) == 0);
    assert(btrfs_write(v, 0, old_bytes, DATA_PAYLOAD) == DATA_PAYLOAD);
    /* Beyond cache's 2-block forward prefetch: second-data callback must be
     * reached after first new data block has actually been allocated/queued. */
    for (unsigned i = 0; i < 8; i++) assert(blk_alloc());
    assert(btrfs_write(v, DATA_PAYLOAD, old_bytes + DATA_PAYLOAD, 31) == 31);
    assert(btrfs_sync(NULL) == 0);
}
static void run_paused(struct vnode *v, int data, int fail, int pinned) {
    prepare_old(v);
    struct aurafs_snapshot pin = {0}; if (pinned) assert(aurafs_snapshot_create(&pin) == 0);
    uint64_t root = bm.tree_root_lba, cursor = bm.next_free_block;
    pause_lba = (data ? extent_get(v->inode_id, DATA_PAYLOAD) : root) / 512;
    assert(pause_lba); bc_init(); /* fixture already synced, no dirty erase */
    writing = v; armed = 1; paused = resume_io = 0; fail_io = fail;
    pthread_t thread; assert(!pthread_create(&thread, NULL, writer, NULL));
    pthread_mutex_lock(&pause_lock);
    struct timespec deadline; assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&pause_cond, &pause_lock, &deadline));
    pthread_mutex_unlock(&pause_lock);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_ACQUIRE) == AURAFS_ADMISSION_WRITER);
    assert(bm.tree_root_lba == root && v->size == OLD_LENGTH);
    if (data) assert(bm.next_free_block > cursor); else assert(bm.next_free_block == cursor);
    assert(!v->vfs_refs); remount_must_be_busy(0); remount_must_be_busy(-1); busy_write(v);
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    struct aurafs_reachability report, old_report; memset(&report, 0xa5, sizeof(report)); memcpy(&old_report, &report, sizeof(report));
    const struct aurafs_snapshot original = pin;
    struct aurafs_snapshot alias = pin, candidate, saved; memset(&candidate, 0x5a, sizeof(candidate)); saved = candidate;
    uint8_t bytes[4] = {1, 2, 3, 4};
    assert(btrfs_ops.read(v, 0, bytes, sizeof(bytes)) == -EBUSY);
    assert(btrfs_ops.sync(NULL) == -EBUSY && btrfs_ops.open_enter(NULL) == -EBUSY);
    assert(aurafs_reachability_audit(&report) == -EBUSY && !memcmp(&report, &old_report, sizeof(report)));
    assert(aurafs_snapshot_create(&candidate) == -EBUSY && aurafs_snapshot_roots(&candidate, 1) == -EBUSY);
    assert(aurafs_snapshot_read(&pin, "write-live", 0, bytes, sizeof(bytes)) == -EBUSY);
    assert(aurafs_snapshot_release(&pin) == -EBUSY && aurafs_snapshot_release(&alias) == -EBUSY);
    assert(!memcmp(&pin, &original, sizeof(original)) && !memcmp(&alias, &original, sizeof(original)));
    assert(!memcmp(&candidate, &saved, sizeof(saved)) && bytes[0] == 1 && bytes[3] == 4);
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && attempts == format_write_count && barriers == flush_calls);
    pthread_mutex_lock(&pause_lock); resume_io = 1; pthread_cond_broadcast(&pause_cond); pthread_mutex_unlock(&pause_lock);
    assert(!pthread_join(thread, NULL) && !aurafs_open_admission.state);
    if (fail) {
        assert(write_rc < 0 && bm.tree_root_lba == root && v->size == OLD_LENGTH);
        assert(btrfs_read(v, 0, out, sizeof(out)) == OLD_LENGTH && !memcmp(out, old_bytes, OLD_LENGTH));
        /* Admitted failure can leave append allocations/dirty unreachable
         * blocks behind; no cursor/cache/media rollback promise. */
    } else assert(write_rc == NEW_LENGTH && bm.tree_root_lba != root && v->size == NEW_LENGTH);
    assert(btrfs_write(v, 0, new_bytes, sizeof(new_bytes)) == NEW_LENGTH);
    assert(btrfs_read(v, 0, out, sizeof(out)) == NEW_LENGTH && !memcmp(out, new_bytes, NEW_LENGTH));
    if (pinned) assert(aurafs_snapshot_read(&pin, "write-live", 0, out, sizeof(out)) == OLD_LENGTH && !memcmp(out, old_bytes, OLD_LENGTH));
    assert(aurafs_snapshot_release(&pin) == 0 && btrfs_sync(NULL) == 0);
    assert(aurafs_reachability_audit(&report) == 0);
}
static void test_api(int dual) {
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
    struct vnode *v = btrfs_create(NULL, "write-live"); assert(v); prepare_old(v);
    assert(btrfs_ops.open_enter(NULL) == 0); busy_write(v); btrfs_ops.open_leave(NULL);
    assert(!aurafs_admission_exclusive(&aurafs_open_admission)); busy_write(v);
    assert(!aurafs_admission_end_exclusive(&aurafs_open_admission));
    for (int data = 0; data < 2; data++) for (int fail = 0; fail < 2; fail++) run_paused(v, data, fail, 1);
    assert(aurafs_snapshot_roots(NULL, 0) == 0); run_paused(v, 1, 0, 0);
    assert(btrfs_write(NULL, 0, new_bytes, 1) < 0 && !aurafs_open_admission.state);
    assert(btrfs_write(v, 0, NULL, 1) < 0 && !aurafs_open_admission.state);
    assert(btrfs_write(v, 0, NULL, 0) == 0 && !aurafs_open_admission.state);
    assert(btrfs_write(v, UINT64_MAX, new_bytes, 2) < 0 && !aurafs_open_admission.state);
    assert(btrfs_write(v, 0, new_bytes, UINT64_MAX) < 0 && !aurafs_open_admission.state);
    struct btrfs_vinfo dir = {0}; dir.is_dir = 1;
    struct vnode directory = {0}; directory.fs_data = &dir;
    assert(btrfs_write(&directory, 0, new_bytes, 1) < 0 && !aurafs_open_admission.state);
    uint64_t max = bm.max_block, root = bm.tree_root_lba; bm.max_block = bm.next_free_block;
    assert(btrfs_write(v, 0, new_bytes, 1) < 0 && !aurafs_open_admission.state && bm.tree_root_lba == root); bm.max_block = max;
    assert(btrfs_sync(NULL) == 0);
    uint64_t epoch = aurafs_mount_epoch;
    assert(btrfs_init(0) == 0 && aurafs_mount_epoch == epoch + 1);
    v = btrfs_lookup(NULL, "write-live");
    assert(v && btrfs_read(v, 0, out, sizeof(out)) == NEW_LENGTH && !memcmp(out, new_bytes, NEW_LENGTH));
}
int main(void) {
    for (size_t i = 0; i < sizeof(old_bytes); i++) old_bytes[i] = (uint8_t)(i * 29 + 7);
    for (size_t i = 0; i < sizeof(new_bytes); i++) new_bytes[i] = (uint8_t)(i * 17 + 3);
    const struct blkdev_ops ops = { .read = pausing_rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-write-gate", &ops, NULL, 512) == 0);
    test_api(0); test_api(1);
    puts("AuraFS M6aa: PASS (legacy/v2 actual CoW write paused before/after private append, zero-owner remount exclusion, lifecycle/read/write refusal, busy state preserved with zero extra IO, admitted IO/ENOSPC/invalid unwind, old snapshot/new live bytes, retry and quiet remount)");
    return 0;
}
