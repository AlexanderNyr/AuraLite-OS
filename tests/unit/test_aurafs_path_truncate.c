/* Execute the EXACT production path-truncate function. Resolution/time/error
 * seams are modeled; driver, admission, cache and block IO are real host code. */
#define AURAFS_TRUNCATE_FIXTURE_ONLY
#include "test_aurafs_truncate_gate.c"
static int lookups, stamps, seam, path_rc;
static struct vnode *resolved;
static struct vnode *resolve_path(const char *path) {
    assert(path); lookups++;
    if (seam == 1) pause_here(); /* Inside lookup before returning borrowed vn. */
    return resolved;
}
static int64_t vfs_wrap_err(int64_t ret, int fallback) {
    if (ret >= 0) return ret;
    if (ret == -1) return -fallback;
    if (errno_is_err((long)ret)) return ret;
    return -fallback;
}
void vfs_stamp_modified(struct vnode *v) {
    stamps++; v->mtime = v->ctime = 123456;
    if (seam == 2) { armed = 1; pause_here(); } /* Driver returned; no OFD/pin owner needed. */
}
#include "kernel/fs/vfs_truncate_path.h"
static void *path_thread(void *p) { (void)p; path_rc = vfs_truncate("/data/truncate-live", 0); return NULL; }
static void wait_pause(void) {
    pthread_mutex_lock(&lock);
    struct timespec deadline; assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&cond, &lock, &deadline));
    pthread_mutex_unlock(&lock);
}
static void release_pause(pthread_t t) {
    pthread_mutex_lock(&lock); go = 1; pthread_cond_broadcast(&cond); pthread_mutex_unlock(&lock);
    assert(!pthread_join(t, NULL)); assert(!aurafs_open_admission.state);
}
static void path_pause(struct vnode *v, int where, int fail) {
    assert(btrfs_write(v, 0, old_bytes, LENGTH) == LENGTH && btrfs_sync(NULL) == 0);
    bc_init(); root_lba = bm.tree_root_lba;
    resolved = v; seam = where; armed = where == 2 ? 0 : 1; paused = go = queues = 0;
    late = where ? 0 : 1; fail_read = fail; if (fail) late = 0;
    int before_stamps = stamps, before_lookups = lookups;
    pthread_t t; assert(!pthread_create(&t, NULL, path_thread, NULL)); wait_pause();
    assert(aurafs_open_admission.state == AURAFS_ADMISSION_WRITER && !v->vfs_refs);
    assert(lookups == before_lookups + 1);
    if (where == 2) assert(v->size == 0 && stamps == before_stamps + 1);
    else assert(v->size == LENGTH && stamps == before_stamps);
    /* No snapshot or OFD owners: only operation admission excludes remount. */
    remount_must_be_busy(0); remount_must_be_busy(-1); busy_truncate(v);
    struct remount_fingerprint a, b; remount_fingerprint(&a);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int writes = format_write_count, flushes = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    assert(vfs_truncate("/data/other", 0) == -EBUSY && lookups == before_lookups + 1);
    assert(vfs_open_with_guard("other", 0, 0, competitor) == -EBUSY);
    char out_byte = 7;
    assert(btrfs_read(v, 0, &out_byte, 1) == -EBUSY && out_byte == 7);
    assert(btrfs_write(v, 0, &out_byte, 1) == -EBUSY && btrfs_sync(NULL) == -EBUSY);
    remount_fingerprint(&b); bc_get_stats(&ah, &am);
    assert(!memcmp(&a, &b, sizeof(a)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && writes == format_write_count && flushes == flush_calls);
    release_pause(t); seam = 0;
    if (fail) assert(path_rc < 0 && stamps == before_stamps);
    else assert(path_rc == 0 && stamps == before_stamps + 1 && v->size == 0);
    assert(vfs_truncate("/data/truncate-live", 0) == 0 && !aurafs_open_admission.state);
    assert(btrfs_read(v, 0, out, LENGTH) == 0 && btrfs_sync(NULL) == 0);
}
static int generic_rc;
static int generic_truncate(struct vnode *v, uint64_t size) { (void)v; assert(size == 41); return generic_rc; }
static void errors_and_fallback(void) {
    struct vfs_ops legacy = { .truncate = generic_truncate }, empty = {0};
    struct vnode v = {0}; v.ops = &legacy; mounts(&legacy); resolved = &v;
    int before = stamps;
    generic_rc = -1; assert(vfs_truncate("legacy", 41) == -EIO && stamps == before);
    generic_rc = -ENOSPC; assert(vfs_truncate("legacy", 41) == -ENOSPC && stamps == before);
    generic_rc = 0; assert(vfs_truncate("legacy", 41) == 0 && stamps == before + 1);
    generic_rc = 9; assert(vfs_truncate("legacy", 41) == 9 && stamps == before + 1);
    resolved = NULL; assert(vfs_truncate("missing", 41) == -ENOENT);
    resolved = &v; v.ops = &empty; assert(vfs_truncate("no-hook", 41) == -EINVAL);
    v.ops = NULL; assert(vfs_truncate("null-ops", 41) == -EINVAL);
    mounts(&fake_ops); v.ops = &fake_ops; held_called = public_called = 0;
    assert(vfs_truncate("held", 41) == -EIO && held_called == 1 && !public_called && !fake_leases);
    struct vfs_ops broken = { .truncate_open = fake_held };
    table[2].in_use = 1; table[2].ops = &broken;
    before = lookups; assert(vfs_truncate("bad-pair", 41) == -EINVAL && lookups == before && !fake_leases);
}
int main(void) {
    for (size_t i = 0; i < LENGTH; i++) old_bytes[i] = (uint8_t)(i * 29 + 7);
    const struct blkdev_ops ops = { .read = pausing_rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-path-truncate", &ops, NULL, 512) == 0);
    for (int dual = 0; dual < 2; dual++) {
        format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0); mounts(&btrfs_ops);
        struct vnode *v = btrfs_create(NULL, "truncate-live"); assert(v);
        path_pause(v, 1, 0); path_pause(v, 0, 0); path_pause(v, 0, 1); path_pause(v, 2, 0);
        resolved = NULL; int before = stamps;
        assert(vfs_truncate("missing", 0) == -ENOENT && stamps == before && !aurafs_open_admission.state);
        assert(btrfs_init(0) == 0); v = btrfs_lookup(NULL, "truncate-live");
        assert(v && btrfs_read(v, 0, out, LENGTH) == 0);
    }
    errors_and_fallback();
    puts("AuraFS M6ad: PASS (exact path truncate; legacy/v2 lookup, late edit, early error and post-driver stamp pauses; no-owner remount refusal, busy zero lookup/IO, unwind/fallback and quiet remount)");
    return 0;
}
