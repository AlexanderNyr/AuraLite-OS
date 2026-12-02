#ifndef AURALITE_VFS_STAT_PATH_H
#define AURALITE_VFS_STAT_PATH_H
/* Included at vfs.c's original entrypoint location, after resolver/error
 * helpers. Exact production function is also host-testable via explicit seams. */
#include "kernel/fs/vfs_stat_internal.h"
int vfs_stat_in_guard(const char *path, struct vfs_stat *out,
                      const struct vfs_open_guard *guard) {
    if (!out) return -EFAULT;
    if (!guard) return -EINVAL; /* Trusted internal live context, not auth. */
    int r;
    struct vnode *vn = resolve_path(path);
    if (!vn) { r = -ENOENT; goto done; }
    if (!vn->ops) { r = -EINVAL; goto done; }
    if (vn->ops->stat || vn->ops->stat_held) {
        r = (int)vfs_wrap_err(vfs_stat_admitted(guard, vn, out), EIO);
        goto done;
    }
    /* Legacy default fields, now read and copied under the acquired guard.
     * This is not atomic storage publication or caller-buffer ownership. */
    struct vfs_stat result = {0};
    result.type  = vn->type;
    result.mode  = vn->mode ? vn->mode : (vn->type == VFS_TYPE_DIR ? 0755 : 0644);
    result.uid   = vn->uid;
    result.gid   = vn->gid;
    result.size  = vn->size;
    result.inode = vn->inode_id;
    result.nlink = 1;
    result.mtime = vn->mtime;
    result.ctime = vn->ctime;
    result.atime = vn->atime;
    memcpy(out, &result, sizeof(result));
    r = 0;
done:
    return r;
}
int vfs_stat(const char *path, struct vfs_stat *out) {
    if (!out) return -EFAULT;
    struct vfs_open_guard guard;
    int r = vfs_open_guard_begin(&guard);
    if (r) return r; /* BEFORE any lookup / borrowed-vnode acquisition. */
    r = vfs_stat_in_guard(path, out, &guard);
    vfs_open_guard_end(&guard);
    return r;
}
#endif
