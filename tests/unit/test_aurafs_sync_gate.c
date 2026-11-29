/* M6y: actual checkpoint sync paused at pre/post FLUSH and backend readback.
 * Host pthread interleaving, NOT kernel-SMP/all-operation synchronization. */
#define main aurafs_historical_main
#include "test_aurafs_m6.c"
#undef main
#include <pthread.h>
#include <time.h>

static pthread_mutex_t pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cond = PTHREAD_COND_INITIALIZER;
static int armed, paused, resume_io, fail_io, stage, sync_flushes;
static uint64_t target;
static void pause_here(void) {
    pthread_mutex_lock(&pause_lock);
    if (armed) {
        armed = 0; paused = 1; pthread_cond_broadcast(&pause_cond);
        while (!resume_io) pthread_cond_wait(&pause_cond, &pause_lock);
    }
    pthread_mutex_unlock(&pause_lock);
}
static int pausing_flush(void *ctx) {
    int rc = device_flush(ctx); sync_flushes++;
    if (armed && ((stage == 0 && sync_flushes == 1) || (stage == 1 && sync_flushes == 2))) {
        pause_here(); if (fail_io) return -EIO;
    }
    return rc;
}
static int pausing_rd(void *ctx, uint64_t lba, uint32_t n, void *buf) {
    int rc = rd(ctx, lba, n, buf);
    if (armed && stage == 2 && sync_flushes == 2 && lba == target / 512) {
        pause_here(); if (fail_io) return -EIO;
    }
    return rc;
}
static void busy_sync(void) {
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    uint32_t gate = __atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED);
    assert(btrfs_ops.sync(NULL) == -EBUSY);
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)));
    assert(reads == all_backend_reads && probes == capacity_probes);
    assert(attempts == format_write_count && barriers == flush_calls && hits == ah && misses == am);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED) == gate);
}
static int sync_rc;
static void *syncing(void *unused) { (void)unused; sync_rc = btrfs_ops.sync(NULL); return NULL; }
static void run_paused(struct vnode *v, int where, int fail, int pinned) {
    struct aurafs_snapshot pin = {0};
    if (pinned) assert(aurafs_snapshot_create(&pin) == 0);
    assert(btrfs_write(v, 0, "NEW!", 4) == 4);
    uint64_t generation = bm.generation, active = bm.active_super;
    target = bm.dual ? (active == BTRFS_SUPER_OFFSET ? AURAFS_MIRROR_OFFSET : BTRFS_SUPER_OFFSET) : BTRFS_SUPER_OFFSET;
    stage = where; fail_io = fail; sync_flushes = paused = resume_io = 0; armed = 1;
    pthread_t thread; assert(!pthread_create(&thread, NULL, syncing, NULL));
    pthread_mutex_lock(&pause_lock);
    struct timespec deadline; assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&pause_cond, &pause_lock, &deadline));
    pthread_mutex_unlock(&pause_lock);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_ACQUIRE) == AURAFS_ADMISSION_WRITER);
    assert(bm.generation == generation && bm.active_super == active);
    /* No vnode refs are fabricated: last iteration also has no snapshot.
     * Admission alone must exclude remount while checkpoint IO is in flight. */
    assert(!v->vfs_refs);
    remount_must_be_busy(0); remount_must_be_busy(-1); busy_sync();
    assert(btrfs_ops.open_enter(NULL) == -EBUSY);
    struct aurafs_reachability report, old_report;
    memset(&report, 0xa5, sizeof(report)); memcpy(&old_report, &report, sizeof(report));
    const struct aurafs_snapshot original = pin;
    struct aurafs_snapshot alias = pin, candidate, saved;
    memset(&candidate, 0x5a, sizeof(candidate)); saved = candidate;
    char bytes[4] = {1, 2, 3, 4};
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    assert(aurafs_reachability_audit(&report) == -EBUSY && !memcmp(&report, &old_report, sizeof(report)));
    assert(aurafs_snapshot_create(&candidate) == -EBUSY);
    assert(aurafs_snapshot_roots(&candidate, 1) == -EBUSY);
    assert(aurafs_snapshot_read(&pin, "sync-live", 0, bytes, 4) == -EBUSY);
    assert(aurafs_snapshot_release(&pin) == -EBUSY && aurafs_snapshot_release(&alias) == -EBUSY);
    assert(!memcmp(&pin, &original, sizeof(original)) && !memcmp(&alias, &original, sizeof(original)));
    assert(!memcmp(&candidate, &saved, sizeof(saved)) && bytes[0] == 1 && bytes[3] == 4);
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)));
    assert(reads == all_backend_reads && probes == capacity_probes && attempts == format_write_count && barriers == flush_calls);
    assert(hits == ah && misses == am);
    pthread_mutex_lock(&pause_lock); resume_io = 1; pthread_cond_broadcast(&pause_cond); pthread_mutex_unlock(&pause_lock);
    assert(!pthread_join(thread, NULL) && !aurafs_open_admission.state);
    if (fail) assert(sync_rc < 0 && bm.generation == generation && bm.active_super == active);
    else assert(sync_rc == 0 && bm.generation == generation + 1 && bm.active_super == target);
    /* A failed admitted sync can already have written its target. No rollback
     * or unchanged-media promise: just release admission and retry normally. */
    assert(btrfs_ops.sync(NULL) == 0 && !aurafs_open_admission.state);
    if (pinned) assert(aurafs_snapshot_read(&pin, "sync-live", 0, bytes, sizeof(bytes)) == 4);
    assert(aurafs_snapshot_release(&pin) == 0);
    assert(aurafs_reachability_audit(&report) == 0);
}
static void test_api(int dual) {
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
    struct vnode *v = btrfs_create(NULL, "sync-live");
    assert(v && btrfs_write(v, 0, "OLD!", 4) == 4 && btrfs_sync(NULL) == 0);
    assert(btrfs_ops.open_enter(NULL) == 0); busy_sync(); btrfs_ops.open_leave(NULL);
    assert(!aurafs_admission_exclusive(&aurafs_open_admission)); busy_sync();
    assert(!aurafs_admission_end_exclusive(&aurafs_open_admission));
    for (int where = 0; where < 3; where++)
        for (int fail = 0; fail < 2; fail++) run_paused(v, where, fail, 1);
    assert(aurafs_snapshot_roots(NULL, 0) == 0); run_paused(v, 2, 0, 0);
    uint64_t generation = bm.generation;
    bm.generation = UINT64_MAX; assert(btrfs_sync(NULL) < 0 && !aurafs_open_admission.state); bm.generation = generation;
    bm.mounted = 0; assert(btrfs_sync(NULL) < 0 && !aurafs_open_admission.state); bm.mounted = 1;
    if (dual) {
        audit_oom = 1; assert(btrfs_sync(NULL) < 0 && !aurafs_open_admission.state); audit_oom = 0;
    }
    assert(btrfs_sync(NULL) == 0);
    uint64_t epoch = aurafs_mount_epoch;
    assert(btrfs_init(0) == 0 && aurafs_mount_epoch == epoch + 1);
    v = btrfs_lookup(NULL, "sync-live"); char bytes[4];
    assert(v && btrfs_read(v, 0, bytes, sizeof(bytes)) == 4 && !memcmp(bytes, "NEW!", 4));
}
int main(void) {
    const struct blkdev_ops ops = { .read = pausing_rd, .write = wr, .sector_count = capacity, .flush = pausing_flush };
    assert(blkdev_register("aurafs-sync-gate", &ops, NULL, 512) == 0);
    test_api(0); test_api(1);
    puts("AuraFS M6y: PASS (legacy/v2 actual sync paused at pre/post FLUSH and readback, zero-owner remount exclusion, open/snapshot/audit/sync refusal, zero-extra-IO busy preservation, failed admitted IO/validation/OOM unwind, retry and quiet remount)");
    return 0;
}
