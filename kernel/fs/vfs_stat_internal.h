#ifndef AURALITE_VFS_STAT_INTERNAL_H
#define AURALITE_VFS_STAT_INTERNAL_H
#include "kernel/fs/vfs_open_guard.h"
/* INTERNAL only: caller owns live mount-set guard until result/error return.
 * Does not acquire/release. Not safe with fabricated/stale/copied contexts.
 * Avoids releasing between lstat registry miss and ordinary path lookup. */
int vfs_stat_in_guard(const char *path, struct vfs_stat *out,
                      const struct vfs_open_guard *guard);
#endif
