/* M6al: EXACT production readlink body/wrapper. Registry, FD-path, mount
 * table and clock/timestamp seams MODELED; real AuraFS gate/cache/device.
 * Not registry unlink/free or FD-table concurrent-close safety evidence. */
#define AURAFS_STAT_FIXTURE_ONLY
#include "test_aurafs_stat_gate.c"
#include "kernel/fs/vfs_open_guard.h"
static struct vfs_mount table[VFS_MAX_MOUNTS];
int vfsm_slots(void) { return VFS_MAX_MOUNTS; }
const struct vfs_mount *vfsm_get(int i) { return i >= 0 && i < VFS_MAX_MOUNTS && table[i].in_use ? &table[i] : NULL; }
static void mounts(const struct vfs_ops *ops) {
    memset(table, 0, sizeof(table)); table[0].in_use = 1; table[0].ops = ops;
    table[1] = table[0]; /* exact alias pair must deduplicate */
}
static struct { char target[128]; struct vnode *vn; } symlinks[1];
static struct vnode link_node;
static unsigned registry_queries, fd_queries, stamps, pauses;
static const char *fd_name = "/data/readlink-file";
static int last_fd;
static int find_symlink(const char *path) {
    registry_queries++;
    if (seam == 3) pause_here();
    return !strcmp(path, "/tmp/readlink-link") ? 0 : -1;
}
const char *vfs_fd_path(int fd) {
    fd_queries++; last_fd = fd;
    if (seam == 4) pause_here();
    return fd == 7 ? fd_name : NULL;
}
void vfs_stamp_accessed(struct vnode *vn) {
    if (seam == 5) pause_here();
    assert(vn == &link_node); stamps++; vn->atime = 777; /* modeled clock */
    if (seam == 6) pause_here();
}
static char link_output[64];
static void *readlink_copy(void *dst, const void *src, size_t n) {
    if (dst == link_output && seam == 1) pause_here();
    void *r = memcpy(dst, src, n);
    if (dst == link_output && seam == 2) pause_here();
    return r;
}
#define memcpy readlink_copy
#include "kernel/fs/vfs_readlink_guard.h"
#undef memcpy
static const char *request;
static size_t request_size;
static int result;
static void *readlink_thread(void *unused) { (void)unused; result = vfs_readlink(request, link_output, request_size); return NULL; }
static void check_bytes(const char *target, size_t n) {
    assert(!memcmp(link_output, target, n));
    for (size_t i = n; i < sizeof(link_output); i++) assert((unsigned char)link_output[i] == 0xa5);
}
static void wait_pause(void) {
    pthread_mutex_lock(&lock); struct timespec deadline;
    assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&cond, &lock, &deadline));
    pthread_mutex_unlock(&lock);
}
static void run_pause(struct vnode *v, int procfd, int where, int pinned) {
    struct aurafs_snapshot pin = {0}; if (pinned) assert(aurafs_snapshot_create(&pin) == 0);
    bc_init(); seam = where; link_node.atime = 111;
    request = procfd ? "/proc/self/fd/7" : "/tmp/readlink-link";
    request_size = pinned ? 4 : sizeof(link_output);
    const char *target = procfd ? fd_name : symlinks[0].target;
    size_t n = strlen(target); if (n > request_size) n = request_size;
    memset(link_output, 0xa5, sizeof(link_output));
    unsigned rq = registry_queries, fq = fd_queries, ts = stamps;
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int writes = format_write_count, flushes = flush_calls;
    armed = 1; paused = go = 0; pthread_t t;
    assert(!pthread_create(&t, NULL, readlink_thread, NULL)); wait_pause();
    assert(aurafs_open_admission.state == AURAFS_ADMISSION_WRITER && !v->vfs_refs);
    assert(registry_queries == rq + !procfd && fd_queries == fq + procfd);
    assert(reads == all_backend_reads && probes == capacity_probes && writes == format_write_count && flushes == flush_calls);
    if (where == 2 || where == 5 || where == 6) check_bytes(target, n);
    else for (size_t i = 0; i < sizeof(link_output); i++) assert((unsigned char)link_output[i] == 0xa5);
    assert(stamps == ts + (!procfd && where == 6));
    assert(link_node.atime == (uint64_t)(!procfd && where == 6 ? 777 : 111));
    remount_must_be_busy(0); remount_must_be_busy(-1); busy_stat(v);
    struct remount_fingerprint a, b; remount_fingerprint(&a);
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    char bytes[8], saved[8]; memset(bytes, 0x5a, sizeof(bytes)); memcpy(saved, bytes, sizeof(bytes));
    assert(vfs_readlink("/tmp/readlink-link", bytes, sizeof(bytes)) == -EBUSY);
    assert(vfs_readlink("/proc/self/fd/7", bytes, sizeof(bytes)) == -EBUSY);
    assert(vfs_readlink(NULL, bytes, sizeof(bytes)) == -EFAULT);
    assert(vfs_readlink("/missing", NULL, 0) == -EFAULT);
    assert(vfs_readlink("/missing", bytes, 0) == -EINVAL);
    assert(!memcmp(bytes, saved, sizeof(bytes)));
    assert(registry_queries == rq + !procfd && fd_queries == fq + procfd && stamps == ts + (!procfd && where == 6));
    assert(btrfs_ops.open_enter(NULL) == -EBUSY && btrfs_sync(NULL) == -EBUSY);
    assert(btrfs_read(v, 0, bytes, sizeof(bytes)) == -EBUSY && btrfs_write(v, 0, bytes, sizeof(bytes)) == -EBUSY && btrfs_truncate(v, 0) == -EBUSY);
    struct aurafs_snapshot candidate, untouched, original = pin;
    memset(&candidate, 0x6c, sizeof(candidate)); untouched = candidate;
    assert(aurafs_snapshot_create(&candidate) == -EBUSY && aurafs_snapshot_read(&pin, "stat-live", 0, bytes, sizeof(bytes)) == -EBUSY && aurafs_snapshot_release(&pin) == -EBUSY);
    assert(!memcmp(bytes, saved, sizeof(bytes)) && !memcmp(&candidate, &untouched, sizeof(candidate)) && !memcmp(&pin, &original, sizeof(pin)));
    remount_fingerprint(&b); bc_get_stats(&ah, &am);
    assert(!memcmp(&a, &b, sizeof(a)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && writes == format_write_count && flushes == flush_calls);
    pthread_mutex_lock(&lock); go = 1; pthread_cond_broadcast(&cond); pthread_mutex_unlock(&lock);
    assert(!pthread_join(t, NULL) && !aurafs_open_admission.state);
    assert(result == (int)n); check_bytes(target, n);
    assert(stamps == ts + !procfd && link_node.atime == (uint64_t)(procfd ? 111 : 777));
    seam = -1;
    assert(vfs_readlink(request, link_output, request_size) == (int)n && !aurafs_open_admission.state);
    assert(aurafs_snapshot_release(&pin) == 0 && btrfs_sync(NULL) == 0); pauses++;
}
static int enters, leaves, held;
static int fake_enter(void *p) { (void)p; enters++; held++; return 0; }
static void fake_leave(void *p) { (void)p; leaves++; held--; }
static void errors_and_compat(void) {
    seam = -1; const struct vfs_ops fake = { .open_enter = fake_enter, .open_leave = fake_leave };
    mounts(&fake); char buf[64], saved[64]; memset(buf, 0xa5, sizeof(buf)); memcpy(saved, buf, sizeof(buf));
    unsigned rq = registry_queries, fq = fd_queries, ts = stamps;
    assert(vfs_readlink(NULL, buf, 0) == -EFAULT && vfs_readlink("/x", NULL, 1) == -EFAULT && vfs_readlink("/x", buf, 0) == -EINVAL);
    assert(!enters && registry_queries == rq && fd_queries == fq);
    assert(vfs_readlink("/missing", buf, sizeof(buf)) == -EINVAL && enters == 1 && leaves == 1 && !held);
    assert(!memcmp(buf, saved, sizeof(buf)) && stamps == ts);
    const char *invalid[] = { "/proc/self/fd/", "/proc/self/fd/-1", "/proc/self/fd/7x", "/proc/self/fd/64", "/proc/self/fd/99999999999999999999999999" };
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(invalid[0]); i++) {
        fq = fd_queries; rq = registry_queries;
        assert(vfs_readlink(invalid[i], buf, sizeof(buf)) == -EINVAL && !held && enters == leaves);
        assert(fd_queries == fq && registry_queries == rq + 1 && !memcmp(buf, saved, sizeof(buf)));
    }
    assert(vfs_readlink("/proc/self/fd/8", buf, sizeof(buf)) == -EINVAL && last_fd == 8 && !held);
    fd_name = NULL; assert(vfs_readlink("/proc/self/fd/7", buf, sizeof(buf)) == -EINVAL && !held);
    fd_name = ""; assert(vfs_readlink("/proc/self/fd/7", buf, sizeof(buf)) == -EINVAL && !held);
    fd_name = "/data/readlink-file";
    assert(vfs_readlink("/proc/self/fd/0007", buf, 1) == 1 && last_fd == 7 && buf[0] == '/' && (unsigned char)buf[1] == 0xa5 && stamps == ts);
    memset(buf, 0xa5, sizeof(buf)); size_t n = strlen(symlinks[0].target);
    assert(vfs_readlink("/tmp/readlink-link", buf, n) == (int)n && !memcmp(buf, symlinks[0].target, n) && (unsigned char)buf[n] == 0xa5 && stamps == ts + 1 && !held);
    /* Unlike a C string API, exactly n bytes copied, no trailing NUL. */
    struct vfs_ops bad = { .open_enter = fake_enter };
    mounts(&fake); table[2].in_use = 1; table[2].ops = &bad;
    rq = registry_queries; fq = fd_queries; ts = stamps; int e = enters, l = leaves;
    memset(buf, 0xa5, sizeof(buf));
    assert(vfs_readlink("/tmp/readlink-link", buf, sizeof(buf)) == -EINVAL && !held && enters == e+1 && leaves == l+1);
    assert(registry_queries == rq && fd_queries == fq && stamps == ts && !memcmp(buf, saved, sizeof(buf)));
    assert(vfs_readlink(NULL, buf, 1) == -EFAULT && vfs_readlink("/x", buf, 0) == -EINVAL);
    mounts(NULL); assert(vfs_readlink("/tmp/readlink-link", buf, 1) == 1 && !held);
}
int main(void) {
    const struct blkdev_ops ops = { .read = rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-readlink", &ops, NULL, 512) == 0);
    strcpy(symlinks[0].target, "/data/readlink-file"); symlinks[0].vn = &link_node;
    for (int dual = 0; dual < 2; dual++) {
        format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0); mounts(&btrfs_ops);
        struct vnode *v = btrfs_create(NULL, "stat-live"); assert(v && btrfs_write(v, 0, "ABC", 3) == 3 && btrfs_sync(NULL) == 0);
        for (int pinned = 0; pinned < 2; pinned++) {
            const int registry_seams[] = {3,1,2,5,6}, fd_seams[] = {4,1,2};
            for (unsigned i = 0; i < 5; i++) run_pause(v, 0, registry_seams[i], pinned);
            for (unsigned i = 0; i < 3; i++) run_pause(v, 1, fd_seams[i], pinned);
        }
        assert(btrfs_init(0) == 0); v = btrfs_lookup(NULL, "stat-live"); assert(v && btrfs_ops.stat(v, &output) == 0);
    }
    errors_and_compat();
    printf("AuraFS M6al: PASS (%u exact readlink pauses; legacy/v2 registry/proc-fd lookup, pre/post copy+timestamp, no-owner remount refusal, busy zero IO, validation/short-copy/error unwind)\n", pauses);
    return 0;
}
