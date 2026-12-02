/* kernel/fs/symlink.c — baseline in-memory symlink, readlink, fstat, lstat.
 *
 * This layer provides POSIX-style symbolic links for the VFS while persistent
 * per-filesystem symlink storage is still future work.  Links are stored in a
 * small kernel registry keyed by absolute path.  stat/open follow final links
 * via vfs.c; lstat/readlink inspect the link object itself.
 */

#include "kernel/fs/vfs.h"
#include "kernel/lib/errno.h"
#include "kernel/lib/string.h"
#include "kernel/mm/slab.h"
#include "kernel/proc/scheduler.h"
#include "kernel/proc/thread.h"

#define VFS_MAX_SYMLINKS 32
#define VFS_SYMLINK_TARGET_MAX VFS_PATH_MAX

struct symlink_node {
    int in_use;
    char path[VFS_PATH_MAX];
    char target[VFS_SYMLINK_TARGET_MAX];
    struct vnode *vn;
};

static struct symlink_node symlinks[VFS_MAX_SYMLINKS];

static int find_symlink(const char *path) {
    if (!path) return -1;
    for (int i = 0; i < VFS_MAX_SYMLINKS; i++) {
        if (symlinks[i].in_use && strcmp(symlinks[i].path, path) == 0) return i;
    }
    return -1;
}

int vfs_symlink_lookup(const char *path, char *target, size_t target_len) {
    int idx = find_symlink(path);
    if (idx < 0) return -ENOENT;
    if (target && target_len > 0) {
        strncpy(target, symlinks[idx].target, target_len - 1);
        target[target_len - 1] = '\0';
    }
    return 0;
}

struct vnode *vfs_symlink_vnode(const char *path) {
    int idx = find_symlink(path);
    return idx >= 0 ? symlinks[idx].vn : NULL;
}

int vfs_unlink_symlink(const char *path) {
    int idx = find_symlink(path);
    if (idx < 0) return -ENOENT;
    if (symlinks[idx].vn) slab_free(vnode_cache, symlinks[idx].vn);
    memset(&symlinks[idx], 0, sizeof(symlinks[idx]));
    return 0;
}

int vfs_symlink(const char *target, const char *linkpath) {
    if (!target || !linkpath || linkpath[0] != '/' || target[0] == '\0') return -EINVAL;
    if (find_symlink(linkpath) >= 0) return -EEXIST;
    struct vfs_stat st;
    if (vfs_stat(linkpath, &st) == 0) return -EEXIST;

    int slot = -1;
    for (int i = 0; i < VFS_MAX_SYMLINKS; i++) {
        if (!symlinks[i].in_use) { slot = i; break; }
    }
    if (slot < 0) return -ENOSPC;

    struct vnode *vn = slab_alloc(vnode_cache);
    if (!vn) return -ENOMEM;
    memset(vn, 0, sizeof(*vn));
    strncpy(vn->name, linkpath, VFS_PATH_MAX - 1);
    vn->type = VFS_TYPE_SYMLINK;
    vn->mode = 0777;
    vn->size = strlen(target);
    vfs_stamp_created(vn);
    tcb_t *cur = sched_current();
    if (cur) { vn->uid = cur->euid; vn->gid = cur->egid; }

    symlinks[slot].in_use = 1;
    strncpy(symlinks[slot].path, linkpath, VFS_PATH_MAX - 1);
    strncpy(symlinks[slot].target, target, VFS_SYMLINK_TARGET_MAX - 1);
    symlinks[slot].vn = vn;
    return 0;
}

#include "kernel/fs/vfs_readlink_guard.h"

/* Q13: vfs_link() is implemented in vfs.c (was an ENOSYS stub here). */

#include "kernel/fs/vfs_fstat_guard.h"

#include "kernel/fs/vfs_lstat_guard.h"
