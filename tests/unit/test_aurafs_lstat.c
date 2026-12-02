/* M6ak executes EXACT production VFS lstat function. Registry/resolver/error/mount
 * table seams modeled; AuraFS/stat/cache/backend and output copy are real. */
#define AURAFS_STAT_FIXTURE_ONLY
#include "test_aurafs_stat_gate.c"
#include "kernel/fs/vfs_open_guard.h"
static struct vfs_mount table[VFS_MAX_MOUNTS];
int vfsm_slots(void) { return VFS_MAX_MOUNTS; }
const struct vfs_mount *vfsm_get(int i) { return i >= 0 && i < VFS_MAX_MOUNTS && table[i].in_use ? &table[i] : NULL; }
static void mounts(const struct vfs_ops *ops) {
    memset(table, 0, sizeof(table)); table[0].in_use = 1; table[0].ops = ops;
    table[1] = table[0]; /* exact alias pair must deduplicate */
}
static unsigned lookups;
static struct vnode *resolved, *registry_link;
static unsigned resolver_calls;
struct vnode *vfs_symlink_vnode(const char *path) {
    assert(path); lookups++;
    if (seam == 4) pause_here();
    return registry_link;
}
static struct vnode *resolve_path(const char *path) {
    assert(path); resolver_calls++;
    if (seam == 3) pause_here();
    return resolved;
}
static int64_t vfs_wrap_err(int64_t ret, int fallback) {
    if (ret >= 0) return ret;
    if (ret == -1) return -fallback;
    if (errno_is_err((long)ret)) return ret;
    return -fallback;
}
#define memcpy stat_observed_memcpy
#include "kernel/fs/vfs_stat_path.h"
#include "kernel/fs/vfs_lstat_guard.h"
#undef memcpy
static void *path_stat(void *unused) { (void)unused; stat_rc = vfs_lstat("/data/stat-live", &output); return NULL; }
static void wait_pause(void) {
    pthread_mutex_lock(&lock); struct timespec deadline;
    assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&cond, &lock, &deadline));
    pthread_mutex_unlock(&lock);
}
static void finish(pthread_t t) {
    pthread_mutex_lock(&lock); go = 1; pthread_cond_broadcast(&cond); pthread_mutex_unlock(&lock);
    assert(!pthread_join(t, NULL) && !aurafs_open_admission.state); watched = NULL;
}
static unsigned pauses;
static void path_pause(struct vnode *v, int where, int fail, int pinned, int fallback) {
    struct aurafs_snapshot pin = {0}; if (pinned) assert(aurafs_snapshot_create(&pin) == 0);
    bc_init(); root_sector = bm.tree_root_lba / 512; seam = where; fail_io = fail;
    resolved = v; watched = &output; memset(&output, 0xa5, sizeof(output));
    struct vfs_stat saved; memcpy(&saved, &output, sizeof(saved));
    unsigned before = lookups; armed = 1; paused = go = 0;
    pthread_t t; assert(!pthread_create(&t, NULL, path_stat, NULL)); wait_pause();
    assert(aurafs_open_admission.state == AURAFS_ADMISSION_WRITER && !v->vfs_refs && lookups == before + 1);
    if (where != 2) assert(!memcmp(&output, &saved, sizeof(output)));
    else if (!fallback) check_result(v);
    else assert(output.size == 27 && output.mode == (v->mode ? v->mode : 0644) && output.inode == 91);
    remount_must_be_busy(0); remount_must_be_busy(-1); busy_stat(v);
    struct remount_fingerprint a, b; remount_fingerprint(&a);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int writes = format_write_count, flushes = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    struct vfs_stat st, old; memset(&st, 0x6c, sizeof(st)); memcpy(&old, &st, sizeof(st));
    assert(vfs_lstat("/other", &st) == -EBUSY && lookups == before + 1 && !memcmp(&st, &old, sizeof(st)));
    assert(vfs_lstat("/other", NULL) == -EFAULT && lookups == before + 1);
    assert(btrfs_ops.open_enter(NULL) == -EBUSY && btrfs_sync(NULL) == -EBUSY);
    char bytes[4] = {1,2,3,4};
    assert(btrfs_read(v, 0, bytes, 4) == -EBUSY && btrfs_write(v, 0, bytes, 4) == -EBUSY && btrfs_truncate(v, 0) == -EBUSY);
    struct aurafs_snapshot candidate, untouched, original = pin;
    memset(&candidate, 0x5a, sizeof(candidate)); untouched = candidate;
    assert(aurafs_snapshot_create(&candidate) == -EBUSY && aurafs_snapshot_read(&pin, "stat-live", 0, bytes, 4) == -EBUSY && aurafs_snapshot_release(&pin) == -EBUSY);
    assert(!memcmp(&candidate, &untouched, sizeof(candidate)) && !memcmp(&pin, &original, sizeof(pin)) && bytes[0] == 1);
    remount_fingerprint(&b); bc_get_stats(&ah, &am);
    assert(!memcmp(&a, &b, sizeof(a)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && writes == format_write_count && flushes == flush_calls);
    finish(t); seam = -1;
    if (fail) assert(stat_rc < 0 && !memcmp(&output, &saved, sizeof(output)));
    else {
        assert(stat_rc == 0);
        if (!fallback) check_result(v); else assert(output.size == 27 && output.inode == 91 && output.nlink == 1);
    }
    assert(vfs_lstat("/data/stat-live", &output) == 0 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_release(&pin) == 0 && btrfs_sync(NULL) == 0); pauses++;
}
static int leases, enters, public_calls, held_calls, public_rc;
static int enter(void *p) { (void)p; leases++; enters++; return 0; }
static void leave(void *p) { (void)p; leases--; }
static int legacy_stat(struct vnode *v, struct vfs_stat *out) { (void)v; (void)out; public_calls++; return public_rc; }
static int held_stat(struct vnode *v, struct vfs_stat *out) { (void)v; (void)out; assert(leases == 1); held_calls++; return -ENOSPC; }
static const struct vfs_ops fake = { .open_enter=enter, .open_leave=leave, .stat=legacy_stat, .stat_held=held_stat };
static void dispatch_errors(void) {
    seam = -1; struct vnode v = {0}; v.ops = &fake; resolved = &v; mounts(&fake);
    struct vfs_stat st, old; memset(&st, 0xa5, sizeof(st)); memcpy(&old, &st, sizeof(st));
    assert(vfs_lstat("held", &st) == -ENOSPC && held_calls == 1 && !public_calls && enters == 1 && !leases);
    assert(!memcmp(&st, &old, sizeof(st)));
    struct vfs_open_guard g = {0};
    assert(vfs_stat_admitted(NULL, &v, &st) == -EINVAL && vfs_stat_admitted(&g, &v, &st) == -EINVAL);
    struct vfs_ops foreign = {0}; g.count = 1; g.ops[0] = &foreign;
    assert(vfs_stat_admitted(&g, &v, &st) == -EINVAL && held_calls == 1);
    assert(vfs_open_guard_begin(&g) == 0); vfs_open_guard_end(&g);
    assert(vfs_stat_admitted(&g, &v, &st) == -EINVAL && !leases);
    struct vfs_ops malformed = { .stat_held=held_stat };
    mounts(&fake); table[2].in_use = 1; table[2].ops = &malformed;
    unsigned before = lookups;
    assert(vfs_lstat("bad", &st) == -EINVAL && lookups == before && !leases);
    assert(vfs_lstat("bad", NULL) == -EFAULT && lookups == before);
    mounts(&malformed); assert(vfs_lstat("bad", &st) == -EINVAL && lookups == before);
    struct vfs_ops legacy = { .stat=legacy_stat }; mounts(&legacy); v.ops = &legacy;
    public_rc = -1; assert(vfs_lstat("legacy", &st) == -EIO);
    public_rc = 17; assert(vfs_lstat("legacy", &st) == 17);
    public_rc = 0; assert(vfs_lstat("legacy", &st) == 0);
    resolved = NULL; assert(vfs_lstat("missing", &st) == -ENOENT);
    resolved = &v; v.ops = NULL; assert(vfs_lstat("null-ops", &st) == -EINVAL);
    assert(!memcmp(&st, &old, sizeof(st)));
    struct vfs_ops defaults = {0}; v.ops = &defaults; v.type = VFS_TYPE_DIR;
    v.uid = 12; v.gid = 34; v.size = 56; v.inode_id = 78;
    v.atime = 91; v.mtime = 92; v.ctime = 93;
    assert(vfs_lstat("default-dir", &st) == 0 && st.mode == 0755 && st.type == VFS_TYPE_DIR);
    assert(st.uid == 12 && st.gid == 34 && st.size == 56 && st.inode == 78 && st.nlink == 1 && st.blocks == 0);
    assert(st.atime == 91 && st.mtime == 92 && st.ctime == 93);
    v.mode = 0700; assert(vfs_lstat("explicit-mode", &st) == 0 && st.mode == 0700);
    assert(vfs_stat_admitted(NULL, &v, &st) == -EINVAL);
    assert(vfs_stat_admitted(NULL, NULL, &st) == -EINVAL);
}
int main(void) {
    const struct blkdev_ops ops = { .read=pausing_rd, .write=wr, .sector_count=capacity, .flush=device_flush };
    assert(blkdev_register("aurafs-lstat", &ops, NULL, 512) == 0);
    for (int dual = 0; dual < 2; dual++) {
        format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0); mounts(&btrfs_ops);
        struct vnode *v = btrfs_create(NULL, "stat-live"); assert(v);
        assert(btrfs_write(v, 0, "ABC", 3) == 3 && btrfs_settimes(v, 111, 222) == 0 && btrfs_sync(NULL) == 0);
        for (int pinned = 0; pinned < 2; pinned++) {
            path_pause(v, 4, 0, pinned, 0); path_pause(v, 3, 0, pinned, 0); path_pause(v, 0, 0, pinned, 0); path_pause(v, 0, 1, pinned, 0);
            path_pause(v, 1, 0, pinned, 0); path_pause(v, 2, 0, pinned, 0);
        }
        struct vfs_ops default_ops = {0}; struct vnode fallback = {0};
        fallback.ops = &default_ops; fallback.type = VFS_TYPE_FILE; fallback.size = 27; fallback.inode_id = 91;
        table[2].in_use = 1; table[2].ops = &default_ops;
        /* Default target is unhooked; AuraFS mount lease still conservatively
         * spans this unrelated path and its output copy. */
        path_pause(&fallback, 1, 0, 0, 1); path_pause(&fallback, 2, 0, 0, 1);
        fallback.type = VFS_TYPE_SYMLINK; fallback.mode = 0777;
        registry_link = &fallback;
        for (int where = 1; where <= 4; where++) {
            if (where == 3) continue;
            unsigned calls = resolver_calls;
            path_pause(&fallback, where, 0, 0, 1);
            assert(resolver_calls == calls); /* Do not follow registered link. */
        }
        registry_link = NULL;
        resolved = NULL; struct vfs_stat st;
        assert(vfs_lstat("missing", &st) == -ENOENT && !aurafs_open_admission.state);
        assert(btrfs_init(0) == 0); resolved = btrfs_lookup(NULL, "stat-live"); assert(resolved);
        assert(vfs_lstat("fresh", &output) == 0); check_result(resolved);
    }
    dispatch_errors();
    /* Registered-link callback convention is distinct from path fallback. */
    struct vnode link = {0}; link.ops = &fake; registry_link = &link; mounts(&fake);
    struct vfs_stat st;
    unsigned calls = resolver_calls;
    assert(vfs_lstat("held-link", &st) == -EIO && !leases);
    struct vfs_ops legacy = { .stat = legacy_stat }; link.ops = &legacy; mounts(&legacy);
    public_rc = -ENOSPC; assert(vfs_lstat("legacy-link", &st) == -EIO);
    public_rc = 17; assert(vfs_lstat("legacy-link", &st) == 0);
    link.ops = NULL; link.type = VFS_TYPE_SYMLINK; link.mode = 0777; link.size = 9;
    assert(vfs_lstat("null-ops-link", &st) == 0 && st.mode == 0777 && st.size == 9 && st.type == VFS_TYPE_SYMLINK);
    assert(resolver_calls == calls);
    registry_link = NULL;
    calls = resolver_calls;
    assert(vfs_stat_in_guard("no-guard", &st, NULL) == -EINVAL && resolver_calls == calls);
    assert(vfs_stat_in_guard("null-out", NULL, NULL) == -EFAULT && resolver_calls == calls);
    printf("AuraFS M6ak: PASS (%u exact lstat pauses; legacy/v2 prelookup/IO/pre-post output, no-owner remount exclusion, matched held route, guard/error unwind and default/legacy fallback)\n", pauses);
    return 0;
}
