/* M6ar: real driver/cache/backend. The mandatory v2 mount guard and the
 * reachability audit must prove that every node lies inside the key interval
 * its parent routes to it, not only that keys are ordered inside each node.
 *
 * Routing (root_child_for): child i of an interior node receives keys with
 * sep_i <= key < sep_{i+1}; child 0 also receives every key below sep_1, so
 * sep_0 is NOT a lower bound and child 0 inherits its parent's lower bound;
 * the last child inherits its parent's upper bound.
 *
 * Covered, all checksum-valid (blocks are resealed after editing):
 *  - depth 2, for each routing separator: separator raised above the first
 *    key of its child, separator lowered to (equal to) the last key of the
 *    left sibling, a left leaf's last key moved across the separator, a right
 *    leaf's first key moved below it -> mount refused, NO device write;
 *  - legal boundaries mount and every file reads back: unchanged tree, sep_0
 *    lowered or raised (it does not route), a separator lowered to the
 *    smallest key above the left sibling's last key;
 *  - hand-built depth-3 trees: a legal split, a legal non-routing sep_0 of an
 *    interior node below the inherited bound, an interior node whose own
 *    separator reaches the parent's upper bound, and a raised parent bound
 *    that strands the first key of a child-0 subtree (inheritance through
 *    the non-routing sep_0) -> the last two refused;
 *  - the reachability audit, through the cache, refuses a mounted tree whose
 *    separator was raised after the mount.
 * Negative control: build with -DSEPRANGE_NEGATIVE_CONTROL against 5069e16
 * (no range proof): refusals become counters and the program reports how many
 * out-of-range shapes MOUNTED.
 * Not claimed: v1 (non-dual) mounts (no tree guard runs), range re-check of a
 * node revisited within one audited root, fsck, repair, speed. */
#define AURAFS_TAIL_FIXTURE_ONLY
#include "test_aurafs_truncate_tail.c"

#define NF 48
static uint8_t image[DISK_SIZE];
static unsigned refused_shapes, legal_shapes, depth3_shapes, audit_refusals;
#ifdef SEPRANGE_NEGATIVE_CONTROL
static unsigned mounted_bad;                 /* negative control only */
#endif

static int backend_fault(void *c, uint64_t lba, uint32_t n, void *buf) {
    return rd(c, lba, n, buf);
}
static void reseal(uint8_t *blk) { ksha256(blk, BTRFS_CSUM_OFFSET, blk + BTRFS_CSUM_OFFSET); }

/* ---- on-disk item access (interior item 32 bytes, leaf item 28 bytes) ---- */
struct key { uint64_t o, f; uint32_t t; };
static struct key sep_at(const uint8_t *node, uint32_t i) {
    const uint8_t *p = node + 36 + i * 32;
    return (struct key){r64(p), r64(p + 8), r32(p + 16)};
}
static void set_sep(uint8_t *node, uint32_t i, struct key k) {
    uint8_t *p = node + 36 + i * 32;
    w64(p, k.o); w64(p + 8, k.f); w32(p + 16, k.t);
}
static uint64_t child_at(const uint8_t *node, uint32_t i) { return r64(node + 36 + i * 32 + 24); }
static struct key leaf_key(const uint8_t *leaf, uint32_t i) {
    const uint8_t *p = leaf + 36 + i * 28;
    return (struct key){r64(p), r64(p + 8), r32(p + 16)};
}
static void set_leaf_key(uint8_t *leaf, uint32_t i, struct key k) {
    uint8_t *p = leaf + 36 + i * 28;
    w64(p, k.o); w64(p + 8, k.f); w32(p + 16, k.t);
}
static int kcmp(struct key a, struct key b) { return key_cmp(a.o, a.t, a.f, b.o, b.t, b.f); }

/* A fresh dual volume with NF one-block files and a depth-2 tree whose root
 * routes through at least two separators. The synced image is kept. */
static uint64_t build(void) {
    fail_read_at = fail_write_at = 0; audit_oom = 0;
    format_fault_reset(); allow_dual = 1; assert(btrfs_init(0) == 0);
    char n[16];
    for (int i = 0; i < NF; i++) {
        snprintf(n, sizeof n, "file%02d", i);
        struct vnode *v = btrfs_create(NULL, n);
        assert(v && btrfs_write(v, 0, n, 6) == 6);
    }
    assert(btrfs_sync(NULL) == 0);
    uint64_t root = bm.tree_root_lba;
    assert(r32(disk + root + 12) == BT_ROOT && r32(disk + root + 32) >= 3);
    for (uint32_t i = 0; i < r32(disk + root + 32); i++)
        assert(r32(disk + child_at(disk + root, i) + 12) == BT_LEAF);
    memcpy(image, disk, sizeof(image));
    return root;
}
static void restore(void) { bc_init(); memcpy(disk, image, sizeof(disk)); }

static void all_files_read(void) {
    char n[16], b[8];
    for (int i = 0; i < NF; i++) {
        snprintf(n, sizeof n, "file%02d", i);
        struct vnode *v = btrfs_lookup(NULL, n); assert(v);
        memset(b, 0, sizeof b);
        assert(btrfs_read(v, 0, b, 6) == 6 && !memcmp(b, n, 6));
    }
}
/* Mount must be refused without a single device write or byte change. */
static void expect_refused(const char *what) {
    bc_init();
    unsigned before = (unsigned)format_write_count; int w0 = writes;
    static uint8_t snap[DISK_SIZE]; memcpy(snap, disk, sizeof(snap));
    int rc = btrfs_init(0);
#ifdef SEPRANGE_NEGATIVE_CONTROL
    if (rc == 0) { mounted_bad++; printf("  MOUNTED: %s\n", what); }
    (void)before; (void)w0;
#else
    if (rc == 0) { fprintf(stderr, "out-of-range shape mounted: %s\n", what); assert(rc != 0); }
    assert((unsigned)format_write_count == before && writes == w0);
    assert(!memcmp(snap, disk, sizeof(snap)));
    assert(!aurafs_open_admission.state);
#endif
    refused_shapes++;
}
static void expect_mounts(void) {
    bc_init(); assert(btrfs_init(0) == 0 && bm.dual); all_files_read();
    legal_shapes++;
}

/* ---- depth 2 ---- */
static void depth2(void) {
    uint64_t root = build();
    uint32_t n = r32(disk + root + 32);
    expect_mounts(); restore();                                  /* unchanged */
    for (uint32_t i = 1; i < n && i <= 2; i++) {
        uint64_t left = child_at(image + root, i - 1), right = child_at(image + root, i);
        uint32_t ln = r32(image + left + 32), rn = r32(image + right + 32);
        assert(ln >= 2 && rn >= 2);
        struct key left_last = leaf_key(image + left, ln - 1);
        struct key right_first = leaf_key(image + right, 0), right_second = leaf_key(image + right, 1);
        struct key sep = sep_at(image + root, i);
        assert(kcmp(left_last, sep) < 0 && kcmp(sep, right_first) <= 0);

        /* raised: right_first now below the child's lower bound */
        set_sep(disk + root, i, right_second); reseal(disk + root);
        expect_refused("separator raised above its child's first key"); restore();
        /* lowered to (equal to) the left sibling's last key: hi is exclusive */
        set_sep(disk + root, i, left_last); reseal(disk + root);
        expect_refused("separator lowered to the left sibling's last key"); restore();
        /* a left leaf's last key moved across the separator (leaf still sorted) */
        struct key moved = left_last; moved.o = sep.o + 1;
        set_leaf_key(disk + left, ln - 1, moved); reseal(disk + left);
        expect_refused("left leaf's last key moved across the separator"); restore();
        /* a right leaf's first key moved below the separator (leaf still sorted) */
        assert(sep.o > 0);
        moved = right_first; moved.o = sep.o - 1;
        assert(kcmp(moved, right_second) < 0);
        set_leaf_key(disk + right, 0, moved); reseal(disk + right);
        expect_refused("right leaf's first key moved below the separator"); restore();

        /* legal: the smallest key above left_last, if it is below right_first */
        struct key low = left_last; low.f++;
        if (kcmp(low, right_first) < 0 && kcmp(low, sep) != 0) {
            set_sep(disk + root, i, low); reseal(disk + root);
            expect_mounts(); restore();
        }
    }
    /* legal: sep_0 does not route -- lowered to the minimum or raised above
     * child 0's first key, the tree is the same tree */
    set_sep(disk + root, 0, (struct key){0, 0, 0}); reseal(disk + root);
    expect_mounts(); restore();
    uint64_t c0 = child_at(image + root, 0);
    set_sep(disk + root, 0, leaf_key(image + c0, 1)); reseal(disk + root);
    expect_mounts(); restore();
}

/* ---- depth 3, hand-built from the depth-2 tree ----
 * Root P (children c0, c1, c2; separators s0, s1, s2) becomes
 *   P' = [s0 -> A, s2 -> B],  A = [s0 -> c0, s1 -> c1],  B = [s2 -> c2]
 * written at P's address and at two dead (superseded CoW) node blocks below
 * the append cursor, so every address check still passes. */
static uint64_t dead_node(uint64_t root, uint64_t not_this) {
    for (uint64_t lba = BTRFS_FIRST_FREE; lba + BTRFS_NODE_SIZE <= bm.next_free_block; lba += BTRFS_NODE_SIZE) {
        if (lba == root || lba == not_this) continue;
        uint32_t t = r32(image + lba + 12);
        if ((t != BT_ROOT && t != BT_LEAF) || r64(image + lba + 24) != lba) continue;
        int live = 0;
        for (uint32_t i = 0; i < r32(image + root + 32); i++) live |= child_at(image + root, i) == lba;
        if (!live) return lba;
    }
    return 0;
}
static void put_node(uint64_t lba, const uint8_t *hdr_from, uint32_t count) {
    uint8_t *b = disk + lba;
    if (b != hdr_from) memcpy(b, hdr_from, 36);
    memset(b + 36, 0, BTRFS_CSUM_OFFSET - 36);
    w32(b + 12, BT_ROOT); w64(b + 24, lba); w32(b + 32, count);
}
static void set_item(uint64_t lba, uint32_t i, struct key k, uint64_t child) {
    set_sep(disk + lba, i, k); w64(disk + lba + 36 + i * 32 + 24, child);
}
static void depth3(void) {
    uint64_t root = build();
    assert(r32(image + root + 32) == 3);
    uint64_t a = dead_node(root, 0); assert(a);
    uint64_t b = dead_node(root, a); assert(b && b != a);
    struct key s0 = sep_at(image + root, 0), s1 = sep_at(image + root, 1), s2 = sep_at(image + root, 2);
    uint64_t c0 = child_at(image + root, 0), c1 = child_at(image + root, 1), c2 = child_at(image + root, 2);
    uint8_t hdr[36]; memcpy(hdr, image + root, 36);
    for (int shape = 0; shape < 4; shape++) {
        restore();
        put_node(a, hdr, 2); set_item(a, 0, s0, c0); set_item(a, 1, s1, c1);
        put_node(b, hdr, 1); set_item(b, 0, s2, c2);
        put_node(root, hdr, 2); set_item(root, 0, s0, a); set_item(root, 1, s2, b);
        if (shape == 1) set_item(b, 0, s1, c2);          /* legal: B's sep_0 below its inherited lo */
        if (shape == 2) set_item(root, 1, s1, b);        /* A's own separator s1 reaches A's hi */
        if (shape == 3) {                                /* raised bound strands c2's first key */
            assert(r32(image + c2 + 32) >= 2);
            set_item(root, 1, leaf_key(image + c2, 1), b);
        }
        reseal(disk + a); reseal(disk + b); reseal(disk + root);
        if (shape < 2) expect_mounts();
        else expect_refused(shape == 2 ? "depth 3: interior separator at the parent's upper bound"
                                       : "depth 3: child-0 subtree below the inherited lower bound");
        depth3_shapes++;
    }
    restore();
}

/* ---- the reachability audit, through the cache, after mount ---- */
static void audit(void) {
    build();
    bc_init(); assert(btrfs_init(0) == 0 && bm.dual);
    struct vnode *v = btrfs_create(NULL, "late"); assert(v && btrfs_write(v, 0, "late", 4) == 4);
    assert(btrfs_sync(NULL) == 0);
    struct aurafs_reachability r;
    assert(aurafs_reachability_audit(&r) == 0);
    uint64_t root = bm.tree_root_lba;
    assert(r32(disk + root + 12) == BT_ROOT && r32(disk + root + 32) >= 2);
    uint64_t right = child_at(disk + root, 1);
    assert(r32(disk + right + 12) == BT_LEAF && r32(disk + right + 32) >= 2);
    set_sep(disk + root, 1, leaf_key(disk + right, 1)); reseal(disk + root);
    bc_init();                                           /* synced: nothing dirty is lost */
    int rc = aurafs_reachability_audit(&r);
#ifdef SEPRANGE_NEGATIVE_CONTROL
    if (rc == 0) { mounted_bad++; printf("  AUDIT PASSED: raised separator after mount\n"); }
#else
    assert(rc == -1);
#endif
    audit_refusals++;
}

int main(void) {
    const struct blkdev_ops ops = {.read = backend_fault, .write = wr,
                                   .sector_count = capacity, .flush = device_flush};
    assert(blkdev_register("m6ar", &ops, NULL, 512) == 0);
    memset(pattern, 0x11, sizeof(pattern)); (void)bytes;
    depth2();
    depth3();
    audit();
#ifdef SEPRANGE_NEGATIVE_CONTROL
    printf("negative control: %u of %u out-of-range shapes/audits accepted\n",
           mounted_bad, refused_shapes + audit_refusals);
    return 0;
#else
    printf("aurafs separator range: %u out-of-range shapes refused with no write, "
           "%u legal shapes mounted (%d files each read back), %u depth-3 shapes, "
           "%u audit refusal(s)\n", refused_shapes, legal_shapes, NF, depth3_shapes,
           audit_refusals);
    return 0;
#endif
}
