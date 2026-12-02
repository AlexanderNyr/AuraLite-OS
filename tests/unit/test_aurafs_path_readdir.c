/* M6an exact VFS entrypoint + actual driver; resolver/permission/mount append
 * are explicit modeled seams, not complete production namespace execution. */
#define AURAFS_READDIR_FIXTURE_ONLY
#include "test_aurafs_readdir_gate.c"
#include "kernel/fs/vfs_open_guard.h"
static struct vfs_mount table[VFS_MAX_MOUNTS];
int vfsm_slots(void) { return VFS_MAX_MOUNTS; }
const struct vfs_mount *vfsm_get(int i) { return i >= 0 && i < VFS_MAX_MOUNTS && table[i].in_use ? &table[i] : NULL; }
static void mounts(const struct vfs_ops *ops) {
    memset(table, 0, sizeof(table)); table[0].in_use = 1; table[0].ops = ops;
    table[1] = table[0];
}
static struct vnode *resolved;
static unsigned lookups, permissions, appends;
static int perm_rc;
static struct vnode *resolve_path(const char *path) {
    assert(path); lookups++; if (seam == 4) pause_here(); return resolved;
}
static void *sched_current(void) { return NULL; }
int vfs_check_perm(struct vnode *v, int access, struct tcb *cur) {
    (void)v; (void)cur; assert(access == 4); permissions++;
    if (seam == 5) pause_here();
    return perm_rc;
}
static int append_mount_dirents(const char *path, struct vfs_dirent *out, int n, int max) {
    (void)path; appends++;
    if (seam == 6) pause_here();
    if (n < max) { memset(&out[n], 0, sizeof(out[n])); strcpy(out[n].name, "mounted"); out[n].type = VFS_TYPE_DIR; n++; }
    if (seam == 7) pause_here();
    return n;
}
static int64_t vfs_wrap_err(int64_t ret, int fallback) {
    if (ret >= 0) return ret;
    if (ret == -1) return -fallback;
    return errno_is_err((long)ret) ? ret : -fallback;
}
#include "kernel/fs/vfs_readdir_path.h"
static void *path_thread(void *unused) { (void)unused; enum_rc=vfs_readdir("/data/enumdir",entries,2); return NULL; }
static void path_pause(struct vnode *dir, struct vnode *file, int where, int fail, int pinned) {
    struct aurafs_snapshot pin = {0}; if (pinned) assert(aurafs_snapshot_create(&pin) == 0);
    bc_init(); root_sector = bm.tree_root_lba / 512; seam = where; fail_io = where == 0 && fail; fail_root = where == 3 && fail;
    memset(entries, 0xa5, sizeof(entries)); struct vfs_dirent saved[2]; memcpy(saved, entries, sizeof(saved));
    listing = dir; resolved = dir; watched = entries[0].name; armed = 1; paused = go = 0; watch_end = 0;
    pthread_t t; assert(!pthread_create(&t, NULL, path_thread, NULL));
    pthread_mutex_lock(&lock); struct timespec deadline;
    assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&cond, &lock, &deadline));
    pthread_mutex_unlock(&lock);
    assert(aurafs_open_admission.state == AURAFS_ADMISSION_WRITER && !dir->vfs_refs && !file->vfs_refs);
    if (where == 0 || where == 4 || where == 5 || fail) assert(!memcmp(entries, saved, sizeof(entries)));
    else if (where == 1) { struct vfs_dirent zero = {0}; assert(!memcmp(&entries[0], &zero, sizeof(zero))); }
    else if (where == 2) assert(!strcmp(entries[0].name, "entry") && entries[0].type == 0 && entries[0].inode == 0 && entries[0].size == 0);
    else check_entry(&entries[0], file->inode_id);
    if (where == 7 && !fail) assert(!strcmp(entries[1].name, "mounted"));
    else assert(!memcmp(&entries[1], &saved[1], sizeof(entries[1])));
    remount_must_be_busy(0); remount_must_be_busy(-1);
    struct remount_fingerprint a, b; remount_fingerprint(&a);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int writes = format_write_count, flushes = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    unsigned nq = lookups, np = permissions, na = appends;
    struct vfs_dirent out[2], old[2]; memset(out, 0x6c, sizeof(out)); memcpy(old, out, sizeof(out));
    assert(vfs_readdir("/other", out, 2) == -EBUSY && !memcmp(out, old, sizeof(out)));
    assert(vfs_readdir("/other", NULL, 0) == -EFAULT && vfs_readdir("/other", out, 0) == -EINVAL);
    assert(lookups == nq && permissions == np && appends == na);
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
        assert(enum_rc == 1 && !strcmp(entries[0].name, "mounted"));
    } else { assert(enum_rc == 2); check_entry(&entries[0], file->inode_id); }
    assert(btrfs_ops.readdir(dir, entries, 2) == 1 && !aurafs_open_admission.state); check_entry(&entries[0], file->inode_id);
    assert(aurafs_snapshot_release(&pin) == 0 && btrfs_sync(NULL) == 0); pauses++;
}
static int leases, enters, public_calls, held_calls, callback_rc;
static int enter(void *p) { (void)p; enters++; leases++; return 0; }
static void leave(void *p) { (void)p; leases--; }
static int public_enum(struct vnode *v, struct vfs_dirent *o, int n) { (void)v; (void)o; (void)n; public_calls++; return callback_rc; }
static int held_enum(struct vnode *v, struct vfs_dirent *o, int n) { (void)v; (void)o; (void)n; assert(leases==1); held_calls++; return callback_rc; }
static void errors(void) {
    seam = -1; struct vfs_dirent out[2]; struct vnode v = { .type = VFS_TYPE_DIR };
    struct vfs_ops fake = { .open_enter=enter, .open_leave=leave, .readdir=public_enum, .readdir_held=held_enum };
    v.ops=&fake; resolved=&v; mounts(&fake); callback_rc=-ENOSPC;
    assert(vfs_readdir("held",out,2)==-ENOSPC && held_calls==1 && !public_calls && enters==1 && !leases);
    struct vfs_open_guard g={0};
    assert(vfs_readdir_admitted(NULL,&v,out,2)==-EINVAL && vfs_readdir_admitted(&g,&v,out,2)==-EINVAL);
    struct vfs_ops foreign={0};g.count=1;g.ops[0]=&foreign;
    assert(vfs_readdir_admitted(&g,&v,out,2)==-EINVAL);
    assert(vfs_open_guard_begin(&g)==0);vfs_open_guard_end(&g);
    assert(vfs_readdir_admitted(&g,&v,out,2)==-EINVAL);
    struct vfs_ops bad={ .readdir_held=held_enum }; table[2].in_use=1;table[2].ops=&bad;
    unsigned nq=lookups; assert(vfs_readdir("bad",out,2)==-EINVAL && !leases && lookups==nq);
    assert(vfs_readdir("bad",NULL,0)==-EFAULT && vfs_readdir("bad",out,0)==-EINVAL && lookups==nq);
    mounts(&fake); resolved=NULL;
    assert(vfs_readdir("missing-held",out,2)==-ENOENT && !leases);
    resolved=&v; perm_rc=-EACCES;
    assert(vfs_readdir("deny-held",out,2)==-EACCES && !leases); perm_rc=0;
    v.type=VFS_TYPE_FILE;
    assert(vfs_readdir("file-held",out,2)==-ENOTDIR && !leases); v.type=VFS_TYPE_DIR;
    mounts(NULL);resolved=NULL;assert(vfs_readdir("missing",out,2)==-ENOENT);
    resolved=&v;v.ops=NULL;perm_rc=-EACCES;assert(vfs_readdir("deny",out,2)==-EACCES);perm_rc=0;
    v.type=VFS_TYPE_FILE;assert(vfs_readdir("file",out,2)==-ENOTDIR);v.type=VFS_TYPE_DIR;
    assert(vfs_readdir("no-ops",out,2)==-ENOSYS);v.ops=&foreign;assert(vfs_readdir("no-hook",out,2)==-ENOSYS);
    struct vfs_ops legacy={ .readdir=public_enum };v.ops=&legacy;
    callback_rc=-1;assert(vfs_readdir("legacy",out,2)==-EIO);
    callback_rc=-EACCES;assert(vfs_readdir("legacy",out,2)==-EACCES);
    callback_rc=0;assert(vfs_readdir("legacy",out,2)==1 && !strcmp(out[0].name,"mounted"));
    callback_rc=2;assert(vfs_readdir("full",out,2)==2);
}
int main(void) {
    const struct blkdev_ops ops={ .read=enum_rd,.write=wr,.sector_count=capacity,.flush=device_flush };
    assert(blkdev_register("aurafs-path-readdir",&ops,NULL,512)==0);
    for(int dual=0;dual<2;dual++) {
        format_fault_reset();allow_dual=dual;assert(btrfs_init(0)==0);mounts(&btrfs_ops);
        assert(btrfs_mkdir(NULL,"enumdir")==0);
        struct vnode *file=btrfs_create(NULL,"enumdir/entry");assert(file && btrfs_write(file,0,"ABC",3)==3 && btrfs_sync(NULL)==0);
        struct vnode *dir=btrfs_lookup(NULL,"enumdir");assert(dir);
        for(int pinned=0;pinned<2;pinned++) {
            path_pause(dir,file,4,0,pinned);path_pause(dir,file,5,0,pinned);
            path_pause(dir,file,0,0,pinned);path_pause(dir,file,0,1,pinned);
            path_pause(dir,file,1,0,pinned);path_pause(dir,file,2,0,pinned);
            path_pause(dir,file,6,0,pinned);path_pause(dir,file,7,0,pinned);
        }
        assert(btrfs_init(0)==0);resolved=btrfs_lookup(NULL,"enumdir");assert(resolved);
        assert(vfs_readdir("fresh",entries,2)==2);
    }
    errors();printf("AuraFS M6an: PASS (%u exact VFS readdir pauses; prelookup/permissions/metadata/name copy/mount append, held dispatch and error unwind)\n",pauses);return 0;
}
