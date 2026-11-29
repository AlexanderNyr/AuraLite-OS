/* M6w: real snapshot API and backend-paused read. Host pthread scheduling,
 * not a proof of kernel scheduler/SMP or all-driver-operation concurrency. */
#define main aurafs_historical_main
#include "test_aurafs_m6.c"
#undef main
#include <pthread.h>
#include <time.h>

static pthread_mutex_t pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cond = PTHREAD_COND_INITIALIZER;
static int armed, paused, resume_read, fail_paused_read;
static int pausing_rd(void *ctx, uint64_t lba, uint32_t n, void *buf) {
    int rc = rd(ctx, lba, n, buf);
    pthread_mutex_lock(&pause_lock);
    if (armed) {
        armed = 0; paused = 1; pthread_cond_broadcast(&pause_cond);
        while (!resume_read) pthread_cond_wait(&pause_cond, &pause_lock);
        if (fail_paused_read) rc = -EIO;
    }
    pthread_mutex_unlock(&pause_lock);
    return rc;
}
static void assert_busy_apis(struct aurafs_snapshot *pin) {
    struct aurafs_snapshot copy = *pin, original = *pin, candidate, old_candidate, roots[32], old_roots[32];
    memset(&candidate, 0xa5, sizeof(candidate)); old_candidate = candidate;
    memset(roots, 0x5a, sizeof(roots)); memcpy(old_roots, roots, sizeof(roots));
    char bytes[16], old_bytes[16]; memset(bytes, 0x3c, sizeof(bytes)); memcpy(old_bytes, bytes, sizeof(bytes));
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    uint32_t state = __atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED);
    assert(aurafs_snapshot_create(&candidate) == -EBUSY);
    assert(aurafs_snapshot_roots(roots, 32) == -EBUSY);
    assert(aurafs_snapshot_roots(NULL, 0) == -EBUSY);
    assert(aurafs_snapshot_read(pin, "snapshot-live", 0, bytes, sizeof(bytes)) == -EBUSY);
    assert(aurafs_snapshot_release(pin) == -EBUSY);
    assert(aurafs_snapshot_release(&copy) == -EBUSY);
    /* Admission refusal precedes even validation/null/stale no-op cases. */
    assert(aurafs_snapshot_create(NULL) == -EBUSY);
    assert(aurafs_snapshot_read(NULL, NULL, 0, NULL, 0) == -EBUSY);
    assert(aurafs_snapshot_release(NULL) == -EBUSY);
    assert(!memcmp(pin, &original, sizeof(original)) && !memcmp(&copy, &original, sizeof(original)));
    assert(!memcmp(&candidate, &old_candidate, sizeof(candidate)));
    assert(!memcmp(roots, old_roots, sizeof(roots)) && !memcmp(bytes, old_bytes, sizeof(bytes)));
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)));
    assert(reads == all_backend_reads && probes == capacity_probes);
    assert(attempts == format_write_count && barriers == flush_calls && hits == ah && misses == am);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED) == state);
}
static struct aurafs_snapshot reading;
static char result[16];
static int64_t read_rc;
static void *reader(void *unused) {
    (void)unused;
    read_rc = aurafs_snapshot_read(&reading, "snapshot-live", 0, result, sizeof(result));
    return NULL;
}
static void test_read_interleaving(int fail) {
    /* Flush before dropping cache; never erase dirty blocks in the fixture. */
    assert(btrfs_sync(NULL) == 0); bc_init();
    armed = 1; paused = resume_read = 0; fail_paused_read = fail;
    pthread_t thread; assert(!pthread_create(&thread, NULL, reader, NULL));
    pthread_mutex_lock(&pause_lock);
    struct timespec deadline; assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC);
    deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&pause_cond, &pause_lock, &deadline));
    pthread_mutex_unlock(&pause_lock);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_ACQUIRE) == AURAFS_ADMISSION_WRITER);
    /* Actual read is inside the backend. Neither alias release nor a new
     * snapshot, open handoff or init may enter while it owns admission. */
    assert_busy_apis(&reading);
    assert(btrfs_ops.open_enter(NULL) == -EBUSY);
    remount_must_be_busy(0); remount_must_be_busy(-1);
    pthread_mutex_lock(&pause_lock); resume_read = 1; pthread_cond_broadcast(&pause_cond); pthread_mutex_unlock(&pause_lock);
    assert(!pthread_join(thread, NULL));
    assert(!aurafs_open_admission.state);
    if (fail) assert(read_rc < 0); else assert(read_rc == 4 && !memcmp(result, "OLD!", 4));
    assert(aurafs_snapshot_roots(NULL, 0) == 1);
    assert(aurafs_snapshot_read(&reading, "snapshot-live", 0, result, sizeof(result)) == 4 && !memcmp(result, "OLD!", 4));
}
static void test_api(int dual) {
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
    struct vnode *v = btrfs_create(NULL, "snapshot-live");
    assert(v && btrfs_write(v, 0, "OLD!", 4) == 4);
    assert(aurafs_snapshot_create(&reading) == 0 && !aurafs_open_admission.state);
    assert(btrfs_write(v, 0, "NEW!", 4) == 4);
    assert(btrfs_ops.open_enter(NULL) == 0); assert_busy_apis(&reading); btrfs_ops.open_leave(NULL);
    assert(!aurafs_admission_exclusive(&aurafs_open_admission)); assert_busy_apis(&reading);
    assert(!aurafs_admission_end_exclusive(&aurafs_open_admission));
    test_read_interleaving(0); test_read_interleaving(1);
    /* Validation, empty/EOF, no-output errors and idempotent release must
     * release exclusive admission too, not just successful reads. */
    assert(aurafs_snapshot_create(&reading) < 0 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_create(NULL) < 0 && !aurafs_open_admission.state);
    struct aurafs_snapshot out, saved; memset(&out, 0x42, sizeof(out)); saved = out;
    assert(aurafs_snapshot_roots(&out, 0) < 0 && !memcmp(&out, &saved, sizeof(out)) && !aurafs_open_admission.state);
    assert(aurafs_snapshot_read(&reading, "absent", 0, result, sizeof(result)) < 0 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_read(NULL, "snapshot-live", 0, result, sizeof(result)) < 0 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_read(&reading, "snapshot-live", 99, result, sizeof(result)) == 0 && !aurafs_open_admission.state);
    struct aurafs_snapshot alias = reading;
    assert(aurafs_snapshot_release(&alias) == 0 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_roots(NULL, 0) == 0);
    assert(aurafs_snapshot_read(&reading, "snapshot-live", 0, result, sizeof(result)) < 0 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_release(&reading) == 0 && aurafs_snapshot_release(NULL) == 0 && !aurafs_open_admission.state);
    uint64_t epoch = aurafs_mount_epoch;
    assert(btrfs_init(0) == 0 && aurafs_mount_epoch == epoch + 1 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_create(&out) == 0 && aurafs_snapshot_release(&out) == 0);
    bm.mounted = 0;
    assert(aurafs_snapshot_create(&out) < 0 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_roots(&out, 1) < 0 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_read(&out, "snapshot-live", 0, result, sizeof(result)) < 0 && !aurafs_open_admission.state);
    assert(aurafs_snapshot_release(&out) == 0 && !aurafs_open_admission.state);
    assert(btrfs_init(0) == 0);
}
int main(void) {
    const struct blkdev_ops ops = { .read = pausing_rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-snapshot-gate", &ops, NULL, 512) == 0);
    test_api(0); test_api(1);
    puts("AuraFS M6w: PASS (legacy/v2 real snapshot read paused in backend, read-error unwind, busy create/read/roots/release preserves tokens+registry+cache with zero IO, open/init refusal, alias/final release and quiet remount)");
    return 0;
}
