/* M6x: actual audit paused before root collection and during traversal.
 * Host pthread interleaving only, not kernel-SMP/all-operation exclusion. */
#define main aurafs_historical_main
#include "test_aurafs_m6.c"
#undef main
#include <pthread.h>
#include <time.h>

static pthread_mutex_t pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cond = PTHREAD_COND_INITIALIZER;
static uint64_t pause_lba;
static int armed, paused, resume_io, inject_read_error;
static int pausing_rd(void *ctx, uint64_t lba, uint32_t n, void *buf) {
    int rc = rd(ctx, lba, n, buf);
    pthread_mutex_lock(&pause_lock);
    if (armed && lba == pause_lba) {
        armed = 0; paused = 1; pthread_cond_broadcast(&pause_cond);
        while (!resume_io) pthread_cond_wait(&pause_cond, &pause_lock);
        if (inject_read_error) rc = -EIO;
    }
    pthread_mutex_unlock(&pause_lock);
    return rc;
}
static void busy_audit(void) {
    struct aurafs_reachability report, saved;
    memset(&report, 0xa5, sizeof(report)); saved = report;
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads, probes = capacity_probes;
    int attempts = format_write_count, barriers = flush_calls;
    uint64_t hits, misses, ah, am; bc_get_stats(&hits, &misses);
    uint32_t gate = __atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED);
    assert(aurafs_reachability_audit(&report) == -EBUSY);
    assert(aurafs_reachability_audit(NULL) == -EBUSY);
    assert(!memcmp(&report, &saved, sizeof(report)));
    remount_fingerprint(&after); bc_get_stats(&ah, &am);
    assert(!memcmp(&before, &after, sizeof(before)));
    assert(reads == all_backend_reads && probes == capacity_probes);
    assert(attempts == format_write_count && barriers == flush_calls && hits == ah && misses == am);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_RELAXED) == gate);
}
static int same_report(const struct aurafs_reachability *a, const struct aurafs_reachability *b) {
    return a->allocated_blocks == b->allocated_blocks && a->metadata_blocks == b->metadata_blocks &&
           a->data_blocks == b->data_blocks && a->unreferenced_blocks == b->unreferenced_blocks && a->roots == b->roots;
}
static struct aurafs_reachability output, expected;
static int audit_rc;
static void *auditing(void *unused) {
    (void)unused; audit_rc = aurafs_reachability_audit(&output); return NULL;
}
static void run_paused(struct aurafs_snapshot *pin, int traversal, int fail) {
    assert(aurafs_reachability_audit(&expected) == 0 && !aurafs_open_admission.state);
    bc_init(); /* Fixture already sync'd. Never erase dirty blocks. */
    memset(&output, 0x6c, sizeof(output));
    struct aurafs_reachability old_output = output;
    pause_lba = (traversal ? bm.tree_root_lba : bm.active_super) / 512;
    armed = 1; paused = resume_io = 0; inject_read_error = fail;
    pthread_t thread; assert(!pthread_create(&thread, NULL, auditing, NULL));
    pthread_mutex_lock(&pause_lock);
    struct timespec deadline; assert(timespec_get(&deadline, TIME_UTC) == TIME_UTC); deadline.tv_sec += 30;
    while (!paused) assert(!pthread_cond_timedwait(&pause_cond, &pause_lock, &deadline));
    pthread_mutex_unlock(&pause_lock);
    assert(__atomic_load_n(&aurafs_open_admission.state, __ATOMIC_ACQUIRE) == AURAFS_ADMISSION_WRITER);
    assert(!memcmp(&output, &old_output, sizeof(output))); /* success-only publication */
    busy_audit(); remount_must_be_busy(0); remount_must_be_busy(-1);
    assert(btrfs_ops.open_enter(NULL) == -EBUSY);
    const struct aurafs_snapshot original = *pin;
    struct aurafs_snapshot alias = *pin, candidate, saved;
    memset(&candidate, 0x5a, sizeof(candidate)); saved = candidate;
    char bytes[4] = {1, 2, 3, 4};
    struct remount_fingerprint before, after; remount_fingerprint(&before);
    unsigned reads = all_backend_reads; int writes_before = format_write_count;
    assert(aurafs_snapshot_create(&candidate) == -EBUSY);
    assert(aurafs_snapshot_roots(&candidate, 1) == -EBUSY);
    assert(aurafs_snapshot_read(pin, "audit-live", 0, bytes, sizeof(bytes)) == -EBUSY);
    assert(aurafs_snapshot_release(pin) == -EBUSY && aurafs_snapshot_release(&alias) == -EBUSY);
    assert(!memcmp(pin, &original, sizeof(original)) && !memcmp(&alias, &original, sizeof(original)));
    assert(!memcmp(&candidate, &saved, sizeof(saved)) && bytes[0] == 1 && bytes[3] == 4);
    remount_fingerprint(&after); assert(!memcmp(&before, &after, sizeof(before)));
    assert(reads == all_backend_reads && writes_before == format_write_count);
    pthread_mutex_lock(&pause_lock); resume_io = 1; pthread_cond_broadcast(&pause_cond); pthread_mutex_unlock(&pause_lock);
    assert(!pthread_join(thread, NULL) && !aurafs_open_admission.state);
    if (fail) assert(audit_rc < 0 && !memcmp(&output, &old_output, sizeof(output)));
    else assert(audit_rc == 0 && same_report(&output, &expected));
    assert(aurafs_reachability_audit(&output) == 0 && same_report(&output, &expected));
}
static void test_api(int dual) {
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
    struct vnode *v = btrfs_create(NULL, "audit-live");
    assert(v && btrfs_write(v, 0, "OLD!", 4) == 4);
    struct aurafs_snapshot pin; assert(aurafs_snapshot_create(&pin) == 0);
    assert(btrfs_write(v, 0, "NEW!", 4) == 4 && btrfs_sync(NULL) == 0);
    assert(btrfs_ops.open_enter(NULL) == 0); busy_audit(); btrfs_ops.open_leave(NULL);
    assert(!aurafs_admission_exclusive(&aurafs_open_admission)); busy_audit();
    assert(!aurafs_admission_end_exclusive(&aurafs_open_admission));
    for (int traversal = 0; traversal < 2; traversal++)
        for (int fail = 0; fail < 2; fail++) run_paused(&pin, traversal, fail);
    assert(aurafs_snapshot_release(&pin) == 0);
    assert(aurafs_snapshot_roots(NULL, 0) == 0);
    /* Audit must itself protect remount even with NO persistent owners. */
    run_paused(&pin, 1, 0);
    struct aurafs_reachability saved = output;
    audit_oom = 1; assert(aurafs_reachability_audit(&output) < 0 && !aurafs_open_admission.state); audit_oom = 0;
    assert(!memcmp(&output, &saved, sizeof(saved)));
    assert(aurafs_reachability_audit(NULL) < 0 && !aurafs_open_admission.state);
    bm.mounted = 0; assert(aurafs_reachability_audit(&output) < 0 && !aurafs_open_admission.state); bm.mounted = 1;
    int overflow = aurafs_checkpoint_overflow;
    aurafs_checkpoint_overflow = 1; assert(aurafs_reachability_audit(&output) < 0 && !aurafs_open_admission.state);
    aurafs_checkpoint_overflow = overflow;
    assert(!memcmp(&output, &saved, sizeof(saved)));
    assert(aurafs_reachability_audit(&output) == 0 && !aurafs_open_admission.state);
    uint64_t epoch = aurafs_mount_epoch;
    assert(btrfs_init(0) == 0 && aurafs_mount_epoch == epoch + 1);
}
int main(void) {
    const struct blkdev_ops ops = { .read = pausing_rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-audit-gate", &ops, NULL, 512) == 0);
    test_api(0); test_api(1);
    puts("AuraFS M6x: PASS (legacy/v2 actual audit paused before root collection and during traversal, zero-owner remount exclusion, open/snapshot/audit refusal, report preservation, IO/OOM/error unwind and quiet remount)");
    return 0;
}
