#ifndef AURALITE_VFS_READDIR_PATH_H
#define AURALITE_VFS_READDIR_PATH_H
/* Exact production entrypoint included after resolver/permission/mount-append
 * helpers. Guard covers lookup through appended mount-dirent result. */
int vfs_readdir(const char *path, struct vfs_dirent *out, int max) {
    if (!out) return -EFAULT;
    if (max <= 0) return -EINVAL;
    struct vfs_open_guard guard;
    int r = vfs_open_guard_begin(&guard);
    if (r) return r;
    struct vnode *vn = resolve_path(path);
    if (!vn) { r = -ENOENT; goto done; }
    r = vfs_check_perm(vn, 4 /* R_OK */, sched_current());
    if (r != 0) goto done;
    if (vn->type != VFS_TYPE_DIR) { r = -ENOTDIR; goto done; }
    if (!vn->ops) { r = -ENOSYS; goto done; }
    r = (int)vfs_wrap_err(vfs_readdir_admitted(&guard, vn, out, max), EIO);
    if (r < 0) goto done;
    r = append_mount_dirents(path, out, r, max);
done:
    vfs_open_guard_end(&guard);
    return r;
}
#endif
