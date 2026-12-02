#ifndef AURALITE_VFS_FSTAT_GUARD_H
#define AURALITE_VFS_FSTAT_GUARD_H
#include "kernel/fs/vfs_open_guard.h"
/* Exact production entrypoint. Mount-set lease precedes FD lookup; this does
 * NOT replace FD/OFD table synchronization or make concurrent close safe. */
int vfs_fstat(int fd, struct vfs_stat *st) {
    if (!st) return -EFAULT;
    struct vfs_open_guard guard;
    int r = vfs_open_guard_begin(&guard);
    if (r) return r;
    struct vnode *vn = vfs_get_vnode(fd);
    if (!vn) { r = -EBADF; goto done; }
    if (vn->ops && (vn->ops->stat || vn->ops->stat_held)) {
        r = vfs_stat_admitted(&guard, vn, st);
        /* Preserve historical fstat callback convention, unlike path stat:
         * every negative callback result maps to EIO; positive maps to zero. */
        r = r < 0 ? -EIO : 0;
        goto done;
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
    memcpy(st, &result, sizeof(result));
    r = 0;
done:
    vfs_open_guard_end(&guard);
    return r;
}
#endif
