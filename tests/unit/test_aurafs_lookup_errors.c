/* M6aq: real driver/cache/backend. Point lookups, inserts and path resolution
 * must fail closed:
 *  - checksum-valid hostile metadata on the descent path (bad counts, item
 *    data outside the block, unsorted keys, wrong self-LBA/type, child
 *    pointers outside the volume, cycles) is refused for EVERY operation
 *    instead of being read past the 4 KiB buffer;
 *  - a failed directory lookup is an error, never "the name is free":
 *    create/mkdir/link over an existing name never replace it, under any
 *    fired read fault;
 *  - names are insert-only (dir_insert -> -EEXIST), link onto an existing name
 *    is -EEXIST, descending through a file is refused;
 *  - rename decides its destination: same entry is a no-op (it used to delete
 *    the file), type mismatches/non-empty dirs/own-subtree are refused, a
 *    replaced file loses a link, an interrupted rename converges;
 *  - the read path requires an exact inode record (live and snapshot).
 * Not claimed: atomic/rolled-back namespace edits, global fsck, separator range
 * proofs, symlink/mount aliasing, speed. */
#define AURAFS_TAIL_FIXTURE_ONLY
#include "test_aurafs_truncate_tail.c"

static unsigned shapes, hostile, fired, unfired_cnt, refused, converged;
static int backend_fault(void *c, uint64_t lba, uint32_t n, void *buf) {
    return rd(c, lba, n, buf);
}
static void reseal(uint8_t *blk) { ksha256(blk, BTRFS_CSUM_OFFSET, blk + BTRFS_CSUM_OFFSET); }
static void quiet(void) { assert(!aurafs_open_admission.state); }
static void start(int dual) {
    fail_read_at = fail_write_at = 0; audit_oom = 0;
    format_fault_reset(); allow_dual = dual; assert(btrfs_init(0) == 0);
}
/* -1 error, 0 absent, 1 present; never allocates a vnode. */
static int probe(const char *path, uint64_t *ino_out) {
    uint64_t parent, ino = 0; int found = 0;
    if (btrfs_path_resolve(path, &parent, &ino, &found, NULL, 0) != 0) return -1;
    if (ino_out) *ino_out = ino;
    return found;
}
static uint64_t ino_of(const char *path) {
    uint64_t ino; assert(probe(path, &ino) == 1); return ino;
}
static void put(const char *path, const char *bytes) {
    struct vnode *v = btrfs_create(NULL, path); assert(v);
    int64_t n = (int64_t)strlen(bytes);
    assert(btrfs_write(v, 0, bytes, (uint64_t)n) == n);
}
/* Content check straight from the tree by inode (no vnode cache involved). */
static int content_is(uint64_t ino, const char *bytes) {
    char buf[64] = {0};
    int64_t n = btrfs_read_at(bm.tree_root_lba, ino, 0, buf, sizeof(buf) - 1);
    return n == (int64_t)strlen(bytes) && !memcmp(buf, bytes, (size_t)n);
}
static uint64_t links_of(uint64_t ino) {
    uint8_t rec[INODE_REC_SIZE]; assert(inode_get(ino, rec) == 0);
    return r64(rec + 32);
}

/* ---- 1. hostile but checksum-valid metadata on the descent path ---- */

/* Every operation through the damaged block must refuse without touching the
 * live root; restoring the block brings everything back. */
static void all_refuse(struct vnode *f, uint64_t root) {
    char buf[16];
    assert(probe("f", NULL) == -1);                       /* error, not absent */
    assert(btrfs_read(f, 0, buf, sizeof(buf)) < 0);
    assert(btrfs_create(NULL, "newfile") == NULL);
    assert(btrfs_mkdir(NULL, "newdir") != 0);
    assert(btrfs_unlink(NULL, "f") != 0);
    assert(btrfs_rename(NULL, "f", "g") != 0);
    assert(btrfs_link(NULL, "f", "h") != 0);
    struct vfs_stat st; assert(btrfs_stat(f, &st) != 0);
    assert(bm.tree_root_lba == root);
    quiet();
}
static void restored(struct vnode *f) {
    char buf[16] = {0};
    assert(probe("f", NULL) == 1 && btrfs_read(f, 0, buf, sizeof(buf)) == 5 &&
           !memcmp(buf, "HELLO", 5));
}
static void hostile_leaf(int dual) {
    start(dual);
    put("f", "HELLO"); put("other", "X");
    assert(btrfs_sync(NULL) == 0);
    struct vnode *f = btrfs_lookup(NULL, "f"); assert(f);
    uint64_t root = bm.tree_root_lba, cursor = bm.next_free_block;
    uint64_t path[BTRFS_MAX_LEVELS]; int ci[BTRFS_MAX_LEVELS], depth;
    uint8_t blk[BTRFS_NODE_SIZE], save[BTRFS_NODE_SIZE];
    assert(tree_descend(root, f->inode_id, BTRFS_ITYPE_INODE, 0, path, ci, &depth, blk) == 0);
    uint64_t leaf = r64(blk + 24);
    int idx = leaf_find(blk, f->inode_id, BTRFS_ITYPE_INODE, 0);
    assert(idx >= 0 && leaf_nslots(blk) >= 2);
    memcpy(save, disk + leaf, sizeof(save));
    for (int kind = 0; kind < 9; kind++) {
        memcpy(blk, save, sizeof(blk));
        uint8_t *item = blk + 36 + idx * 28;
        if (kind == 0) w32(blk + 32, MAX_LEAF_ITEMS + 1);
        if (kind == 1) w32(blk + 32, 0x7fffffffu);        /* old binary search: far OOB */
        if (kind == 2) w32(item + 20, 0x7ffff000u);         /* old memcpy: far OOB */
        if (kind == 3) w32(item + 24, BTRFS_NODE_SIZE);
        if (kind == 4) w32(item + 20, 36);                  /* data over the item table */
        if (kind == 5) {                                    /* keys out of order */
            uint8_t tmp[20]; memcpy(tmp, blk + 36, 20);       /* obj, off, typ */
            memcpy(blk + 36, blk + 36 + 28, 20); memcpy(blk + 36 + 28, tmp, 20);
        }
        if (kind == 6) w64(blk + 24, leaf + BTRFS_NODE_SIZE); /* misdirected block */
        if (kind == 7) w32(blk + 12, BT_DATA);
        if (kind == 8) w32(item + 20, BTRFS_CSUM_OFFSET + 8); /* into the digest */
        reseal(blk); memcpy(disk + leaf, blk, sizeof(blk)); bc_init();
        all_refuse(f, root);
        hostile++;
        memcpy(disk + leaf, save, sizeof(save)); bc_init();
        restored(f);
    }
    (void)cursor;
    assert(btrfs_sync(NULL) == 0 && btrfs_init(0) == 0);
    shapes++;
}
static void hostile_node(int dual) {
    start(dual);
    put("f", "HELLO");
    for (int i = 0; i < 120; i++) {                  /* force a multi-level tree */
        char name[32]; snprintf(name, sizeof(name), "fill-%03d", i);
        assert(btrfs_create(NULL, name));
    }
    assert(btrfs_sync(NULL) == 0);
    struct vnode *f = btrfs_lookup(NULL, "f"); assert(f);
    uint64_t root = bm.tree_root_lba, cursor = bm.next_free_block;
    uint8_t blk[BTRFS_NODE_SIZE], save[BTRFS_NODE_SIZE];
    memcpy(save, disk + root, sizeof(save));
    assert(r32(save + 12) == BT_ROOT && r32(save + 32) >= 2);
    for (int kind = 0; kind < 9; kind++) {
        memcpy(blk, save, sizeof(blk));
        uint32_t n = r32(blk + 32);
        if (kind == 0) w32(blk + 32, 0);
        if (kind == 1) w32(blk + 32, MAX_NODE_PTRS + 1);
        if (kind == 2) w32(blk + 32, 0x7fffffffu);
        if (kind == 3) w64(blk + 36 + 24, cursor);                      /* past end */
        if (kind == 4) w64(blk + 36 + 24, r64(blk + 36 + 24) + 512);    /* unaligned */
        if (kind == 5) for (uint32_t i = 0; i < n; i++) w64(blk + 36 + i * 32 + 24, root); /* cycle */
        if (kind == 6) w64(blk + 36 + 24, 0);
        if (kind == 7) {                                                /* unsorted */
            uint8_t tmp[20]; memcpy(tmp, blk + 36, 20);
            memcpy(blk + 36, blk + 36 + 32, 20); memcpy(blk + 36 + 32, tmp, 20);
        }
        if (kind == 8) w64(blk + 36 + (n - 1) * 32 + 24, root + 4ull * BTRFS_NODE_SIZE * 1024 * 1024);
        reseal(blk); memcpy(disk + root, blk, sizeof(blk)); bc_init();
        all_refuse(f, root);
        hostile++;
        memcpy(disk + root, save, sizeof(save)); bc_init();
        restored(f);
    }
    assert(btrfs_sync(NULL) == 0 && btrfs_init(0) == 0);
    shapes++;
}

/* ---- 2. a fired read fault never turns an existing name into a free one ---- */

static void create_over_existing(int dual) {
    start(dual);
    put("keep", "PRECIOUS");
    assert(btrfs_mkdir(NULL, "dir") == 0); put("dir/child", "KID");
    assert(btrfs_sync(NULL) == 0);
    uint64_t keep = ino_of("keep"), dir = ino_of("dir");
    for (int op = 0; op < 3; op++) {
        /* Dry run counts the reads of the refusing call. The seam sits above
         * the write-back cache, so no bc_init (it would drop dirty blocks). */
        read_calls = 0;
        if (op == 0) assert(btrfs_create(NULL, "keep") == NULL);
        if (op == 1) assert(btrfs_mkdir(NULL, "dir") != 0);
        if (op == 2) assert(btrfs_link(NULL, "dir/child", "keep") == -EEXIST);
        unsigned total = read_calls;
        assert(total > 0);
        for (unsigned nth = 1; nth <= total + 2; nth++) {
            read_calls = 0; fail_read_at = nth;
            int ok;
            if (op == 0) ok = btrfs_create(NULL, "keep") != NULL;
            else if (op == 1) ok = btrfs_mkdir(NULL, "dir") == 0;
            else ok = btrfs_link(NULL, "dir/child", "keep") == 0;
            unsigned used = read_calls; fail_read_at = 0;
            if (used >= nth) fired++; else unfired_cnt++;
            assert(!ok);                                  /* never success */
            assert(ino_of("keep") == keep && content_is(keep, "PRECIOUS"));
            assert(ino_of("dir") == dir && probe("dir/child", NULL) == 1);
            quiet(); refused++;
        }
    }
    shapes++;
}

/* ---- 3. insert-only names, link -EEXIST, no descent through a file ---- */

static void insert_only(int dual) {
    start(dual);
    put("a", "AAAA"); put("b", "BBBB");
    uint64_t ia = ino_of("a"), ib = ino_of("b");
    uint64_t root = bm.tree_root_lba;
    uint8_t di[BTRFS_MAX_PATH + 24]; uint64_t nr = 0;
    w64(di + 0, ia); w32(di + 8, BTRFS_FT_REG); w32(di + 12, 1); di[16] = 'b';
    assert(dir_insert(bm.tree_root_lba, BTRFS_ROOT_INO, di, 17, &nr) == -EEXIST);
    assert(bm.tree_root_lba == root && ino_of("b") == ib);
    assert(btrfs_link(NULL, "a", "b") == -EEXIST);
    assert(ino_of("b") == ib && content_is(ib, "BBBB") && links_of(ia) == 1);
    assert(btrfs_link(NULL, "a", "c") == 0 && ino_of("c") == ia && links_of(ia) == 2);
    /* "a" is a file: nothing can be resolved, created or linked beneath it. */
    assert(probe("a/x", NULL) == -1);
    assert(btrfs_create(NULL, "a/x") == NULL && btrfs_mkdir(NULL, "a/x") != 0);
    assert(btrfs_link(NULL, "b", "a/x") != 0 && btrfs_rename(NULL, "b", "a/x") != 0);
    assert(content_is(ia, "AAAA") && content_is(ib, "BBBB"));
    shapes++;
}

/* ---- 4. rename decides its destination ---- */

static void rename_semantics(int dual) {
    start(dual);
    put("a", "AAAA");
    uint64_t ia = ino_of("a");
    assert(btrfs_rename(NULL, "a", "a") == 0 && ino_of("a") == ia);   /* used to delete it */
    assert(btrfs_rename(NULL, "a", "//a") == 0 && content_is(ia, "AAAA"));
    assert(btrfs_mkdir(NULL, "d") == 0); put("d/in", "IN");
    uint64_t id = ino_of("d");
    assert(btrfs_rename(NULL, "d", "d") == 0 && ino_of("d") == id && probe("d/in", NULL) == 1);

    put("b", "BBBB"); uint64_t ib = ino_of("b");
    assert(btrfs_rename(NULL, "a", "b") == 0);                         /* replace file */
    assert(probe("a", NULL) == 0 && ino_of("b") == ia && content_is(ia, "AAAA"));
    assert(links_of(ib) == 0);                                         /* replaced lost its link */

    assert(btrfs_mkdir(NULL, "e") == 0); uint64_t ie = ino_of("e");
    assert(btrfs_rename(NULL, "b", "e") == -EISDIR && ino_of("e") == ie && ino_of("b") == ia);
    assert(btrfs_rename(NULL, "e", "b") == -ENOTDIR && ino_of("b") == ia && ino_of("e") == ie);
    assert(btrfs_rename(NULL, "e", "d") == -ENOTEMPTY && probe("d/in", NULL) == 1);
    assert(btrfs_rename(NULL, "d", "d/sub") == -EINVAL && probe("d/in", NULL) == 1);
    assert(btrfs_mkdir(NULL, "d/deep") == 0);
    assert(btrfs_rename(NULL, "d", "d/deep/x") == -EINVAL && ino_of("d") == id);
    assert(btrfs_rename(NULL, "d", "dx") == 0 && ino_of("dx") == id);  /* prefix, not subtree */
    assert(probe("dx/in", NULL) == 1 && probe("d", NULL) == 0);
    assert(btrfs_rename(NULL, "dx", "e") == 0 && ino_of("e") == id);   /* over an empty dir */
    assert(probe("e/in", NULL) == 1 && probe("dx", NULL) == 0);

    /* Two names of one inode (what an interrupted rename leaves): converge. */
    assert(btrfs_link(NULL, "b", "b2") == 0);
    uint64_t before = links_of(ia);
    assert(btrfs_rename(NULL, "b", "b2") == 0);
    assert(probe("b", NULL) == 0 && ino_of("b2") == ia && links_of(ia) == before);
    shapes++;
}

/* Rename over an existing file under every read fault: never success on a
 * fired fault, the destination always holds old or new content (never
 * nothing), and a retry converges. */
static void rename_replace_sweep(int dual) {
    start(dual);
    put("src", "NEW"); put("dst", "OLD"); put("probe", "P"); put("probe2", "Q");
    assert(btrfs_sync(NULL) == 0);
    read_calls = 0;
    assert(btrfs_rename(NULL, "probe", "probe2") == 0);
    unsigned total = read_calls;
    assert(total > 0);
    for (unsigned nth = 1; nth <= total + 2; nth++) {
        if (probe("src", NULL) == 0) put("src", "NEW");
        if (probe("dst", NULL) == 0) put("dst", "OLD");
        uint64_t isrc = ino_of("src"), idst = ino_of("dst");
        read_calls = 0; fail_read_at = nth;
        int rc = btrfs_rename(NULL, "src", "dst");
        unsigned used = read_calls; fail_read_at = 0;
        quiet();
        uint64_t now = ino_of("dst");
        assert(now == isrc || now == idst);
        if (used < nth) { assert(rc == 0); unfired_cnt++; }
        else {
            fired++;
            assert(rc != 0);
            if (probe("src", NULL) == 1) {
                assert(btrfs_rename(NULL, "src", "dst") == 0);
                converged++;
            }
        }
        assert(probe("src", NULL) == 0 && ino_of("dst") == isrc && content_is(isrc, "NEW"));
        assert(btrfs_unlink(NULL, "dst") == 0);
    }
    shapes++;
}

/* ---- 5. exact inode record on the read path (live and snapshot) ---- */

static void read_exact_record(int dual) {
    start(dual);
    put("f", "HELLO");
    assert(btrfs_sync(NULL) == 0);
    struct vnode *f = btrfs_lookup(NULL, "f"); assert(f);
    struct aurafs_snapshot snap; assert(aurafs_snapshot_create(&snap) == 0);
    uint64_t path[BTRFS_MAX_LEVELS]; int ci[BTRFS_MAX_LEVELS], depth;
    uint8_t blk[BTRFS_NODE_SIZE], save[BTRFS_NODE_SIZE];
    assert(tree_descend(bm.tree_root_lba, f->inode_id, BTRFS_ITYPE_INODE, 0,
                        path, ci, &depth, blk) == 0);
    uint64_t leaf = r64(blk + 24);
    int idx = leaf_find(blk, f->inode_id, BTRFS_ITYPE_INODE, 0); assert(idx >= 0);
    memcpy(save, disk + leaf, sizeof(save));
    char buf[16];
    for (int kind = 0; kind < 2; kind++) {
        memcpy(blk, save, sizeof(blk));
        w32(blk + 36 + idx * 28 + 24, kind ? 8 : INODE_REC_SIZE - 1);
        reseal(blk); memcpy(disk + leaf, blk, sizeof(blk)); bc_init();
        assert(btrfs_read(f, 0, buf, sizeof(buf)) < 0);
        assert(aurafs_snapshot_read(&snap, "f", 0, buf, sizeof(buf)) < 0);
        quiet(); hostile++;
        memcpy(disk + leaf, save, sizeof(save)); bc_init();
        assert(btrfs_read(f, 0, buf, sizeof(buf)) == 5);
    }
    assert(aurafs_snapshot_read(&snap, "f", 0, buf, sizeof(buf)) == 5);
    assert(aurafs_snapshot_release(&snap) == 0);
    shapes++;
}

int main(void) {
    const struct blkdev_ops ops = { .read = backend_fault, .write = wr,
                                    .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-lookup-errors", &ops, NULL, 512) == 0);
    for (int dual = 0; dual < 2; dual++) {
        hostile_leaf(dual); hostile_node(dual);
        create_over_existing(dual); insert_only(dual);
        rename_semantics(dual); rename_replace_sweep(dual);
        read_exact_record(dual);
    }
    assert(fired > 0 && hostile > 0);
    printf("AuraFS M6aq: PASS (%u shapes, %u hostile checksum-valid blocks x 8 ops, "
           "%u fired + %u past-end faults, %u refusals, %u converged renames; "
           "checked descent, error!=absent, insert-only names, rename destination "
           "rules, exact read records)\n",
           shapes, hostile, fired, unfired_cnt, refused, converged);
    return 0;
}
