#ifndef AURALITE_FS_VFS_H
#define AURALITE_FS_VFS_H

#include <stdint.h>
#include <stddef.h>
#include "kernel/proc/wait_queue.h"

/*
 * Virtual File System.
 *
 * A vnode-based VFS that abstracts over multiple backing filesystems.  Each
 * filesystem registers a set of operations; the VFS dispatches by longest-
 * prefix mount match.
 *
 * Currently mounted:
 *   "/"      USTAR initrd                       (read-only)
 *   "/dev"   devfs                              (/dev/null, /dev/zero)
 *   "/tmp"   tmpfs                              (writable, in-memory)
 *   "/disk"  diskfs                             (tiny persistent, AHCI)
 *   "/fat"   fat32                              (full FAT32 with LFN + subdirs)
 *   "/ext2"  ext2                               (full ext2 with indirect blocks)
 *
 * Most ops are optional — read-only filesystems simply leave them NULL and
 * the VFS returns -ENOTSUP-equivalent (-1).
 */

#define VFS_MAX_MOUNTS   16   /* Q12: +/dev/shm on top of the disk-fs probes */
#define VFS_PATH_MAX     256
#define VFS_MAX_FDS      64
#define VFS_MAX_DIRENTS  256          /* per readdir() call */

#define VFS_TYPE_FILE     1
#define VFS_TYPE_DIR      2
#define VFS_TYPE_CHARDEV  3
#define VFS_TYPE_SYMLINK  4
#define VFS_TYPE_FIFO     5

/* open(2) flags — Linux/asm-generic ABI values (must match libc/include/fcntl.h).
 *
 * The access mode is a 2-bit enumerated field, NOT independent flags: because
 * O_RDONLY == 0, never test `flags & O_RDONLY`.  Extract it with O_ACCMODE and
 * compare against O_RDONLY/O_WRONLY/O_RDWR.  POSIX.1-2017 <fcntl.h>. */
#define O_RDONLY    0x0000      /* access mode: read only (value 0!) */
#define O_WRONLY    0x0001      /* access mode: write only */
#define O_RDWR      0x0002      /* access mode: read/write */
#define O_ACCMODE   0x0003      /* mask isolating the access-mode field */
#define O_CREAT     0x0040      /* creation: create if absent */
#define O_EXCL      0x0080      /* creation: with O_CREAT, fail if exists */
#define O_TRUNC     0x0200      /* creation: truncate regular file to 0 */
#define O_APPEND    0x0400      /* status:   append before each write */
#define O_NONBLOCK  0x0800      /* status:   non-blocking I/O */
#define O_DIRECTORY 0x10000     /* creation: fail if not a directory */
#define O_CLOEXEC   0x80000     /* creation: set FD_CLOEXEC on the new fd */

/* fcntl(2) commands — Linux/asm-generic ABI values. */
#define F_DUPFD          0
#define F_GETFD          1
#define F_SETFD          2
#define F_GETFL          3
#define F_SETFL          4
#define F_GETLK          5
#define F_SETLK          6
#define F_SETLKW         7
#define F_DUPFD_CLOEXEC  1030   /* F_LINUX_SPECIFIC_BASE (1024) + 6 */

/* File-descriptor flag (F_GETFD/F_SETFD namespace; separate from O_* status). */
#define FD_CLOEXEC       1

/* Permission bits (POSIX subset).  Filesystems that don't track perms
 * report 0o755 for directories and 0o644 for files by convention. */
#define VFS_PERM_USR_R  0400
#define VFS_PERM_USR_W  0200
#define VFS_PERM_USR_X  0100

/* Forward declarations. */
struct vnode;
struct ofd;

/* A directory entry returned by readdir(). */
struct vfs_dirent {
    char     name[VFS_PATH_MAX];
    uint32_t type;          /* VFS_TYPE_FILE | VFS_TYPE_DIR | … */
    uint64_t size;          /* file size; 0 for directories */
    uint64_t inode;         /* filesystem-specific identifier */
};

/* Stat information for stat(). */
struct vfs_stat {
    uint32_t type;
    uint32_t mode;          /* perm bits, low 12 bits used */
    uint32_t uid;
    uint32_t gid;
    uint64_t size;          /* in bytes */
    uint64_t inode;         /* fs-specific inode/cluster id */
    uint32_t nlink;         /* hard link count (1 if unknown) */
    uint32_t blocks;        /* allocated blocks (fs unit) */
    uint64_t mtime;         /* modification time (Unix epoch, 0 if unknown) */
    uint64_t ctime;         /* creation time */
    uint64_t atime;         /* access time */
};

/* ============================================================================
 * FSMODERN M3 — the durability contract.
 *
 * Before M3 "is my data safe?" had no answer a caller could act on: every
 * filesystem flushed something at some point, and the only thing keeping a
 * write alive was a 1 Hz timer tick.  Measured on this tree: with the write
 * syscall returning success, killing the machine 0.5 s later lost the file
 * (test_fs_crash.sh, docs/filesystems_perf.md).
 *
 * The contract, in one sentence: SYNC_DATA means "this file's contents are on
 * the medium now", and a filesystem that cannot promise that says so ONCE, in
 * its ops table, instead of failing silently at the moment it matters.
 * ==========================================================================*/

/* What a sync request actually needs to put on the medium. */
enum fs_sync_mode {
    SYNC_DATA = 1,   /* everything: this file's bytes AND the metadata that
                      * names them.  What fsync() means. */
    SYNC_META = 2,   /* only the index: directory entries, allocation, the
                      * superblock.  What a rename() needs to survive. */
};

/* FSMODERN M3: how much a filesystem is willing to promise.
 *
 * FS_DURABILITY_EXACT  -- a successful write() followed by .sync(SYNC_DATA)
 *                         leaves the file readable on the next boot.  FAT32
 *                         and diskfs are here: their state IS the cache, so
 *                         flushing the cache is the whole job.
 * FS_DURABILITY_WEAK   -- the filesystem cannot make that promise and knows
 *                         why.  btrfs keeps its tree index in RAM and ext2
 *                         writes its inode table lazily; on both, a power cut
 *                         can lose a write that returned success.  The mount
 *                         receipt says so -- honest degradation, named.
 * FS_DURABILITY_VOLATILE -- there is no medium to be durable ON (tmpfs, and
 *                         the volumes built on it).  sync() succeeds because
 *                         there is nothing pending, but NO amount of syncing
 *                         makes the file survive a power cut, and a receipt
 *                         that told the reader "call sync before relying on
 *                         it" would be advising the impossible.  Separating
 *                         this from WEAK is what keeps that advice true for
 *                         the filesystems where it IS true.
 *
 * The point of the declaration is NOT to excuse the behaviour; it is to make
 * `sync` mean something checkable, and to give M6 a list of drivers to move
 * from WEAK to EXACT one at a time.
 */
enum fs_durability {
    FS_DURABILITY_EXACT = 0,
    FS_DURABILITY_WEAK  = 1,
    FS_DURABILITY_VOLATILE = 2,
};

/* Human-readable name for a durability class (for receipts). */
const char *fs_durability_name(enum fs_durability d);

/* Filesystem operations.  All paths passed in are relative to the mount root,
 * without a leading slash (e.g. "subdir/file.txt").  Optional ops can be NULL. */
struct vfs_ops {
    /* Required: resolve a path to a vnode, or return NULL. */
    struct vnode *(*lookup)(void *fs_data, const char *path);

    /* Optional: create a regular file. */
    struct vnode *(*create)(void *fs_data, const char *path);

    /* Required for files: read/write. */
    int64_t (*read)(struct vnode *vn, uint64_t pos, void *buf, uint64_t count);
    int64_t (*write)(struct vnode *vn, uint64_t pos, const void *buf, uint64_t count);

    /* Optional: list directory entries.  out[] is caller-provided.  Returns
     * number of entries written, or -1 on error. */
    int (*readdir)(struct vnode *vn, struct vfs_dirent *out, int max);

    /* Optional: directory mutation. */
    int (*mkdir)(void *fs_data, const char *path);
    int (*rmdir)(void *fs_data, const char *path);
    int (*unlink)(void *fs_data, const char *path);
    int (*rename)(void *fs_data, const char *from, const char *to);

    /* Optional Q13: hard-link creation within one mount.  Absent => the
     * operation reports EPERM, POSIX's wording for "links not supported"
     * (this is what FAT32/exFAT deliver). */
    int (*link)(void *fs_data, const char *old, const char *new);

    /* Optional Q13: set access/modification times (Unix seconds; the VFS
     * stores second-granularity timestamps).  Absent => the fs cannot
     * persist times and utimens* returns EOPNOTSUPP rather than pretending
     * (the only exceptions are in-memory objects — symlinks and named
     * FIFOs — fully represented by their vnode). */
    int (*settimes)(struct vnode *vn, uint64_t atime, uint64_t mtime);

    /* Optional: stat (default fills from vnode if NULL). */
    int (*stat)(struct vnode *vn, struct vfs_stat *out);

    /* Optional: truncate to given size (extends with zeros or shrinks). */
    int (*truncate)(struct vnode *vn, uint64_t new_size);

    /* Optional: sync any cached metadata. */
    int (*sync)(void *fs_data);

    /* Optional: device control (ioctl).  @arg is a kernel pointer to a buffer
     * the syscall layer has copied in (and copies back out).  Returns 0 or a
     * negative errno; absence implies the node is not an ioctl-capable device. */
    int (*ioctl)(struct vnode *vn, unsigned long cmd, void *arg);

    /* Optional P7: chmod and chown persistence. */
    int (*chmod)(struct vnode *vn, uint32_t mode);
    int (*chown)(struct vnode *vn, uint32_t uid, uint32_t gid);

    /* FSMODERN M3: per-INODE durability.
     *
     * `sync(fs_data)` above is the mount-wide flush SYS_SYNC uses; this is
     * the fsync() shape -- "make THIS file's data durable" -- and it is what
     * a caller reaches for when it needs the promise rather than a timeline.
     * NULL means the filesystem has no per-file notion of the operation: the
     * VFS then falls back to the mount-wide `.sync` (correct for anything
     * whose state is the cache) and datasync reports success only if that
     * fallback exists.
     *
     * `mode` is enum fs_sync_mode. */
    int (*fsync)(struct vnode *vn, int mode);

    /* FSMODERN M3: the declaration.  Absent (0) means FS_DURABILITY_EXACT --
     * the default a driver gets by not knowing it is weak, which is why the
     * weak ones below are the ones that say so out loud. */
    enum fs_durability durability;

    /* Optional paired VFS-open handoff lease. Enter returns 0 or negative
     * errno; failure owns nothing. Leave cannot fail. VFS holds leases from
     * before path resolution through OFD vnode-ref publication or error.
     * Boot-time/quiescent mount-table registration only. Not a general
     * operation lock, and raw driver lookups do not acquire this lease.
     * Hooks may be exclusive (AuraFS): nested/reentrant opens may EBUSY. */
    int (*open_enter)(void *fs_data);
    void (*open_leave)(void *fs_data);

    /* Optional open/path-truncate callback ONLY under acquired lifecycle lease.
     * Do not reacquire/release it. VFS dispatch checks its guard's ops set;
     * direct driver truncate uses .truncate instead. Trusted kernel contract, not
     * caller authentication or a stale-vnode/epoch validity check. */
    int (*truncate_open)(struct vnode *vn, uint64_t new_size);

    /* Optional path-stat callback ONLY under this ops' acquired lifecycle
     * lease. Do not enter/leave recursively. VFS checks exact acquired ops
     * membership; trusted kernel context, not authorization or epoch proof.
     * Public driver .stat remains independently admitted. */
    int (*stat_held)(struct vnode *vn, struct vfs_stat *out);

    /* INTERNAL: only under this ops' acquired mount-set lease; public driver
     * .readdir remains independently admitted. No recursive enter/leave. */
    int (*readdir_held)(struct vnode *vn, struct vfs_dirent *out, int max);
};

/* A virtual inode. */
struct vnode {
    char     name[VFS_PATH_MAX];
    uint32_t type;          /* VFS_TYPE_* */
    uint32_t mode;          /* permission bits */
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    const struct vfs_ops *ops;
    void    *fs_data;       /* fs-private (e.g. inode struct pointer) */
    void    *mount_data;    /* mount-private (e.g. superblock) */
    uint64_t inode_id;      /* fs-specific id (cluster for FAT, inode # for ext2) */
    uint64_t mtime;         /* modification time (Unix epoch, 0 if unknown) */
    uint64_t ctime;         /* status/change or creation time, fs-dependent */
    uint64_t atime;         /* access time */
    /* RESIDUE2 T1 (SMP sweep): per-vnode append-serialisation lock.  An
     * O_APPEND write must read vn->size, write at EOF and expose the new
     * size as ONE atomic step, or two CPUs appending through different
     * OFDs overwrite each other's bytes (the VFS was single-threaded when
     * the seek-to-EOF + write pair was written — the TODO named this
     * lock).  Sleepable (a wait_queue, not a spinlock) because FS writes
     * block on disk I/O.  Zeroed vnode == unlocked, initialised queue. */
    volatile int wr_held;
    struct wait_queue wr_wq;
    uint32_t vfs_refs;      /* active OFD references (for vnode cache LRU) */
};

/* An open file handle.  File tables live in tcb_t, so fd numbers are
 * per-process; vfs.c keeps a fallback table for early boot before sched_init. */
/*
 * struct ofd — open file description (POSIX.1-2017 XBD §3.258).
 *
 * Holds the seek offset, file status flags (O_APPEND/O_NONBLOCK) and access
 * mode — all of which are SHARED across file descriptors created by dup(),
 * dup2(), fcntl(F_DUPFD) and fork().  A per-process FD table entry is just a
 * pointer to one of these; the per-fd FD_CLOEXEC flag lives in tcb_t::cloexec,
 * never here.
 *
 * refcount counts the number of FD-table slots (across all processes) pointing
 * at this OFD.  It is distinct from the underlying vnode's lifetime: the OFD is
 * freed when refcount reaches 0, and only then is the vnode/pipe released.
 */
struct ofd {
    struct vnode *vn;
    uint64_t      pos;          /* seek offset — shared via the OFD */
    int          access_mode;   /* O_RDONLY / O_WRONLY / O_RDWR (O_ACCMODE field) */
    int          append;        /* 1 if O_APPEND */
    int          nonblock;      /* 1 if O_NONBLOCK */
    int          refcount;      /* # of FD slots referencing this OFD; free at 0 */
    struct wait_queue read_wq;  /* wait queue for select/poll read readiness */
    struct wait_queue write_wq; /* wait queue for select/poll write readiness */
    /* The absolute path this description was opened with, so readlink() on
     * /proc/self/fd/<N> can answer like Linux's.  Empty for descriptions with
     * no name (pipe ends, socket ends): readlink then reports EINVAL, which is
     * also what a caller must handle for an anonymous fd. */
    char path[VFS_PATH_MAX];
};

const char *vfs_fd_path(int fd);

struct wait_queue *vfs_get_read_wq(struct ofd *o);
struct wait_queue *vfs_get_write_wq(struct ofd *o);

/* Readiness helpers for select()/poll() — understand pipes/FIFOs (BUG-28). */
/* FSMODERN M3: make one open file durable.
 *
 * The contract this implements (see enum fs_sync_mode above):
 *
 *   1. flush the page cache for this open file description (mapped pages);
 *   2. if the filesystem implements per-inode .fsync, call it with `mode`
 *      and report ITS answer -- that is the fsync() promise;
 *   3. otherwise fall back to the mount-wide .sync, which is exactly right
 *      for a filesystem whose on-disk state IS the cache (FAT32, diskfs,
 *      ext4, f2fs) and is the best a filesystem without a better answer can
 *      do (btrfs's .sync persists its tree root, so the fallback is also
 *      correct there);
 *   4. if the filesystem has neither, report -EOPNOTSUPP instead of
 *      pretending.
 *
 * Returns 0 when the caller may now believe the data is on the medium, or a
 * negative errno.  Before M3 this whole function was three lines that
 * ignored every return value. */
int vfs_fsync(struct ofd *o, int mode);
int vfs_fdatasync(struct ofd *o);

int vfs_ofd_is_readable(struct ofd *o);
int vfs_ofd_is_writable(struct ofd *o);

/* A mount point. */
struct vfs_mount {
    char     mount_path[VFS_PATH_MAX];
    const struct vfs_ops *ops;
    void    *fs_data;
    int      in_use;
};

/* ---- Lifecycle ---- */
void vfs_init(void);
int  vfs_mount(const char *path, const struct vfs_ops *ops, void *fs_data);

/* Timestamp helpers (seconds-resolution, realtime clock). */
uint64_t vfs_now(void);
void vfs_stamp_created(struct vnode *vn);
void vfs_stamp_accessed(struct vnode *vn);
void vfs_stamp_modified(struct vnode *vn);
void vfs_stamp_changed(struct vnode *vn);

/* ---- FD-based file I/O ---- */
int     vfs_open(const char *path, int flags, int mode);
int64_t vfs_read(int fd, void *buf, uint64_t count);
int64_t vfs_write(int fd, const void *buf, uint64_t count);
/* lseek whence values. */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

int64_t vfs_lseek(int fd, int64_t offset, int whence);  /* whence: SEEK_SET/CUR/END */

/* Positional I/O: read/write at @offset WITHOUT changing the shared OFD pos. */
int64_t vfs_pread(int fd, void *buf, uint64_t count, int64_t offset);
int64_t vfs_pwrite(int fd, const void *buf, uint64_t count, int64_t offset);

/* Scatter-gather I/O over a kernel-resident iovec array (already copied in). */
struct iovec {
    void  *iov_base;
    uint64_t iov_len;       /* size_t in userspace */
};
int64_t vfs_readv(int fd, const struct iovec *iov, int iovcnt);
int64_t vfs_writev(int fd, const struct iovec *iov, int iovcnt);

/* The file-descriptor table.  A process owns one; every thread of a
 * CLONE_FILES thread group SHARES the same object (pointer + refs), so a
 * file opened by one thread is visible in its siblings — the fork-style
 * snapshot previously taken on clone() handed 7-Zip's extract worker an
 * fd space where the panel thread's archive handle was EBADF (WR-2).
 * fork() still copies (POSIX): a fresh table via fdtab_alloc() +
 * vfs_fork_inherit(). */
struct fdtab {
    struct ofd *slots[VFS_MAX_FDS];   /* fd number -> shared OFD */
    uint8_t     cloexec[VFS_MAX_FDS]; /* FD_CLOEXEC per slot */
    volatile int refs;                /* sharing threads/processes (atomic) */
};

struct fdtab *fdtab_alloc(void);      /* zeroed table, refs = 1 */
struct fdtab *fdtab_ref(struct fdtab *t);   /* NULL-safe */
void          fdtab_unref(struct fdtab *t); /* last ref closes every fd */

/* OFD-table maintenance used by fork()/exit()/execve() in the process layer.
 * Copies the parent's slots (each OFD refcounted) and cloexec flags into
 * the (already allocated) child table.  src may be NULL: empty child. */
void    vfs_fork_inherit(struct fdtab *dst, const struct fdtab *src);
void    vfs_close_ofd(struct ofd *o, struct vnode *unused);
/* Explicit OFD references used by file-backed VMAs. */
void    vfs_ofd_get(struct ofd *o);
void    vfs_ofd_put(struct ofd *o);
int     vfs_close(int fd);
/* read from @o at @offset directly into a physical frame. Returns bytes read. */
int64_t vfs_read_at_phys(struct ofd *o, uint64_t offset, uint64_t phys, uint64_t count);

/* dup(): allocate a new FD that refers to the same vnode/offset.  Returns
 * the new FD or -1.  Cloexec is cleared on the returned FD (matches POSIX). */
int     vfs_dup(int oldfd);
/* dup2(): like dup but force the new FD number.  Closes newfd first if open. */
int     vfs_dup2(int oldfd, int newfd);
/* pipe(): create a unidirectional in-memory pipe; out_fds[0]=read, out_fds[1]=write. */
int     vfs_pipe(int out_fds[2]);
/* pipe2(): like pipe() but applies O_CLOEXEC / O_NONBLOCK atomically. */
int     vfs_pipe2(int out_fds[2], int flags);
/* True when @fd of the CURRENT thread refers to a devfs node (/dev/tty0,
 * /dev/null, /dev/zero).  SYS_READ and SYS_WRITE use this to decide whether
 * fd 0/1/2 still means "the console" or has been redirected elsewhere: only
 * devfs-backed standard descriptors take the hard-wired console path, so a
 * dup2 of a regular file or a pipe onto fd 0/1/2 is honoured.  Degenerate
 * slots (empty, out of range) answer true to preserve the old behaviour.
 *
 * SELFHOST SH6b.  This replaces vfs_fd_is_pipe(), which made the same
 * decision but only for pipes -- so `gterm` could capture a child's stdout
 * while `cmd > file` silently went to the console and left an empty file. */
int     vfs_fd_is_devfs(int fd);
/* fcntl(2): F_GETFL/F_SETFL/F_DUPFD/F_DUPFD_CLOEXEC plus the F_GETFD/F_SETFD
 * flag commands.  Returns a non-negative result or a negative errno. */
int     vfs_fcntl(int fd, int cmd, int arg);

/* ioctl(2): route to the fd's vnode ->ioctl op.  @karg is a kernel buffer the
 * caller has copied the user argument into; on return it holds the result to
 * copy back.  Returns 0 or a negative errno (-ENOTTY if not ioctl-capable). */
int     vfs_ioctl(int fd, unsigned long cmd, void *karg);

/* close-on-exec flag management. */
int     vfs_set_cloexec(int fd, int on);
int     vfs_get_cloexec(int fd);
/* RESIDUE2 T4: O_NONBLOCK state of an fd (tty blocking read path). */
int     vfs_fd_nonblock(int fd);
/* Close every FD with FD_CLOEXEC set.  Called from execve(). */
void    vfs_close_on_exec(void);
/* Guarantee fd 0/1/2 are occupied (opening /dev/null on any that are still
 * empty) for the current thread.  See vfs.c for why this matters. */
void    vfs_ensure_std_fds(void);

/* ---- Path operations (no FD needed) ---- */
int vfs_mkdir(const char *path, uint32_t mode);
int vfs_rmdir(const char *path);
int vfs_unlink(const char *path);
int vfs_rename(const char *from, const char *to);
int vfs_truncate(const char *path, uint64_t new_size);
int vfs_stat(const char *path, struct vfs_stat *out);
int vfs_mkfifo(const char *path, uint32_t mode);

/* Q13: hard links (link(2)/linkat(2)).  Cross-device attempts give EXDEV;
 * directories and the global-table symlinks give EPERM; filesystems
 * without a link hook (FAT32/exFAT) give EPERM. */
int vfs_link(const char *oldpath, const char *newpath);

/* Q13: utimensat(2)/futimens(2).  Times are Unix seconds; the sentinel
 * (uint64_t)-1 means "leave untouched" (UTIME_OMIT, resolved by the
 * syscall layer).  @nofollow: 1 => operate on the symlink itself. */
int vfs_settimes(const char *path, uint64_t atime, uint64_t mtime, int nofollow);
int vfs_fsettimes(int fd, uint64_t atime, uint64_t mtime);

/* Reconstruct an absolute path for a vnode from its mount and relative name.
 * Returns 0 on success, -1 if the mount cannot be identified or it does not
 * fit.  A -1 means "unknown" — never treat it as the root. */
int vfs_vnode_path(const struct vnode *vn, char *out, size_t out_len);

/* readdir: pass a path; entries are written into out[].  Returns count or -1. */
int vfs_readdir(const char *path, struct vfs_dirent *out, int max);

/* Pretty-print a directory listing (for `ls`). */
void vfs_list(const char *path);

/* P7: Permission checking & credential ops */
struct tcb;
int vfs_check_perm(struct vnode *vn, int access, struct tcb *tcb);
struct vnode *vfs_get_vnode(int fd);
int vfs_chmod(const char *path, uint32_t mode);
int vfs_fchmod(int fd, uint32_t mode);
int vfs_chown(const char *path, uint32_t uid, uint32_t gid);
int vfs_fchown(int fd, uint32_t uid, uint32_t gid);
int vfs_access(const char *path, int mode);

/* In-memory symlink registry helpers (implemented in symlink.c). */
int vfs_symlink_lookup(const char *path, char *target, size_t target_len);
struct vnode *vfs_symlink_vnode(const char *path);
int vfs_unlink_symlink(const char *path);

/*
 * RESIDUE2 T4: resolve every symlink component of @path through the VFS
 * registry and canonicalise; the installation policy judges THIS.  Returns
 * 0 on success, -1 on non-absolute/oversized/looping input.
 */
int vfs_realpath(const char *path, char *out, size_t out_len);

/* Phase 10 gate test. */
void vfs_self_test(void);

#endif /* AURALITE_FS_VFS_H */
