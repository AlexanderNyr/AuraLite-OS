/* M6af: pre-fix hidden tails -> sparse WRITE without truncate.
 * Cache API fault shims inherited from ae; actual driver/cache/block device. */
#define AURAFS_TAIL_FIXTURE_ONLY
#include "test_aurafs_truncate_tail.c"
#define GAP_MAX (40 * DATA_PAYLOAD + 91)
static uint8_t gap_out[GAP_MAX], gap_input[GAP_MAX];
static unsigned shapes, failures;
static struct vnode *seed(int dual, uint64_t old_size, unsigned extents) {
    struct vnode *v = fresh(dual);
    for (unsigned i = 0; i < extents; i++)
        assert(btrfs_write(v, (uint64_t)i * DATA_PAYLOAD, pattern, DATA_PAYLOAD) == DATA_PAYLOAD);
    /* Model pre-fix inode-only shrink, not a public fixed truncate. Also
     * allow stale whole extents (old failed removals), not just partial tail. */
    uint8_t rec[INODE_REC_SIZE]; assert(inode_get(v->inode_id, rec) == 0);
    w64(rec + 24, old_size); assert(inode_update(v->inode_id, rec) == 0);
    v->size = old_size; ((struct btrfs_vinfo *)v->fs_data)->size = old_size;
    assert(btrfs_sync(NULL) == 0); return v;
}
static void verify_gap(struct vnode *v, uint64_t old_size, uint64_t pos, uint64_t n) {
    assert(pos + n <= sizeof(gap_out));
    assert(btrfs_read(v, 0, gap_out, sizeof(gap_out)) == (int64_t)(pos + n));
    for (uint64_t i = 0; i < old_size; i++) assert(gap_out[i] == pattern[i % DATA_PAYLOAD]);
    for (uint64_t i = old_size; i < pos; i++) assert(gap_out[i] == 0);
    assert(!memcmp(gap_out + pos, gap_input, (size_t)n));
}
static void shape(int dual, uint64_t old_size, uint64_t pos, unsigned n, unsigned extents) {
    struct vnode *v = seed(dual, old_size, extents);
    struct aurafs_snapshot cut; assert(aurafs_snapshot_create(&cut) == 0);
    uint64_t old_lba = extent_get(v->inode_id, old_size / DATA_PAYLOAD * DATA_PAYLOAD);
    assert(btrfs_write(v, pos, gap_input, n) == n); verify_gap(v, old_size, pos, n);
    if (old_size % DATA_PAYLOAD && old_lba)
        assert(extent_get(v->inode_id, old_size / DATA_PAYLOAD * DATA_PAYLOAD) != old_lba);
    /* Even bytes hidden by the snapshot's inode must remain physically OLD. */
    if (old_lba) {
        assert(blk_read(old_lba, bdatabuf) == 0);
        assert(!memcmp(bdatabuf + BTRFS_HDR_SIZE, pattern, DATA_PAYLOAD));
    }
    assert(aurafs_snapshot_read(&cut, "tail", 0, gap_out, sizeof(gap_out)) == (int64_t)old_size);
    for (uint64_t i = 0; i < old_size; i++) assert(gap_out[i] == pattern[i % DATA_PAYLOAD]);
    assert(aurafs_snapshot_release(&cut) == 0);
    assert(btrfs_sync(NULL) == 0 && btrfs_init(0) == 0);
    v = btrfs_lookup(NULL, "tail"); assert(v); verify_gap(v, old_size, pos, n); shapes++;
}
static unsigned inject(int dual, int mode, unsigned nth) {
    struct vnode *v = seed(dual, 2, 4);
    struct aurafs_snapshot cut; assert(aurafs_snapshot_create(&cut) == 0);
    uint64_t root = bm.tree_root_lba, end = bm.next_free_block;
    unsigned n = DATA_PAYLOAD + 7; uint64_t pos = 2 * DATA_PAYLOAD + 17;
    read_calls = write_calls = 0;
    if (mode == 0) fail_read_at = nth;
    if (mode == 1) fail_write_at = nth;
    if (mode == 2) audit_oom = 1;
    if (mode == 3) bm.max_block = end;
    int64_t rc = btrfs_write(v, pos, gap_input, n);
    unsigned observed = mode == 0 ? read_calls : write_calls;
    fail_read_at = fail_write_at = 0; audit_oom = 0; bm.max_block = DISK_SIZE;
    assert(!aurafs_open_admission.state);
    if (nth || mode >= 2) {
        assert(rc < 0 && bm.tree_root_lba == root && v->size == 2 && ((struct btrfs_vinfo *)v->fs_data)->size == 2);
        assert(btrfs_read(v, 0, gap_out, sizeof(gap_out)) == 2 && !memcmp(gap_out, pattern, 2));
        failures++;
    } else assert(rc == n);
    assert(aurafs_snapshot_read(&cut, "tail", 0, gap_out, sizeof(gap_out)) == 2 && !memcmp(gap_out, pattern, 2));
    assert(aurafs_snapshot_release(&cut) == 0);
    assert(btrfs_write(v, pos, gap_input, n) == n); verify_gap(v, 2, pos, n);
    return observed;
}
static void lookup_error(int dual) {
    /* pos<=EOF skips gap preparation. M6ag calibrates inode descent first:
     * a root+leaf inode read takes two calls, not the old assumed one. */
    struct vnode *v = seed(dual, DATA_PAYLOAD, 1);
    uint64_t root = bm.tree_root_lba;
    uint8_t rec[INODE_REC_SIZE]; read_calls = 0;
    assert(inode_get(v->inode_id, rec) == 0);
    unsigned inode_reads = read_calls;
    read_calls = 0; fail_read_at = inode_reads + 1;
    assert(btrfs_write(v, 3, gap_input, 1) < 0);
    fail_read_at = 0;
    assert(bm.tree_root_lba == root && v->size == DATA_PAYLOAD && !aurafs_open_admission.state);
    assert(btrfs_read(v, 0, gap_out, sizeof(gap_out)) == DATA_PAYLOAD && !memcmp(gap_out, pattern, DATA_PAYLOAD));
    failures++;
}
int main(void) {
    const struct blkdev_ops ops = { .read = rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-write-gap", &ops, NULL, 512) == 0);
    for (unsigned i = 0; i < TAIL_LEN; i++) pattern[i] = (uint8_t)(i % 251 + 1);
    for (unsigned i = 0; i < GAP_MAX; i++) gap_input[i] = (uint8_t)(i % 239 + 9);
    for (int dual = 0; dual < 2; dual++) {
        shape(dual, 2, 3, 1, 1); /* same block, one-byte gap */
        shape(dual, 2, DATA_PAYLOAD + 17, 7, 1); /* untouched EOF block */
        shape(dual, 2, 3 * DATA_PAYLOAD + 7, DATA_PAYLOAD + 5, 4); /* stale full extents too */
        shape(dual, DATA_PAYLOAD, 2 * DATA_PAYLOAD, 19, 3); /* aligned EOF */
        shape(dual, 0, DATA_PAYLOAD + 1, 5, 2); /* zero EOF */
        shape(dual, 2, 2 * DATA_PAYLOAD + 9, 33 * DATA_PAYLOAD + 7, 1); /* edit batches */
        shape(dual, 2 * DATA_PAYLOAD + 1, 3 * DATA_PAYLOAD + 5, 9, 3);
        for (int mode = 0; mode < 2; mode++) {
            unsigned count = inject(dual, mode, 0); assert(count > 0 && count < 500);
            for (unsigned nth = 1; nth <= count; nth++) inject(dual, mode, nth);
            printf("M6af fault sweep dual=%d mode=%s calls=%u PASS\n", dual, mode ? "cache-write" : "cache-read", count);
        }
        inject(dual, 2, 0); inject(dual, 3, 0); lookup_error(dual);
    }
    printf("AuraFS M6af: PASS (%u shapes, %u checked failures; legacy/v2 seeded stale tails, sparse-write zero gaps, untouched EOF block, private edits, snapshots/remount and error-not-hole lookup)\n", shapes, failures);
    return 0;
}
