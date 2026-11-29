#ifndef AURALITE_VFS_TRUNCATE_PATH_H
#define AURALITE_VFS_TRUNCATE_PATH_H
/* Included by vfs.c after resolve_path / vfs_wrap_err / timestamp helpers.
 * Keep the exact production path interval host-testable without mocking the
 * entire VFS translation unit. No policy changes beyond lifecycle admission. */
int vfs_truncate(const char *path, uint64_t new_size) {
    struct vfs_open_guard guard;
    int r = vfs_open_guard_begin(&guard);
    if (r) return r; /* No lookup, vnode access, stamp or driver call on busy. */
    struct vnode *vn = resolve_path(path);
    if (!vn) { r = -ENOENT; goto out; }
    /* Path truncate historically requires a public hook, unlike O_TRUNC's
     * legacy no-hook no-op. Preserve that distinction. */
    if (!vn->ops || !vn->ops->truncate) { r = -EINVAL; goto out; }
    r = (int)vfs_wrap_err(vfs_open_truncate_admitted(&guard, vn, new_size), EIO);
    if (r == 0) vfs_stamp_modified(vn);
out:
    vfs_open_guard_end(&guard);
    return r;
}
#endif
