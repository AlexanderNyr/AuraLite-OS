/* M6ae: real driver/cache with deterministic CACHE API faults, not claimed
 * backend device/persistence faults. Every injected truncate call must refuse
 * publication; orphan private blocks and consumed cursor are permitted. */
#define fs_read_block tail_fs_read_block
#define fs_write_block tail_fs_write_block
#define main historical_main
#include "test_aurafs_m6.c"
#undef main
#undef fs_read_block
#undef fs_write_block
int fs_read_block(int, uint64_t, uint32_t, void *);
int fs_write_block(int, uint64_t, uint32_t, const void *);
static unsigned read_calls, write_calls, fail_read_at, fail_write_at;
int tail_fs_read_block(int dev, uint64_t lba, uint32_t n, void *out) {
    if (++read_calls == fail_read_at) return -EIO;
    return fs_read_block(dev, lba, n, out);
}
int tail_fs_write_block(int dev, uint64_t lba, uint32_t n, const void *in) {
    if (++write_calls == fail_write_at) return -EIO;
    return fs_write_block(dev, lba, n, in);
}
#define TAIL_LEN (3 * DATA_PAYLOAD + 31)
static uint8_t pattern[TAIL_LEN], bytes[TAIL_LEN + DATA_PAYLOAD];
static unsigned cases, fault_cases;
static struct vnode *fresh(int dual) {
    fail_read_at = fail_write_at = 0; audit_oom = 0;
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
    struct vnode *v = btrfs_create(NULL, "tail"); assert(v); return v;
}
static void assert_payload(struct vnode *v, uint64_t keep, uint64_t length) {
    assert(length <= sizeof(bytes)); memset(bytes, 0x5a, sizeof(bytes));
    assert(btrfs_read(v, 0, bytes, sizeof(bytes)) == (int64_t)length);
    assert(!memcmp(bytes, pattern, (size_t)keep));
    for (uint64_t i = keep; i < length; i++) assert(bytes[i] == 0);
}
static void snapshots(int dual, uint64_t cutoff) {
    struct vnode *v = fresh(dual);
    assert(btrfs_write(v, 0, pattern, TAIL_LEN) == TAIL_LEN && btrfs_sync(NULL) == 0);
    struct aurafs_snapshot old, cut;
    assert(aurafs_snapshot_create(&old) == 0);
    uint64_t original_data = extent_get(v->inode_id, (cutoff / DATA_PAYLOAD) * DATA_PAYLOAD);
    assert(btrfs_truncate(v, cutoff) == 0); assert_payload(v, cutoff, cutoff);
    if (cutoff % DATA_PAYLOAD && original_data)
        assert(extent_get(v->inode_id, (cutoff / DATA_PAYLOAD) * DATA_PAYLOAD) != original_data);
    assert(aurafs_snapshot_create(&cut) == 0);
    assert(btrfs_truncate(v, TAIL_LEN + 23) == 0); assert_payload(v, cutoff, TAIL_LEN + 23);
    assert(aurafs_snapshot_read(&old, "tail", 0, bytes, sizeof(bytes)) == TAIL_LEN && !memcmp(bytes, pattern, TAIL_LEN));
    assert(aurafs_snapshot_read(&cut, "tail", 0, bytes, sizeof(bytes)) == (int64_t)cutoff && !memcmp(bytes, pattern, (size_t)cutoff));
    assert(aurafs_snapshot_release(&old) == 0 && aurafs_snapshot_release(&cut) == 0);
    assert(btrfs_sync(NULL) == 0 && btrfs_init(0) == 0);
    v = btrfs_lookup(NULL, "tail"); assert(v); assert_payload(v, cutoff, TAIL_LEN + 23);
    /* Same-sized truncate remains valid; later partial write cannot resurrect
     * bytes in the gap between shrink boundary and its new write offset. */
    assert(btrfs_truncate(v, cutoff) == 0 && btrfs_truncate(v, cutoff) == 0);
    uint8_t mark = 0xee;
    assert(btrfs_write(v, cutoff + 17, &mark, 1) == 1);
    assert(btrfs_read(v, 0, bytes, sizeof(bytes)) == (int64_t)cutoff + 18);
    assert(!memcmp(bytes, pattern, (size_t)cutoff));
    for (uint64_t i = cutoff; i < cutoff + 17; i++) assert(!bytes[i]);
    assert(bytes[cutoff + 17] == mark); cases++;
}
static void sparse_and_inherited(int dual) {
    struct vnode *v = fresh(dual);
    assert(btrfs_write(v, 2 * DATA_PAYLOAD, pattern, 19) == 19);
    uint64_t end = bm.next_free_block;
    assert(btrfs_truncate(v, 3) == 0 && btrfs_truncate(v, TAIL_LEN) == 0);
    assert_payload(v, 0, TAIL_LEN); assert(bm.next_free_block > end);
    v = fresh(dual); assert(btrfs_write(v, 0, "AFTER", 5) == 5);
    /* Seed exact pre-fix state: inode says 2, shared data still says AFTER. */
    uint8_t rec[INODE_REC_SIZE]; assert(inode_get(v->inode_id, rec) == 0);
    w64(rec + 24, 2); assert(inode_update(v->inode_id, rec) == 0);
    v->size = 2; ((struct btrfs_vinfo *)v->fs_data)->size = 2;
    assert(btrfs_truncate(v, 5) == 0 && btrfs_read(v, 0, bytes, 5) == 5);
    assert(!memcmp(bytes, "AF\0\0\0", 5)); cases++;
}
static unsigned inject_case(int dual, int mode, unsigned nth) {
    struct vnode *v = fresh(dual);
    assert(btrfs_write(v, 0, pattern, TAIL_LEN) == TAIL_LEN && btrfs_sync(NULL) == 0);
    struct aurafs_snapshot old; assert(aurafs_snapshot_create(&old) == 0);
    uint64_t root = bm.tree_root_lba, end = bm.next_free_block;
    read_calls = write_calls = 0;
    if (mode == 0) fail_read_at = nth;
    if (mode == 1) fail_write_at = nth;
    if (mode == 2) audit_oom = 1;
    if (mode == 3) bm.max_block = end; /* deterministic allocation exhaustion */
    int rc = btrfs_truncate(v, 2);
    unsigned observed = mode == 0 ? read_calls : write_calls;
    fail_read_at = fail_write_at = 0; audit_oom = 0; bm.max_block = DISK_SIZE;
    assert(!aurafs_open_admission.state);
    if (nth || mode >= 2) {
        assert(rc < 0 && bm.tree_root_lba == root && v->size == TAIL_LEN && ((struct btrfs_vinfo *)v->fs_data)->size == TAIL_LEN);
        assert_payload(v, TAIL_LEN, TAIL_LEN);
        assert(bm.next_free_block >= end); fault_cases++;
    } else assert(rc == 0);
    assert(aurafs_snapshot_read(&old, "tail", 0, bytes, sizeof(bytes)) == TAIL_LEN && !memcmp(bytes, pattern, TAIL_LEN));
    assert(aurafs_snapshot_release(&old) == 0);
    assert(btrfs_truncate(v, 2) == 0 && btrfs_truncate(v, TAIL_LEN) == 0);
    assert_payload(v, 2, TAIL_LEN);
    return observed;
}
static void multilayer(int dual) {
    struct vnode *v = fresh(dual);
    /* 150 extent records force multiple leaves, traversal and remove paths. */
    for (unsigned i = 0; i < 150; i++) assert(btrfs_write(v, (uint64_t)i * DATA_PAYLOAD, pattern, 1) == 1);
    assert(btrfs_truncate(v, 1) == 0 && btrfs_truncate(v, 150ull * DATA_PAYLOAD) == 0);
    for (unsigned i = 0; i < 150; i++) {
        assert(btrfs_read(v, (uint64_t)i * DATA_PAYLOAD, bytes, DATA_PAYLOAD) == DATA_PAYLOAD);
        for (unsigned j = 0; j < DATA_PAYLOAD; j++) assert(bytes[j] == (i == 0 && j == 0 ? pattern[0] : 0));
    }
    assert(btrfs_sync(NULL) == 0); cases++;
}
static void late_tree_read_error(int dual) {
    struct vnode *v = fresh(dual);
    for (unsigned i = 0; i < 150; i++) assert(btrfs_write(v, (uint64_t)i * DATA_PAYLOAD, pattern, 1) == 1);
    assert(btrfs_sync(NULL) == 0);
    uint64_t root = bm.tree_root_lba, end = bm.next_free_block;
    assert(blk_read(root, bscratch) == 0 && blk_type_hdr(bscratch) == BT_ROOT);
    int n = root_nptrs(bscratch); assert(n > 1);
    uint64_t o, off, child; uint32_t t;
    root_get(bscratch, n - 1, &o, &t, &off, &child);
    bc_init(); guard_fail_root = child;
    assert(btrfs_truncate(v, 1) < 0 && !aurafs_open_admission.state);
    guard_fail_root = 0;
    assert(bm.tree_root_lba == root && bm.next_free_block > end && v->size == 149ull * DATA_PAYLOAD + 1);
    /* Retry from unchanged live tree, despite orphan private edit writes. */
    assert(btrfs_truncate(v, 1) == 0 && btrfs_truncate(v, 5) == 0);
    assert(btrfs_read(v, 0, bytes, 5) == 5 && bytes[0] == pattern[0]);
    for (int j = 1; j < 5; j++) assert(!bytes[j]);
    fault_cases++;
}

#ifndef AURAFS_TAIL_FIXTURE_ONLY
int main(void) {
    const struct blkdev_ops ops = { .read = rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-truncate-tail", &ops, NULL, 512) == 0);
    for (size_t i = 0; i < TAIL_LEN; i++) pattern[i] = (uint8_t)(i % 251 + 1);
    const uint64_t cutoffs[] = {0, 1, DATA_PAYLOAD - 1, DATA_PAYLOAD, DATA_PAYLOAD + 1, TAIL_LEN - 1};
    for (int dual = 0; dual < 2; dual++) {
        for (unsigned i = 0; i < sizeof(cutoffs) / sizeof(cutoffs[0]); i++) snapshots(dual, cutoffs[i]);
        sparse_and_inherited(dual); multilayer(dual); late_tree_read_error(dual);
        for (int mode = 0; mode < 2; mode++) {
            unsigned total = inject_case(dual, mode, 0); assert(total > 0 && total < 500);
            for (unsigned nth = 1; nth <= total; nth++) inject_case(dual, mode, nth);
            printf("M6ae fault sweep dual=%d mode=%s calls=%u PASS\n", dual, mode ? "cache-write" : "cache-read", total);
        }
        inject_case(dual, 2, 0); inject_case(dual, 3, 0);
    }
    printf("AuraFS M6ae: PASS (%u shapes, %u injected failures; legacy/v2 CoW tail zeros, old/cut snapshots, sparse/aligned/multileaf/remount, no live publication on checked errors)\n", cases, fault_cases);
    return 0;
}

#endif
