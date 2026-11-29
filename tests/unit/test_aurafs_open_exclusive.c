/* M6ab: exact VFS guard + actual driver create/truncate, modeled OFD body.
 * Host pthread scheduling, NOT actual kernel open/SMP/permission execution. */
#define main aurafs_historical_main
#include "test_aurafs_m6.c"
#undef main
#include "kernel/fs/vfs_open_guard.h"
#include <pthread.h>
#include <time.h>
static struct vfs_mount table[VFS_MAX_MOUNTS];
int vfsm_slots(void) { return VFS_MAX_MOUNTS; }
const struct vfs_mount *vfsm_get(int i) {
    return i >= 0 && i < VFS_MAX_MOUNTS && table[i].in_use ? &table[i] : NULL;
}
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int paused, go, truncate_mode, competitor_calls;
static struct vnode *opened;
static int competitor(const char *p, int f, int m) {
    (void)p; (void)f; (void)m; competitor_calls++; return 123;
}
static int opening_body(const char *p, int f, int m, const struct vfs_open_guard *guard) {
    (void)f; (void)m;
    opened = btrfs_lookup(NULL, p);
    if (truncate_mode) assert(opened && vfs_open_truncate_admitted(guard, opened, 0) == 0);
    else { assert(!opened); opened = btrfs_create(NULL, p); assert(opened); }
    assert(btrfs_settimes(opened, 111, 222) == 0 && !opened->vfs_refs);
    pthread_mutex_lock(&lock); paused = 1; pthread_cond_broadcast(&cond);
    while (!go) pthread_cond_wait(&cond, &lock);
    pthread_mutex_unlock(&lock);
    /* Same raw callbacks as relevant VFS-open stages, no nested public .read/
     * .write/.sync. Actual VFS permissions/OFD allocator are not linked here. */
    assert(vfs_open_with_guard("nested", 0, 0, competitor) == -EBUSY);
    __atomic_add_fetch(&opened->vfs_refs, 1, __ATOMIC_SEQ_CST);
    return 7;
}
static void *opening(void *unused) {
    (void)unused; assert(vfs_open_with_guard_context("ab-open", 0, 0, opening_body) == 7); return NULL;
}
static void test_open(int dual, int truncating) {
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
    if (truncating) {
        struct vnode *v = btrfs_create(NULL, "ab-open");
        assert(v && btrfs_write(v, 0, "LIVE", 4) == 4 && btrfs_sync(NULL) == 0);
    }
    memset(table, 0, sizeof(table)); table[0].in_use = 1; table[0].ops = &btrfs_ops;
    table[1] = table[0]; /* exact pair deduplicates, not recursive acquisition */
    paused = go = competitor_calls = 0; truncate_mode = truncating;
    pthread_t thread; assert(!pthread_create(&thread, NULL, opening, NULL));
    pthread_mutex_lock(&lock);
    struct timespec deadline; assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&cond, &lock, &deadline));
    pthread_mutex_unlock(&lock);
    assert(opened && !opened->vfs_refs && opened->size == 0);
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    /* Check second-open exclusion BEFORE inspecting gate encoding. A shared
     * reader regression must fail this behavioral assertion, not just a bit. */
    assert(vfs_open_with_guard("ab-open", 0, 0, competitor) == -EBUSY && competitor_calls == 0);
    assert(vfs_open_with_guard("/unrelated/path", 0, 0, competitor) == -EBUSY);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED) == AURAFS_ADMISSION_WRITER);
    assert(btrfs_ops.open_enter(NULL) == -EBUSY && btrfs_init(0) == -EBUSY);
    char bytes[4] = {1, 2, 3, 4};
    assert(btrfs_ops.read(opened, 0, bytes, 4) == -EBUSY);
    assert(btrfs_ops.write(opened, 0, bytes, 4) == -EBUSY && btrfs_ops.sync(NULL) == -EBUSY);
    struct aurafs_snapshot token, saved; memset(&token, 0x5a, sizeof(token)); saved = token;
    assert(aurafs_snapshot_create(&token) == -EBUSY && aurafs_snapshot_roots(&token, 1) == -EBUSY);
    assert(aurafs_snapshot_read(&token, "ab-open", 0, bytes, 4) == -EBUSY && aurafs_snapshot_release(&token) == -EBUSY);
    assert(!memcmp(&token, &saved, sizeof(token)) && bytes[0] == 1 && bytes[3] == 4);
    struct aurafs_reachability report, old_report; memset(&report, 0xa5, sizeof(report)); memcpy(&old_report, &report, sizeof(report));
    assert(aurafs_reachability_audit(&report) == -EBUSY && !memcmp(&report, &old_report, sizeof(report)));
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)) && hits == ah && misses == am);
    assert(reads == all_backend_reads && probes == capacity_probes && attempts == format_write_count && barriers == flush_calls);
    pthread_mutex_lock(&lock); go = 1; pthread_cond_broadcast(&cond); pthread_mutex_unlock(&lock);
    assert(!pthread_join(thread, NULL) && !aurafs_open_admission.state && competitor_calls == 0);
    assert(opened->vfs_refs == 1); remount_must_be_busy(0);
    __atomic_sub_fetch(&opened->vfs_refs, 1, __ATOMIC_SEQ_CST);
    /* Failed second opener owns no lease. Ordinary retry can now run body. */
    assert(vfs_open_with_guard("retry", 0, 0, competitor) == 123 && competitor_calls == 1);
    assert(!aurafs_open_admission.state && btrfs_sync(NULL) == 0);
    uint64_t epoch = aurafs_mount_epoch;
    assert(btrfs_init(0) == 0 && aurafs_mount_epoch == epoch + 1);
    struct vnode *v = btrfs_lookup(NULL, "ab-open");
    assert(v && btrfs_read(v, 0, bytes, 4) == 0);
}
int main(void) {
    const struct blkdev_ops ops = { .read = rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-open-exclusive", &ops, NULL, 512) == 0);
    for (int dual = 0; dual < 2; dual++) for (int truncating = 0; truncating < 2; truncating++) test_open(dual, truncating);
    puts("AuraFS M6ab: PASS (legacy/v2 open create/truncate+settimes under exclusive lease, second/nested/unrelated open EBUSY before body with zero extra IO, modeled OFD handoff, retry and quiet remount)");
    return 0;
}
