#ifndef AURALITE_VFS_LSTAT_GUARD_H
#define AURALITE_VFS_LSTAT_GUARD_H
#include "kernel/fs/vfs_stat_internal.h"
/* Filesystem lease only: raw registry unlink/free does NOT take this guard.
 * Registry pointer ownership/concurrent unlink is still an open contract. */
static int vfs_lstat_from_vnode(const struct vfs_open_guard *guard,
                               struct vnode *vn, struct vfs_stat *out) {
    if (!vn || !out) return -EFAULT;
    if (vn->ops && (vn->ops->stat || vn->ops->stat_held)) {
        int r = vfs_stat_admitted(guard, vn, out);
        return r < 0 ? -EIO : 0; /* Preserve old link callback convention. */
    }
    struct vfs_stat result = {0};
    result.type = vn->type;
    result.mode = vn->mode ? vn->mode : (vn->type == VFS_TYPE_DIR ? 0755 : 0644);
    result.uid = vn->uid;
    result.gid = vn->gid;
    result.size = vn->size;
    result.inode = vn->inode_id;
    result.nlink = 1;
    result.mtime = vn->mtime;
    result.ctime = vn->ctime;
    result.atime = vn->atime;
    memcpy(out, &result, sizeof(result));
    return 0;
}
int vfs_lstat(const char *path, struct vfs_stat *st) {
    if (!st) return -EFAULT;
    struct vfs_open_guard guard;
    int r = vfs_open_guard_begin(&guard);
    if (r) return r; /* Before even initial registry pointer acquisition. */
    struct vnode *link = vfs_symlink_vnode(path);
    if (link) r = vfs_lstat_from_vnode(&guard, link, st);
    else r = vfs_stat_in_guard(path, st, &guard); /* NO recursive admission. */
    vfs_open_guard_end(&guard);
    return r;
}
#endif
