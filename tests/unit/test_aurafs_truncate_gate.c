/* M6ac: real truncate through public and exact guarded-open dispatch.
 * Interpose cache-queue seam for a late pause, not fake storage semantics. */
#define fs_write_block observed_fs_write_block
#define main aurafs_historical_main
#include "test_aurafs_m6.c"
#undef main
#undef fs_write_block
#include "kernel/fs/vfs_open_guard.h"
#include <pthread.h>
#include <time.h>
int fs_write_block(int, uint64_t, uint32_t, const void *);
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int armed, paused, go, late, fail_read, queues, via_open, competitors;
static uint64_t root_lba;
static void pause_here(void) {
    pthread_mutex_lock(&lock);
    if (armed) {
        armed = 0; paused = 1; pthread_cond_broadcast(&cond);
        while (!go) pthread_cond_wait(&cond, &lock);
    }
    pthread_mutex_unlock(&lock);
}
int observed_fs_write_block(int dev, uint64_t lba, uint32_t n, const void *buf) {
    int rc = fs_write_block(dev, lba, n, buf);
    if (armed && late) {
        queues++;
        /* M6ae stages edits privately. Pause at a real late queued edit,
         * no longer wait for a forbidden intermediate live-root change. */
        if (queues == 2) pause_here();
    }
    return rc;
}
static int pausing_rd(void *ctx, uint64_t lba, uint32_t n, void *buf) {
    int rc = rd(ctx, lba, n, buf);
    if (armed && !late && lba == root_lba / 512) {
        pause_here(); if (fail_read) rc = -EIO;
    }
    return rc;
}
static struct vfs_mount table[VFS_MAX_MOUNTS];
int vfsm_slots(void) { return VFS_MAX_MOUNTS; }
const struct vfs_mount *vfsm_get(int i) { return i >= 0 && i < VFS_MAX_MOUNTS && table[i].in_use ? &table[i] : NULL; }
static void mounts(const struct vfs_ops *ops) {
    memset(table, 0, sizeof(table)); table[0].in_use = 1; table[0].ops = ops; table[1] = table[0];
}
static int public_called, held_called, fake_leases;
static int fake_enter(void *p) { (void)p; fake_leases++; return 0; }
static void fake_leave(void *p) { (void)p; fake_leases--; }
static int fake_public(struct vnode *v, uint64_t size) { (void)v; (void)size; public_called++; return 17; }
static int fake_held(struct vnode *v, uint64_t size) { (void)v; (void)size; held_called++; return -EIO; }
static const struct vfs_ops fake_ops = { .truncate = fake_public, .truncate_open = fake_held, .open_enter = fake_enter, .open_leave = fake_leave };
static int probe_body(const char *p, int f, int m, const struct vfs_open_guard *g) {
    (void)p; (void)f; (void)m; struct vnode v = {0}; v.ops = &fake_ops;
    int rc = vfs_open_truncate_admitted(g, &v, 0);
    assert(rc == -EIO && held_called == 1 && public_called == 0 && fake_leases == 1);
    return rc;
}
static void test_dispatch(void) {
    mounts(&fake_ops);
    assert(vfs_open_with_guard_context("probe", 0, 0, probe_body) == -EIO && !fake_leases);
    struct vfs_ops broken = { .truncate_open = fake_held };
    mounts(&broken); struct vfs_open_guard g;
    assert(vfs_open_guard_begin(&g) == -EINVAL && !g.count);
    mounts(&fake_ops); table[2].in_use = 1; table[2].ops = &broken;
    assert(vfs_open_guard_begin(&g) == -EINVAL && !g.count && !fake_leases);
    mounts(&fake_ops); assert(vfs_open_guard_begin(&g) == 0);
    vfs_open_guard_end(&g);
    struct vnode ended = {0}; ended.ops = &fake_ops;
    assert(vfs_open_truncate_admitted(&g, &ended, 0) == -EINVAL && !fake_leases);
    struct vnode v = {0}; v.ops = &btrfs_ops; memset(&g, 0, sizeof(g));
    assert(vfs_open_truncate_admitted(NULL, &v, 0) == -EINVAL);
    assert(vfs_open_truncate_admitted(&g, &v, 0) == -EINVAL);
    g.count = 1; g.ops[0] = &fake_ops;
    assert(vfs_open_truncate_admitted(&g, &v, 0) == -EINVAL);
    struct vfs_ops legacy = { .truncate = fake_public }; v.ops = &legacy;
    assert(vfs_open_truncate_admitted(NULL, &v, 0) == 17 && public_called == 1);
    struct vfs_ops no_hook = {0}; v.ops = &no_hook;
    assert(vfs_open_truncate_admitted(NULL, &v, 0) == 0);
}
#define LENGTH (DATA_PAYLOAD + 31)
static uint8_t old_bytes[LENGTH], out[LENGTH];
static struct vnode *truncating;
static int truncate_rc;
static int competitor(const char *p, int f, int m) { (void)p; (void)f; (void)m; competitors++; return 123; }
static int open_body(const char *p, int f, int m, const struct vfs_open_guard *g) {
    (void)p; (void)f; (void)m;
    int rc = vfs_open_truncate_admitted(g, truncating, 0);
    if (rc) return rc;
    __atomic_add_fetch(&truncating->vfs_refs, 1, __ATOMIC_SEQ_CST); return 7;
}
static void *truncate_thread(void *unused) {
    (void)unused; truncate_rc = via_open ? vfs_open_with_guard_context("truncate-live", O_TRUNC, 0, open_body) : btrfs_ops.truncate(truncating, 0);
    return NULL;
}
static void busy_truncate(struct vnode *v) {
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes; int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    assert(btrfs_ops.truncate(v, 0) == -EBUSY && btrfs_ops.truncate(NULL, 0) == -EBUSY);
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && attempts == format_write_count && barriers == flush_calls);
}
static void run_paused(struct vnode *v, int at_queue, int fail, int pinned) {
    assert(btrfs_write(v, 0, old_bytes, sizeof(old_bytes)) == LENGTH && btrfs_sync(NULL) == 0);
    struct aurafs_snapshot pin = {0}; if (pinned) assert(aurafs_snapshot_create(&pin) == 0);
    root_lba = bm.tree_root_lba; uint64_t cursor = bm.next_free_block; bc_init();
    armed = 1; paused = go = queues = competitors = 0; late = at_queue; fail_read = fail; truncating = v;
    pthread_t thread; assert(!pthread_create(&thread, NULL, truncate_thread, NULL));
    pthread_mutex_lock(&lock);
    struct timespec deadline; assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&cond, &lock, &deadline));
    pthread_mutex_unlock(&lock);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED) == AURAFS_ADMISSION_WRITER && !v->vfs_refs);
    assert(v->size == LENGTH);
    if (late) assert(bm.tree_root_lba == root_lba && bm.next_free_block > cursor);
    else assert(bm.tree_root_lba == root_lba && bm.next_free_block == cursor);
    busy_truncate(v); remount_must_be_busy(0); remount_must_be_busy(-1);
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes; int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    assert(vfs_open_with_guard("other", 0, 0, competitor) == -EBUSY && competitors == 0);
    char bytes[4] = {1, 2, 3, 4};
    assert(btrfs_ops.read(v, 0, bytes, 4) == -EBUSY && btrfs_ops.write(v, 0, bytes, 4) == -EBUSY && btrfs_sync(NULL) == -EBUSY);
    const struct aurafs_snapshot original = pin; struct aurafs_snapshot alias = pin, candidate, saved;
    memset(&candidate, 0x5a, sizeof(candidate)); saved = candidate;
    assert(aurafs_snapshot_create(&candidate) == -EBUSY && aurafs_snapshot_roots(&candidate, 1) == -EBUSY);
    assert(aurafs_snapshot_read(&pin, "truncate-live", 0, bytes, 4) == -EBUSY);
    assert(aurafs_snapshot_release(&pin) == -EBUSY && aurafs_snapshot_release(&alias) == -EBUSY);
    assert(!memcmp(&pin, &original, sizeof(pin)) && !memcmp(&alias, &original, sizeof(alias)) && !memcmp(&candidate, &saved, sizeof(saved)));
    struct aurafs_reachability report, saved_report; memset(&report, 0xa5, sizeof(report)); memcpy(&saved_report, &report, sizeof(report));
    assert(aurafs_reachability_audit(&report) == -EBUSY && !memcmp(&report, &saved_report, sizeof(report)) && bytes[0] == 1 && bytes[3] == 4);
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && attempts == format_write_count && barriers == flush_calls);
    pthread_mutex_lock(&lock); go = 1; pthread_cond_broadcast(&cond); pthread_mutex_unlock(&lock);
    assert(!pthread_join(thread, NULL) && !aurafs_open_admission.state);
    if (fail) assert(truncate_rc < 0 && v->size == LENGTH && bm.tree_root_lba == root_lba);
    else {
        assert(truncate_rc == (via_open ? 7 : 0) && v->size == 0);
        if (via_open) { assert(v->vfs_refs == 1); remount_must_be_busy(0); __atomic_sub_fetch(&v->vfs_refs, 1, __ATOMIC_SEQ_CST); }
    }
    assert(btrfs_truncate(v, 0) == 0 && btrfs_read(v, 0, out, sizeof(out)) == 0);
    if (pinned) assert(aurafs_snapshot_read(&pin, "truncate-live", 0, out, sizeof(out)) == LENGTH && !memcmp(out, old_bytes, LENGTH));
    assert(aurafs_snapshot_release(&pin) == 0 && btrfs_sync(NULL) == 0);
}
static void test_api(int dual, int open_path) {
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0); mounts(&btrfs_ops); via_open = open_path;
    struct vnode *v = btrfs_create(NULL, "truncate-live"); assert(v);
    assert(btrfs_ops.open_enter(NULL) == 0); busy_truncate(v); btrfs_ops.open_leave(NULL);
    run_paused(v, 0, 0, 1); run_paused(v, 0, 1, 1); run_paused(v, 1, 0, 1); run_paused(v, 1, 0, 0);
    assert(btrfs_truncate(NULL, 0) < 0 && !aurafs_open_admission.state);
    struct btrfs_vinfo dir = {0}; dir.is_dir = 1; struct vnode directory = {0}; directory.fs_data = &dir;
    assert(btrfs_truncate(&directory, 0) < 0 && !aurafs_open_admission.state);
    uint64_t epoch = aurafs_mount_epoch; assert(btrfs_init(0) == 0 && aurafs_mount_epoch == epoch + 1);
    v = btrfs_lookup(NULL, "truncate-live"); assert(v && btrfs_read(v, 0, out, sizeof(out)) == 0);
}
#ifndef AURAFS_TRUNCATE_FIXTURE_ONLY
int main(void) {
    test_dispatch(); for (size_t i = 0; i < LENGTH; i++) old_bytes[i] = (uint8_t)(i * 29 + 7);
    const struct blkdev_ops ops = { .read = pausing_rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-truncate-gate", &ops, NULL, 512) == 0);
    for (int dual = 0; dual < 2; dual++) for (int open_path = 0; open_path < 2; open_path++) test_api(dual, open_path);
    puts("AuraFS M6ac: PASS (legacy/v2 public and exact guarded-open truncate, early IO/late cache-queue pauses, no-owner remount refusal, matched-guard dispatch/fallback/error unwind, old snapshot, quiet remount)");
    return 0;
}

#endif
