#ifndef AURALITE_VFS_OPEN_GUARD_H
#define AURALITE_VFS_OPEN_GUARD_H
#include "kernel/fs/vfsmount.h"
#include "kernel/lib/errno.h"

/* Conservative scope: lease every registered hooked mount before ANY lookup,
 * including parent permission and symlink resolution. Table registration must
 * stay boot-time/quiescent as vfsmount.h already requires. Reused by path
 * truncate/stat too; unrelated/FIFO paths may therefore delay remount.
 * Store exact acquired pairs for unwind. */
struct vfs_open_guard {
    const struct vfs_ops *ops[VFS_MAX_MOUNTS];
    void *data[VFS_MAX_MOUNTS];
    unsigned count;
};
static inline void vfs_open_guard_end(struct vfs_open_guard *g) {
    while (g->count) {
        unsigned i = --g->count;
        g->ops[i]->open_leave(g->data[i]);
    }
}
static inline int vfs_open_guard_begin(struct vfs_open_guard *g) {
    g->count = 0;
    int slots = vfsm_slots();
    if (slots < 0 || slots > VFS_MAX_MOUNTS) return -EINVAL;
    for (int i = 0; i < slots; i++) {
        const struct vfs_mount *m = vfsm_get(i);
        if (!m || !m->ops) continue;
        const struct vfs_ops *ops = m->ops;
        if ((ops->truncate_open || ops->stat_held || ops->readdir_held) && (!ops->open_enter || !ops->open_leave)) {
            vfs_open_guard_end(g); return -EINVAL;
        }
        if (!ops->open_enter && !ops->open_leave) continue;
        if (!ops->open_enter || !ops->open_leave) {
            vfs_open_guard_end(g); return -EINVAL;
        }
        unsigned j;
        for (j = 0; j < g->count; j++)
            if (g->ops[j] == ops && g->data[j] == m->fs_data) break;
        if (j < g->count) continue;
        int rc = ops->open_enter(m->fs_data);
        if (rc) { vfs_open_guard_end(g); return rc < 0 ? rc : -EIO; }
        g->ops[g->count] = ops; g->data[g->count++] = m->fs_data;
    }
    return 0;
}
/* Single exit wrapper: every body success/error releases all leases, AFTER
 * the body publishes an OFD vnode reference or abandons the lookup result. */
static inline int vfs_open_with_guard(const char *path, int flags, int mode,
                                     int (*body)(const char *, int, int)) {
    struct vfs_open_guard guard;
    int rc = vfs_open_guard_begin(&guard);
    if (rc) return rc;
    rc = body(path, flags, mode);
    vfs_open_guard_end(&guard);
    return rc;
}
/* Trusted open-body context, valid only until wrapper end. All registered
 * pairs were acquired; vnode's ops must be in that exact acquired set before
 * a held callback is used. A gate bit alone is NOT evidence of ownership. */
static inline int vfs_open_truncate_admitted(const struct vfs_open_guard *g,
                                            struct vnode *vn, uint64_t size) {
    if (!vn || !vn->ops) return -EINVAL;
    const struct vfs_ops *ops = vn->ops;
    if (ops->truncate_open) {
        if (!g) return -EINVAL;
        unsigned i;
        for (i = 0; i < g->count; i++) if (g->ops[i] == ops) break;
        if (i == g->count) return -EINVAL;
        return ops->truncate_open(vn, size);
    }
    /* Preserve old O_TRUNC behavior for other drivers, including no hook. */
    return ops->truncate ? ops->truncate(vn, size) : 0;
}
/* Trusted path-stat context. No writer-bit shortcut: only acquired ops set
 * authorizes the held callback. Legacy non-hook drivers keep public dispatch. */
static inline int vfs_stat_admitted(const struct vfs_open_guard *g,
                                    struct vnode *vn, struct vfs_stat *out) {
    if (!vn || !vn->ops || !out) return -EINVAL;
    const struct vfs_ops *ops = vn->ops;
    if (ops->stat_held) {
        if (!g) return -EINVAL;
        unsigned i;
        for (i = 0; i < g->count; i++) if (g->ops[i] == ops) break;
        if (i == g->count) return -EINVAL;
        return ops->stat_held(vn, out);
    }
    return ops->stat ? ops->stat(vn, out) : -EINVAL;
}
/* Trusted acquired-set dispatch, not authorization/epoch authentication. */
static inline int vfs_readdir_admitted(const struct vfs_open_guard *g,
                                       struct vnode *vn, struct vfs_dirent *out,
                                       int max) {
    if (!vn || !vn->ops || !out || max <= 0) return -EINVAL;
    const struct vfs_ops *ops = vn->ops;
    if (ops->readdir_held) {
        if (!g) return -EINVAL;
        unsigned i;
        for (i = 0; i < g->count; i++) if (g->ops[i] == ops) break;
        if (i == g->count) return -EINVAL;
        return ops->readdir_held(vn, out, max);
    }
    return ops->readdir ? ops->readdir(vn, out, max) : -ENOSYS;
}
static inline int vfs_open_with_guard_context(const char *path, int flags, int mode,
                          int (*body)(const char *, int, int, const struct vfs_open_guard *)) {
    struct vfs_open_guard guard;
    int rc = vfs_open_guard_begin(&guard);
    if (rc) return rc;
    rc = body(path, flags, mode, &guard);
    vfs_open_guard_end(&guard);
    return rc;
}
#endif
