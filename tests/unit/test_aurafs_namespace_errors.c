/* M6ap: real driver/cache/backend. Namespace mutations (rmdir/unlink/rename/
 * link/settimes) must fail closed on metadata errors: no false success, and a
 * non-empty directory is never removed because its listing could not be read.
 * Effects that a *reported* error may still have left behind are asserted
 * explicitly (post-publication removal, insert-before-remove rename); there is
 * no rollback, no atomic publication and no fsck claim here.
 *
 * Fault-injection note: the seam counts backend reads, so an injected index is
 * only "fired" when the call really performed that many reads. Each iteration
 * therefore checks "fault fired => must not succeed" rather than assuming the
 * read count of a different state. */
#define AURAFS_TAIL_FIXTURE_ONLY
#include "test_aurafs_truncate_tail.c"

static unsigned shapes, checked, fired_faults, partial_removals, unfired;
static void quiet(void) { assert(!aurafs_open_admission.state); }
static void reseal(uint8_t *blk) { ksha256(blk, BTRFS_CSUM_OFFSET, blk + BTRFS_CSUM_OFFSET); }
static int backend_fault(void *c, uint64_t lba, uint32_t n, void *buf) {
    return rd(c, lba, n, buf);
}
/* Presence check without allocating a vnode: the 64-slot vnode cache would
 * otherwise fill up across a fault sweep and mask the behaviour under test. */
static int exists(const char *path) {
    uint64_t parent, ino; int found = 0;
    if (btrfs_path_resolve(path, &parent, &ino, &found, NULL, 0) != 0) return 0;
    return found;
}
/* M6aq: since lookups use the checked descent, damage that makes a leaf
 * structurally invalid (e.g. a mistyped item breaks key order) is refused for
 * every lookup through it. The invariant is "never reported absent": either
 * still resolvable or an honest error, never a vacancy. */
static int not_absent(const char *path) {
    uint64_t parent, ino; int found = 0;
    if (btrfs_path_resolve(path, &parent, &ino, &found, NULL, 0) != 0) return 1;
    return found;
}
static unsigned pre_reads(const char *path) {
    uint64_t parent, ino; int found; uint8_t rec[INODE_REC_SIZE];
    read_calls = 0;
    assert(btrfs_path_resolve(path, &parent, &ino, &found, NULL, 0) == 0 && found);
    assert(inode_get(ino, rec) == 0);
    return read_calls;
}
static unsigned dry_reads(int op, const char *a, const char *b) {
    read_calls = 0;
    int rc = op == 0 ? btrfs_rmdir(NULL, a)
           : op == 1 ? btrfs_unlink(NULL, a)
           : btrfs_rename(NULL, a, b);
    assert(rc == 0);
    return read_calls;
}

/* Non-empty directory: every fired fault must leave the directory, both
 * children and the roots untouched. The old unchecked visitor turned an
 * unreadable directory into "empty" and removed it with its children. */
static void rmdir_nonempty(int dual) {
    assert(fresh(dual));
    assert(btrfs_mkdir(NULL, "dir") == 0);
    assert(btrfs_create(NULL, "dir/a") && btrfs_create(NULL, "dir/b"));
    assert(btrfs_sync(NULL) == 0);
    uint64_t root = bm.tree_root_lba, cursor = bm.next_free_block;
    unsigned pre = pre_reads("dir");
    read_calls = 0;
    assert(btrfs_rmdir(NULL, "dir") == -ENOTEMPTY);
    unsigned total = read_calls;
    assert(pre > 0 && total > pre);
    for (unsigned nth = 1; nth <= total; nth++) {
        read_calls = 0; fail_read_at = nth;
        int rc = btrfs_rmdir(NULL, "dir");
        unsigned used = read_calls;
        fail_read_at = 0;
        assert(used >= nth);                       /* every index does fire */
        assert(rc != 0);                            /* never false success */
        assert(exists("dir"));                      /* never removed */
        assert(exists("dir/a") && exists("dir/b"));
        assert(bm.tree_root_lba == root && bm.next_free_block == cursor);
        quiet();
        if (nth > pre) assert(rc == -EIO);           /* checked scan failure */
        fired_faults++; checked++;
    }
    read_calls = 0;
    audit_oom = 1;
    int oom_rc = btrfs_rmdir(NULL, "dir");
    audit_oom = 0;
    assert(oom_rc == -EIO && exists("dir"));         /* allocation-free refusal */
    assert(btrfs_rmdir(NULL, "dir") == -ENOTEMPTY);  /* quiet retry */
    assert(btrfs_unlink(NULL, "dir/a") == 0 && btrfs_unlink(NULL, "dir/b") == 0);
    assert(btrfs_rmdir(NULL, "dir") == 0 && !exists("dir"));
    shapes++;
}

/* Empty directory: a fired fault is never reported as success. If the removal
 * was already published the negative result may leave it gone -- counted, not
 * glossed over -- and the retry must be consistent with what is on disk. */
static void rmdir_empty(int dual) {
    assert(fresh(dual));
    assert(btrfs_mkdir(NULL, "victim") == 0 && btrfs_mkdir(NULL, "probe") == 0);
    unsigned total = dry_reads(0, "probe", NULL);
    assert(total > 0);
    for (unsigned nth = 1; nth <= total; nth++) {
        read_calls = 0; fail_read_at = nth;
        int rc = btrfs_rmdir(NULL, "victim");
        unsigned used = read_calls;
        fail_read_at = 0;
        quiet();
        if (used < nth) {                        /* index past the call's reads */
            assert(rc == 0 && !exists("victim")); unfired++;
        } else {
            fired_faults++;
            assert(rc != 0 && rc != -ENOTEMPTY);
            if (exists("victim")) {
                assert(btrfs_rmdir(NULL, "victim") == 0);   /* retry completes */
            } else {
                assert(rc == -EIO); partial_removals++;     /* published, then failed */
                assert(btrfs_rmdir(NULL, "victim") != 0);
            }
        }
        checked++;
        if (!exists("victim")) assert(btrfs_mkdir(NULL, "victim") == 0);
    }
    assert(btrfs_rmdir(NULL, "victim") == 0);
    shapes++;
}

/* unlink: a fired fault is never a success. A fault before the directory edit
 * leaves the name in place; after it, the file may be gone (link count write
 * failed) -- the error is still reported. */
static void unlink_sweep(int dual) {
    assert(fresh(dual));
    assert(btrfs_create(NULL, "file") && btrfs_create(NULL, "probe"));
    assert(btrfs_sync(NULL) == 0);
    unsigned pre = pre_reads("file");
    unsigned total = dry_reads(1, "probe", NULL);   /* consumes "probe" */
    assert(pre > 0 && total > 0);
    for (unsigned nth = 1; nth <= total; nth++) {
        if (!exists("file")) assert(btrfs_create(NULL, "file"));
        read_calls = 0; fail_read_at = nth;
        int rc = btrfs_unlink(NULL, "file");
        unsigned used = read_calls;
        fail_read_at = 0;
        quiet();
        if (used < nth) { assert(rc == 0 && !exists("file")); unfired++; }
        else {
            fired_faults++;
            assert(rc != 0);
            if (exists("file")) {
                if (nth <= pre) assert(rc == -1);      /* untouched: lookup/resolve */
                assert(btrfs_unlink(NULL, "file") == 0);   /* retry completes */
            } else {
                partial_removals++;
            }
        }
        checked++;
    }
    shapes++;
}

/* rename: insert precedes removal, so a reported failure may leave both names.
 * The retry always converges; a fired fault is never reported as success. */
static void rename_sweep(int dual) {
    assert(fresh(dual));
    assert(btrfs_create(NULL, "src") && btrfs_create(NULL, "probe"));
    assert(btrfs_sync(NULL) == 0);
    unsigned total = dry_reads(2, "probe", "probe2");   /* renames it away */
    assert(total > 0);
    for (unsigned nth = 1; nth <= total; nth++) {
        if (!exists("src")) assert(btrfs_create(NULL, "src"));
        read_calls = 0; fail_read_at = nth;
        int rc = btrfs_rename(NULL, "src", "dst");
        unsigned used = read_calls;
        fail_read_at = 0;
        quiet();
        if (used < nth) { assert(rc == 0 && !exists("src")); unfired++; }
        else {
            fired_faults++;
            assert(rc != 0);
            if (exists("src")) assert(btrfs_rename(NULL, "src", "dst") == 0);
        }
        assert(!exists("src") && exists("dst"));
        assert(btrfs_unlink(NULL, "dst") == 0);
        checked++;
    }
    assert(btrfs_unlink(NULL, "probe2") == 0);      /* dry run renamed it */
    shapes++;
}

/* Hostile but checksum-valid metadata: a short or mistyped inode record must be
 * rejected instead of being acted on from whatever the caller's stack held. */
static void short_inode_record(int dual) {
    assert(fresh(dual));
    assert(btrfs_mkdir(NULL, "dir") == 0);
    assert(btrfs_create(NULL, "dir/f") && btrfs_create(NULL, "solo"));
    assert(btrfs_sync(NULL) == 0);
    uint64_t root = bm.tree_root_lba, cursor = bm.next_free_block;
    uint64_t path[BTRFS_MAX_LEVELS]; int ci[BTRFS_MAX_LEVELS], depth;
    uint8_t blk[BTRFS_NODE_SIZE], save[BTRFS_NODE_SIZE];
    uint64_t parent, ino; int found;
    struct { const char *path; uint64_t ino; } targets[2];
    assert(btrfs_path_resolve("solo", &parent, &ino, &found, NULL, 0) == 0 && found);
    targets[0].path = "solo"; targets[0].ino = ino;
    assert(btrfs_path_resolve("dir", &parent, &ino, &found, NULL, 0) == 0 && found);
    targets[1].path = "dir"; targets[1].ino = ino;
    for (int t = 0; t < 2; t++) {
        assert(tree_descend(root, targets[t].ino, BTRFS_ITYPE_INODE, 0, path, ci,
                            &depth, blk) == 0);
        uint64_t leaf = r64(blk + 24);
        int idx = leaf_find(blk, targets[t].ino, BTRFS_ITYPE_INODE, 0);
        assert(idx >= 0);
        memcpy(save, disk + leaf, sizeof(save));
        uint64_t o, off; uint32_t ty, dd, ds;
        leaf_get(blk, idx, &o, &ty, &off, &dd, &ds);
        assert(ds == INODE_REC_SIZE);
        for (int kind = 0; kind < 3; kind++) {
            memcpy(blk, save, sizeof(blk));
            uint8_t *item = blk + 36 + idx * 28;
            if (kind == 0) w32(item + 24, INODE_REC_SIZE - 1);   /* short */
            if (kind == 1) w32(item + 24, 4);                    /* tiny */
            if (kind == 2) w32(item + 16, 99);                   /* wrong type */
            reseal(blk); memcpy(disk + leaf, blk, sizeof(blk));
            bc_init();          /* the block-device cache still holds the old leaf */
            if (t == 0) {
                assert(btrfs_unlink(NULL, "solo") != 0);
                assert(not_absent("solo"));
            } else {
                assert(btrfs_rmdir(NULL, "dir") != 0);
                assert(not_absent("dir") && not_absent("dir/f"));
            }
            quiet(); checked++;
            memcpy(disk + leaf, save, sizeof(save)); bc_init();
        }
        assert(bm.tree_root_lba == root && bm.next_free_block == cursor);
    }
    /* Restored metadata: the same operations now work quietly. */
    assert(btrfs_unlink(NULL, "solo") == 0);
    assert(btrfs_unlink(NULL, "dir/f") == 0);
    assert(btrfs_rmdir(NULL, "dir") == 0);
    shapes++;
}

/* A malformed (short / inconsistent) directory record makes the emptiness scan
 * an error, not "one more child" and not "empty": rmdir refuses with -EIO. */
static void short_dir_record(int dual) {
    assert(fresh(dual));
    assert(btrfs_mkdir(NULL, "dir") == 0);
    assert(btrfs_create(NULL, "dir/a"));
    uint64_t parent, dir_ino; int found;
    assert(btrfs_path_resolve("dir", &parent, &dir_ino, &found, NULL, 0) == 0 && found);
    assert(btrfs_sync(NULL) == 0);
    uint64_t root = bm.tree_root_lba, cursor = bm.next_free_block;
    uint64_t path[BTRFS_MAX_LEVELS]; int ci[BTRFS_MAX_LEVELS], depth;
    uint8_t blk[BTRFS_NODE_SIZE], save[BTRFS_NODE_SIZE];
    uint64_t off = name_hash((const uint8_t *)"a", 1);
    assert(tree_descend(root, dir_ino, BTRFS_ITYPE_DIR, off, path, ci, &depth, blk) == 0);
    uint64_t leaf = r64(blk + 24);
    int idx = leaf_find(blk, dir_ino, BTRFS_ITYPE_DIR, off);
    assert(idx >= 0);
    memcpy(save, disk + leaf, sizeof(save));
    uint64_t o, f; uint32_t ty, dd, ds;
    leaf_get(blk, idx, &o, &ty, &f, &dd, &ds);
    assert(ds > 16);
    for (int kind = 0; kind < 4; kind++) {
        memcpy(blk, save, sizeof(blk));
        if (kind == 0) w32(blk + 36 + idx * 28 + 24, 8);          /* too short */
        if (kind == 1) w32(blk + dd + 12, ds);                    /* name length */
        if (kind == 2) w32(blk + dd + 8, 42);                     /* unknown type */
        if (kind == 3) w64(blk + dd + 0, 0);                      /* inode 0 */
        reseal(blk); memcpy(disk + leaf, blk, sizeof(blk)); bc_init();
        assert(btrfs_rmdir(NULL, "dir") == -EIO);                 /* fail closed */
        assert(exists("dir"));                                    /* still there */
        assert(bm.tree_root_lba == root && bm.next_free_block == cursor);
        quiet(); checked++;
        memcpy(disk + leaf, save, sizeof(save)); bc_init();
    }
    assert(btrfs_rmdir(NULL, "dir") == -ENOTEMPTY);
    assert(btrfs_unlink(NULL, "dir/a") == 0);
    assert(btrfs_rmdir(NULL, "dir") == 0);
    shapes++;
}

/* A deletion tombstone is not a child: after the last entry is unlinked the
 * directory is genuinely empty and rmdir succeeds. */
static void tombstone_dir(int dual) {
    assert(fresh(dual));
    assert(btrfs_mkdir(NULL, "dir") == 0);
    assert(btrfs_create(NULL, "dir/x") && btrfs_create(NULL, "dir/y"));
    assert(btrfs_unlink(NULL, "dir/x") == 0 && btrfs_unlink(NULL, "dir/y") == 0);
    assert(btrfs_rmdir(NULL, "dir") == 0 && !exists("dir"));
    shapes++;
}

int main(void) {
    const struct blkdev_ops ops = { .read = backend_fault, .write = wr,
                                    .sector_count = capacity, .flush = device_flush };
    assert(blkdev_register("aurafs-namespace-errors", &ops, NULL, 512) == 0);
    for (int dual = 0; dual < 2; dual++) {
        rmdir_nonempty(dual); rmdir_empty(dual); unlink_sweep(dual);
        rename_sweep(dual); short_inode_record(dual);
        short_dir_record(dual); tombstone_dir(dual);
    }
    assert(fired_faults > 0);
    printf("AuraFS M6ap: PASS (%u shapes, %u checked, %u fired faults, %u "
           "past-end, %u post-publication partial removals; rmdir emptiness "
           "fail-closed over a checked scan, unlink/rename report errors, exact "
           "inode records)\n", shapes, checked, fired_faults, unfired,
           partial_removals);
    return 0;
}
