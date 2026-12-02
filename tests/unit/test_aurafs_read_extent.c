/* M6ag: exact extent status in public live/snapshot read paths.
 * Reuse real driver/cache plus explicit ae cache-API fault seams. */
#define AURAFS_TAIL_FIXTURE_ONLY
#include "test_aurafs_truncate_tail.c"
static uint8_t live_expected[TAIL_LEN], snap_expected[TAIL_LEN];
static unsigned checked_failures, shapes;
static int64_t public_read(int snapshot, struct vnode *v, const struct aurafs_snapshot *pin,
                            uint64_t pos, void *out, uint64_t count) {
    return snapshot ? aurafs_snapshot_read(pin, "tail", pos, out, count) : btrfs_read(v, pos, out, count);
}
static void verify_sentinel(size_t start) {
    for (size_t i = start; i < sizeof(bytes); i++) assert(bytes[i] == 0xa5);
}
static void sweep(int dual, int sparse) {
    struct vnode *v = fresh(dual);
    memset(snap_expected, 0, sizeof(snap_expected));
    unsigned len = sparse ? 2 * DATA_PAYLOAD + 31 : TAIL_LEN;
    if (sparse) {
        assert(btrfs_write(v, 0, pattern, DATA_PAYLOAD) == DATA_PAYLOAD);
        assert(btrfs_write(v, 2 * DATA_PAYLOAD, pattern + 2 * DATA_PAYLOAD, 31) == 31);
        memcpy(snap_expected, pattern, DATA_PAYLOAD);
        memcpy(snap_expected + 2 * DATA_PAYLOAD, pattern + 2 * DATA_PAYLOAD, 31);
    } else {
        assert(btrfs_write(v, 0, pattern, len) == len); memcpy(snap_expected, pattern, len);
    }
    struct aurafs_snapshot pin; assert(aurafs_snapshot_create(&pin) == 0);
    uint8_t mark = 0xee; assert(btrfs_write(v, 0, &mark, 1) == 1);
    memcpy(live_expected, snap_expected, len); live_expected[0] = mark;
    assert(btrfs_sync(NULL) == 0);
    const struct aurafs_snapshot saved = pin;
    uint64_t root = bm.tree_root_lba, cursor = bm.next_free_block;
    for (int snapshot = 0; snapshot < 2; snapshot++) {
        const uint8_t *expected = snapshot ? snap_expected : live_expected;
        read_calls = 0; assert(public_read(snapshot, v, &pin, 0, bytes, sizeof(bytes)) == len);
        unsigned count = read_calls; assert(count > 3 && count < 200);
        assert(!memcmp(bytes, expected, len));
        for (unsigned nth = 1; nth <= count; nth++) {
            bc_init(); read_calls = 0; fail_read_at = nth; memset(bytes, 0xa5, sizeof(bytes));
            unsigned queues = write_calls; int backend_writes = format_write_count;
            assert(public_read(snapshot, v, &pin, 0, bytes, sizeof(bytes)) < 0);
            fail_read_at = 0;
            assert(!aurafs_open_admission.state && bm.tree_root_lba == root && bm.next_free_block == cursor && v->size == len);
            assert(write_calls == queues && format_write_count == backend_writes && !memcmp(&pin, &saved, sizeof(pin)));
            /* Read may have copied previous chunks. Do NOT assert total
             * buffer rollback or partial-success return convention. */
            assert(public_read(snapshot, v, &pin, 0, bytes, sizeof(bytes)) == len && !memcmp(bytes, expected, len));
            checked_failures++;
        }
        /* Force failure exactly at second extent metadata lookup AFTER first
         * payload copied. Snapshot adds path-resolution cache reads first. */
        unsigned path_reads = 0;
        if (snapshot) {
            uint64_t parent, ino; int found;
            read_calls = 0;
            assert(btrfs_path_resolve_at(pin.root_lba, "tail", &parent, &ino, &found, NULL, 0) == 0 && found);
            path_reads = read_calls;
        }
        uint64_t selected_root = snapshot ? pin.root_lba : bm.tree_root_lba, located;
        uint8_t inode[INODE_REC_SIZE];
        read_calls = 0;
        assert(tree_lookup(selected_root, v->inode_id, BTRFS_ITYPE_INODE, 0, inode, sizeof(inode), NULL) == 0);
        unsigned inode_reads = read_calls;
        read_calls = 0; assert(extent_find_at(selected_root, v->inode_id, 0, &located) == 0 && located);
        unsigned extent_reads = read_calls;
        read_calls = 0; fail_read_at = path_reads + inode_reads + extent_reads + 2;
        memset(bytes, 0xa5, sizeof(bytes));
        assert(public_read(snapshot, v, &pin, 0, bytes, sizeof(bytes)) < 0);
        fail_read_at = 0;
        assert(!memcmp(bytes, expected, DATA_PAYLOAD)); verify_sentinel(DATA_PAYLOAD);
        assert(!aurafs_open_admission.state); checked_failures++;
        memset(bytes, 0xa5, sizeof(bytes));
        assert(public_read(snapshot, v, &pin, len, bytes, UINT64_MAX) == 0); verify_sentinel(0);
        assert(public_read(snapshot, v, &pin, 0, NULL, 0) == 0);
        assert(public_read(snapshot, v, &pin, 0, NULL, 1) < 0);
        assert(public_read(snapshot, v, &pin, len - 2, bytes, UINT64_MAX) == 2 && !memcmp(bytes, expected + len - 2, 2));
        assert(!aurafs_open_admission.state); shapes++;
    }
    assert(aurafs_snapshot_release(&pin) == 0 && btrfs_init(0) == 0);
    v = btrfs_lookup(NULL, "tail"); assert(v);
    assert(btrfs_read(v, 0, bytes, sizeof(bytes)) == len && !memcmp(bytes, live_expected, len));
}
static void malformed(int dual, int mode) {
    struct vnode *v = fresh(dual);
    assert(btrfs_write(v, 0, pattern, DATA_PAYLOAD) == DATA_PAYLOAD);
    uint64_t good_root = bm.tree_root_lba;
    struct aurafs_snapshot good, bad; assert(aurafs_snapshot_create(&good) == 0);
    uint8_t rec[24] = {0}; w64(rec, extent_get(v->inode_id, 0)); w64(rec + 8, DATA_PAYLOAD);
    unsigned size = mode == 0 ? 8 : mode == 1 ? 24 : 16;
    if (mode == 2) w64(rec + 8, DATA_PAYLOAD - 1);
    if (mode == 3) w64(rec, 0);
    assert(tree_insert(bm.tree_root_lba, v->inode_id, BTRFS_ITYPE_EXTENT, 0, rec, size, &bm.tree_root_lba) == 0);
    assert(aurafs_snapshot_create(&bad) == 0);
    memset(bytes, 0xa5, sizeof(bytes)); assert(btrfs_read(v, 0, bytes, 7) < 0); verify_sentinel(0);
    assert(!aurafs_open_admission.state);
    /* Fixture-only root restore: valid live tree must NOT mask bad snapshot's
     * captured extent metadata, and bad live tree did not poison good pin. */
    bm.tree_root_lba = good_root;
    assert(aurafs_snapshot_read(&good, "tail", 0, bytes, sizeof(bytes)) == DATA_PAYLOAD && !memcmp(bytes, pattern, DATA_PAYLOAD));
    memset(bytes, 0xa5, sizeof(bytes)); assert(aurafs_snapshot_read(&bad, "tail", 0, bytes, 7) < 0); verify_sentinel(0);
    assert(!aurafs_open_admission.state);
    assert(btrfs_read(v, 0, bytes, sizeof(bytes)) == DATA_PAYLOAD && !memcmp(bytes, pattern, DATA_PAYLOAD));
    assert(aurafs_snapshot_release(&good) == 0 && aurafs_snapshot_release(&bad) == 0);
    checked_failures += 2; shapes++;
}
static void backend_metadata(int dual) {
    struct vnode *v = fresh(dual);
    for (unsigned i = 0; i < 150; i++) assert(btrfs_write(v, (uint64_t)i * DATA_PAYLOAD, pattern, 1) == 1);
    struct aurafs_snapshot pin; assert(aurafs_snapshot_create(&pin) == 0);
    assert(btrfs_sync(NULL) == 0);
    uint64_t path[BTRFS_MAX_LEVELS]; int ci[BTRFS_MAX_LEVELS], depth;
    uint64_t off = 149ull * DATA_PAYLOAD;
    assert(tree_descend(bm.tree_root_lba, v->inode_id, BTRFS_ITYPE_EXTENT, off, path, ci, &depth, bscratch) == 0 && depth > 0);
    uint64_t target_leaf = r64(bscratch + 24);
    assert(tree_descend(bm.tree_root_lba, v->inode_id, BTRFS_ITYPE_INODE, 0, path, ci, &depth, bscratch) == 0);
    assert(r64(bscratch + 24) != target_leaf);
    uint64_t root = bm.tree_root_lba, cursor = bm.next_free_block;
    for (int snapshot = 0; snapshot < 2; snapshot++) {
        bc_init(); guard_backend_reads = 0; guard_fail_root = target_leaf;
        memset(bytes, 0xa5, sizeof(bytes));
        assert(public_read(snapshot, v, &pin, off, bytes, 1) < 0 && guard_backend_reads > 0);
        guard_fail_root = 0; verify_sentinel(0);
        assert(!aurafs_open_admission.state && bm.tree_root_lba == root && bm.next_free_block == cursor);
        assert(public_read(snapshot, v, &pin, off, bytes, 1) == 1 && bytes[0] == pattern[0]);
        checked_failures++;
    }
    assert(aurafs_snapshot_release(&pin) == 0); shapes++;
}
int main(void) {
    const struct blkdev_ops ops = { .read = rd, .write = wr, .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-read-extent", &ops, NULL, 512) == 0);
    for (size_t i = 0; i < TAIL_LEN; i++) pattern[i] = (uint8_t)(i % 251 + 1);
    for (int dual = 0; dual < 2; dual++) {
        sweep(dual, 0); sweep(dual, 1);
        for (int mode = 0; mode < 4; mode++) malformed(dual, mode);
        backend_metadata(dual);
    }
    printf("AuraFS M6ag: PASS (%u shapes, %u checked read failures; live/snapshot exact lookup, genuine holes, no fabricated zeros on IO, partial-prefix error convention, captured-root malformed extents, backend leaf faults and retry)\n", shapes, checked_failures);
    return 0;
}
