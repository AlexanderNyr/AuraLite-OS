/* M6am: actual public .readdir, metadata backend and dir_emit copy.
 * Forwarding release seam pauses AFTER body but BEFORE real release.
 * No VFS resolver/permission/mount-dirent implementation or kernel-SMP proof. */
#include "kernel/fs/aurafs_admission.h"
static int enum_end(struct aurafs_admission *g);
#define aurafs_admission_end_exclusive enum_end
#define AURAFS_STAT_FIXTURE_ONLY
#include "test_aurafs_stat_gate.c"
#undef aurafs_admission_end_exclusive
static int watch_end, fail_root;
static int enum_end(struct aurafs_admission *g) {
    if (watch_end && seam == 3 && g == &aurafs_open_admission) pause_here();
    return aurafs_admission_end_exclusive(g);
}
static int enum_rd(void *ctx, uint64_t lba, uint32_t n, void *buf) {
    int rc = pausing_rd(ctx, lba, n, buf);
    return fail_root && lba == root_sector ? -EIO : rc;
}
static struct vfs_dirent entries[2];
static struct vnode *listing;
static int enum_rc;
static unsigned pauses;
static void *enum_thread(void *unused) { (void)unused; enum_rc = btrfs_ops.readdir(listing, entries, 2); return NULL; }
static void check_entry(const struct vfs_dirent *e, uint64_t ino) {
    assert(!strcmp(e->name, "entry") && e->type == VFS_TYPE_FILE && e->size == 3 && e->inode == ino);
}
static void busy_enum(struct vnode *dir) {
    struct vfs_dirent buf[2], saved[2]; memset(buf, 0xa5, sizeof(buf)); memcpy(saved, buf, sizeof(buf));
    assert(btrfs_ops.readdir(dir, buf, 2) == -EBUSY);
    assert(btrfs_ops.readdir(NULL, NULL, -1) == -EBUSY && btrfs_ops.readdir(dir, NULL, 0) == -EBUSY);
    assert(!memcmp(buf, saved, sizeof(buf)));
}
static void run_pause(struct vnode *dir, struct vnode *file, int where, int fail, int pinned) {
    struct aurafs_snapshot pin = {0}; if (pinned) assert(aurafs_snapshot_create(&pin) == 0);
    bc_init(); root_sector = bm.tree_root_lba / 512; seam = where; fail_io = where == 0 && fail; fail_root = where == 3 && fail;
    memset(entries, 0xa5, sizeof(entries)); struct vfs_dirent saved[2]; memcpy(saved, entries, sizeof(saved));
    listing = dir; watched = entries[0].name; armed = 1; paused = go = 0; watch_end = 1;
    pthread_t t; assert(!pthread_create(&t, NULL, enum_thread, NULL));
    pthread_mutex_lock(&lock); struct timespec deadline;
    assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&cond, &lock, &deadline));
    pthread_mutex_unlock(&lock);
    assert(aurafs_open_admission.state == AURAFS_ADMISSION_WRITER && !dir->vfs_refs && !file->vfs_refs);
    if (where == 0 || fail) assert(!memcmp(entries, saved, sizeof(entries)));
    else if (where == 1) { struct vfs_dirent zero = {0}; assert(!memcmp(&entries[0], &zero, sizeof(zero))); }
    else if (where == 2) assert(!strcmp(entries[0].name, "entry") && entries[0].type == 0 && entries[0].inode == 0 && entries[0].size == 0);
    else check_entry(&entries[0], file->inode_id);
    assert(!memcmp(&entries[1], &saved[1], sizeof(entries[1])));
    remount_must_be_busy(0); remount_must_be_busy(-1);
    struct remount_fingerprint a, b; remount_fingerprint(&a);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int writes = format_write_count, flushes = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    busy_enum(dir); busy_stat(file);
    assert(btrfs_ops.open_enter(NULL) == -EBUSY && btrfs_sync(NULL) == -EBUSY);
    char bytes[4] = {1,2,3,4};
    assert(btrfs_read(file, 0, bytes, 4) == -EBUSY && btrfs_write(file, 0, bytes, 4) == -EBUSY && btrfs_truncate(file, 0) == -EBUSY);
    struct aurafs_snapshot candidate, untouched, original = pin;
    memset(&candidate, 0x6c, sizeof(candidate)); untouched = candidate;
    assert(aurafs_snapshot_create(&candidate) == -EBUSY && aurafs_snapshot_read(&pin, "enumdir/entry", 0, bytes, 4) == -EBUSY && aurafs_snapshot_release(&pin) == -EBUSY);
    assert(!memcmp(&candidate, &untouched, sizeof(candidate)) && !memcmp(&pin, &original, sizeof(pin)) && bytes[0] == 1);
    struct aurafs_reachability report, saved_report; memset(&report, 0xa5, sizeof(report)); saved_report = report;
    assert(aurafs_reachability_audit(&report) == -EBUSY && !memcmp(&report, &saved_report, sizeof(report)));
    remount_fingerprint(&b); bc_get_stats(&ah, &am);
    assert(!memcmp(&a, &b, sizeof(a)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && writes == format_write_count && flushes == flush_calls);
    pthread_mutex_lock(&lock); go = 1; pthread_cond_broadcast(&cond); pthread_mutex_unlock(&lock);
    assert(!pthread_join(t, NULL) && !aurafs_open_admission.state); watch_end = 0; watched = NULL; seam = -1; fail_root = fail_io = 0;
    if (fail) {
        /* Current traversal swallows root read error: preserve and EXPOSE old
         * zero-count success; this admission milestone is NOT fail-closed IO. */
        assert(enum_rc == 0 && !memcmp(entries, saved, sizeof(entries)));
    } else { assert(enum_rc == 1); check_entry(&entries[0], file->inode_id); }
    assert(btrfs_ops.readdir(dir, entries, 2) == 1 && !aurafs_open_admission.state); check_entry(&entries[0], file->inode_id);
    assert(aurafs_snapshot_release(&pin) == 0 && btrfs_sync(NULL) == 0); pauses++;
}
#ifndef AURAFS_READDIR_FIXTURE_ONLY
int main(void) {
    const struct blkdev_ops ops = { .read = enum_rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-readdir-gate", &ops, NULL, 512) == 0);
    for (int dual = 0; dual < 2; dual++) {
        format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
        assert(btrfs_mkdir(NULL, "enumdir") == 0);
        struct vnode *file = btrfs_create(NULL, "enumdir/entry"); assert(file && btrfs_write(file, 0, "ABC", 3) == 3 && btrfs_sync(NULL) == 0);
        struct vnode *dir = btrfs_lookup(NULL, "enumdir"); assert(dir);
        for (int pinned = 0; pinned < 2; pinned++) {
            run_pause(dir, file, 0, 0, pinned); run_pause(dir, file, 0, 1, pinned);
            run_pause(dir, file, 1, 0, pinned); run_pause(dir, file, 2, 0, pinned);
            run_pause(dir, file, 3, 0, pinned); run_pause(dir, file, 3, 1, pinned);
        }
        assert(btrfs_ops.open_enter(NULL) == 0); busy_enum(dir); btrfs_ops.open_leave(NULL);
        struct vfs_dirent buf[2], saved[2]; memset(buf, 0xa5, sizeof(buf)); memcpy(saved, buf, sizeof(buf));
        assert(btrfs_ops.readdir(dir, NULL, 0) == 0 && btrfs_ops.readdir(dir, buf, -1) == 0 && !memcmp(buf, saved, sizeof(buf)));
        assert(btrfs_ops.readdir(dir, NULL, 1) < 0 && btrfs_ops.readdir(NULL, buf, 2) < 0 && btrfs_ops.readdir(file, buf, 2) < 0);
        struct vnode no_data = {0}; assert(btrfs_ops.readdir(&no_data, buf, 2) < 0 && !aurafs_open_admission.state);
        assert(btrfs_ops.readdir(dir, buf, 1) == 1 && !memcmp(&buf[1], &saved[1], sizeof(buf[1]))); check_entry(&buf[0], file->inode_id);
        assert(btrfs_mkdir(NULL, "empty") == 0); struct vnode *empty = btrfs_lookup(NULL, "empty"); assert(empty);
        memset(buf, 0xa5, sizeof(buf)); assert(btrfs_ops.readdir(empty, buf, 2) == 0 && !memcmp(buf, saved, sizeof(buf)) && !aurafs_open_admission.state);
        assert(btrfs_sync(NULL) == 0 && btrfs_init(0) == 0); dir = btrfs_lookup(NULL, "enumdir"); file = btrfs_lookup(NULL, "enumdir/entry");
        assert(dir && file && btrfs_ops.readdir(dir, buf, 2) == 1); check_entry(&buf[0], file->inode_id);
    }
    printf("AuraFS M6am: PASS (%u real readdir pauses; legacy/v2 metadata success-error, partial name publication/final release, no-owner remount refusal, busy preservation, legacy swallowed-IO convention and retry)\n", pauses);
    return 0;
}

#endif
