/* M6ah: exact public driver .stat, real metadata IO, and forwarding memcpy
 * publication seam. No modeled stat body; not kernel-SMP/VFS lifetime proof. */
#define memcpy stat_observed_memcpy
#define main aurafs_historical_main
#include "test_aurafs_m6.c"
#undef main
#undef memcpy
#include <string.h>
#include <pthread.h>
#include <time.h>
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int armed, paused, go, seam, fail_io;
static uint64_t root_sector;
static struct vfs_stat output;
static void *watched;
static void pause_here(void) {
    pthread_mutex_lock(&lock);
    if (armed) {
        armed = 0; paused = 1; pthread_cond_broadcast(&cond);
        while (!go) pthread_cond_wait(&cond, &lock);
    }
    pthread_mutex_unlock(&lock);
}
void *stat_observed_memcpy(void *dst, const void *src, size_t n) {
    if (dst == watched && seam == 1) pause_here();
    void *r = memcpy(dst, src, n);
    if (dst == watched && seam == 2) pause_here();
    return r;
}
static int pausing_rd(void *ctx, uint64_t lba, uint32_t n, void *buf) {
    int rc = rd(ctx, lba, n, buf);
    if (armed && seam == 0 && lba == root_sector) {
        pause_here(); if (fail_io) rc = -EIO;
    }
    return rc;
}
static struct vnode *stating;
static int stat_rc;
static void *stat_thread(void *unused) {
    (void)unused; stat_rc = btrfs_ops.stat(stating, &output); return NULL;
}
static void busy_stat(struct vnode *v) {
    struct vfs_stat st, saved; memset(&st, 0xa5, sizeof(st)); memcpy(&saved, &st, sizeof(st));
    struct remount_fingerprint a, b; remount_fingerprint(&a);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int writes = format_write_count, flushes = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    assert(btrfs_ops.stat(v, &st) == -EBUSY && btrfs_ops.stat(NULL, &st) == -EBUSY && btrfs_ops.stat(NULL, NULL) == -EBUSY);
    assert(!memcmp(&st, &saved, sizeof(st)));
    remount_fingerprint(&b); bc_get_stats(&ah, &am);
    assert(!memcmp(&a, &b, sizeof(a)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && writes == format_write_count && flushes == flush_calls);
}
static void check_result(struct vnode *v) {
    assert(output.type == VFS_TYPE_FILE && output.mode == 0644 && output.size == 3 && output.nlink == 1);
    assert(output.inode == v->inode_id && output.atime == 111 && output.mtime == 222);
}
static void run_paused(struct vnode *v, int where, int fail, int pinned) {
    struct aurafs_snapshot pin = {0}; if (pinned) assert(aurafs_snapshot_create(&pin) == 0);
    bc_init(); root_sector = bm.tree_root_lba / 512;
    stating = v; watched = &output; seam = where; fail_io = fail;
    memset(&output, 0xa5, sizeof(output)); struct vfs_stat saved; memcpy(&saved, &output, sizeof(saved));
    armed = 1; paused = go = 0;
    pthread_t t; assert(!pthread_create(&t, NULL, stat_thread, NULL));
    pthread_mutex_lock(&lock); struct timespec deadline;
    assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&cond, &lock, &deadline));
    pthread_mutex_unlock(&lock);
    assert(aurafs_open_admission.state == AURAFS_ADMISSION_WRITER && !v->vfs_refs);
    if (where == 2) check_result(v); else assert(!memcmp(&output, &saved, sizeof(output)));
    remount_must_be_busy(0); remount_must_be_busy(-1); busy_stat(v);
    struct remount_fingerprint a, b; remount_fingerprint(&a);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int writes = format_write_count, flushes = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    struct aurafs_snapshot alias = pin, candidate, original = pin, untouched;
    memset(&candidate, 0x5a, sizeof(candidate)); untouched = candidate;
    char bytes[4] = {1, 2, 3, 4};
    struct aurafs_reachability report, old_report; memset(&report, 0xa5, sizeof(report)); memcpy(&old_report, &report, sizeof(report));
    assert(btrfs_ops.open_enter(NULL) == -EBUSY && btrfs_sync(NULL) == -EBUSY);
    assert(btrfs_read(v, 0, bytes, sizeof(bytes)) == -EBUSY && btrfs_write(v, 0, bytes, sizeof(bytes)) == -EBUSY && btrfs_truncate(v, 0) == -EBUSY);
    assert(aurafs_snapshot_create(&candidate) == -EBUSY && aurafs_snapshot_roots(&candidate, 1) == -EBUSY);
    assert(aurafs_snapshot_read(&pin, "stat-live", 0, bytes, sizeof(bytes)) == -EBUSY);
    assert(aurafs_snapshot_release(&pin) == -EBUSY && aurafs_snapshot_release(&alias) == -EBUSY);
    assert(!memcmp(&pin, &original, sizeof(pin)) && !memcmp(&alias, &original, sizeof(alias)) && !memcmp(&candidate, &untouched, sizeof(candidate)));
    assert(aurafs_reachability_audit(&report) == -EBUSY && !memcmp(&report, &old_report, sizeof(report)) && bytes[0] == 1 && bytes[3] == 4);
    remount_fingerprint(&b); bc_get_stats(&ah, &am);
    assert(!memcmp(&a, &b, sizeof(a)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && writes == format_write_count && flushes == flush_calls);
    pthread_mutex_lock(&lock); go = 1; pthread_cond_broadcast(&cond); pthread_mutex_unlock(&lock);
    assert(!pthread_join(t, NULL) && !aurafs_open_admission.state); watched = NULL;
    if (fail) assert(stat_rc < 0 && !memcmp(&output, &saved, sizeof(output)));
    else { assert(stat_rc == 0); check_result(v); }
    assert(btrfs_ops.stat(v, &output) == 0); check_result(v);
    assert(aurafs_snapshot_release(&pin) == 0 && btrfs_sync(NULL) == 0);
}
static void test_api(int dual) {
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
    struct vnode *v = btrfs_create(NULL, "stat-live"); assert(v);
    assert(btrfs_write(v, 0, "ABC", 3) == 3 && btrfs_settimes(v, 111, 222) == 0 && btrfs_sync(NULL) == 0);
    assert(btrfs_ops.open_enter(NULL) == 0); busy_stat(v); btrfs_ops.open_leave(NULL);
    for (int pinned = 0; pinned < 2; pinned++) {
        run_paused(v, 0, 0, pinned); run_paused(v, 0, 1, pinned);
        run_paused(v, 1, 0, pinned); run_paused(v, 2, 0, pinned);
    }
    struct vfs_stat st, saved; memset(&st, 0x6c, sizeof(st)); memcpy(&saved, &st, sizeof(st));
    struct vnode invalid = {0};
    assert(btrfs_ops.stat(NULL, &st) < 0 && btrfs_ops.stat(v, NULL) < 0 && btrfs_ops.stat(&invalid, &st) < 0);
    assert(!memcmp(&st, &saved, sizeof(st)) && !aurafs_open_admission.state);
    struct btrfs_vinfo absent = {0}; absent.objectid = UINT64_MAX; invalid.fs_data = &absent;
    assert(btrfs_ops.stat(&invalid, &st) < 0 && !memcmp(&st, &saved, sizeof(st)) && !aurafs_open_admission.state);
    uint64_t valid_root = bm.tree_root_lba;
    uint8_t inode[INODE_REC_SIZE + 1] = {0};
    for (int oversized = 0; oversized < 2; oversized++) {
        uint64_t bad_root;
        assert(tree_insert(valid_root, v->inode_id, BTRFS_ITYPE_INODE, 0,
                           inode, oversized ? sizeof(inode) : 8, &bad_root) == 0);
        bm.tree_root_lba = bad_root; /* Explicit malformed fixture only. */
        assert(btrfs_ops.stat(v, &st) < 0 && !memcmp(&st, &saved, sizeof(st)) && !aurafs_open_admission.state);
        bm.tree_root_lba = valid_root;
        assert(btrfs_ops.stat(v, &output) == 0); check_result(v);
    }
    assert(btrfs_mkdir(NULL, "stat-dir") == 0);
    struct vnode *d = btrfs_lookup(NULL, "stat-dir"); assert(d && btrfs_ops.stat(d, &st) == 0 && st.type == VFS_TYPE_DIR);
    assert(btrfs_sync(NULL) == 0 && btrfs_init(0) == 0);
    v = btrfs_lookup(NULL, "stat-live"); assert(v && btrfs_ops.stat(v, &output) == 0); check_result(v);
}
#ifndef AURAFS_STAT_FIXTURE_ONLY
int main(void) {
    const struct blkdev_ops ops = { .read = pausing_rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-stat-gate", &ops, NULL, 512) == 0);
    test_api(0); test_api(1);
    puts("AuraFS M6ah: PASS (legacy/v2 actual stat IO and pre/post output publication pauses, no-owner remount refusal, busy output/cache/IO preservation, error unwind, staged result, directory and quiet retry/remount)");
    return 0;
}

#endif
