# AuraFS M6ap — fail-closed namespace mutations (rmdir / unlink / rename)

2026-12-02 Europe/Moscow. Base: GitHub `b0f726f` (`M6af-M6an update`) + the
delivered M6ao increment, shipped here as one cumulative patch on clean
`b0f726f` (ao is not upstream yet, so it cannot be assumed present).
No GUI/MM/arch/driver change, no commit, no push. SAME M6, WEAK/reclaim OFF.

## The fail-open this closes

M6ao removed the swallowing visitor from the readdir path and left rmdir as its
last caller. That was not merely cosmetic debt:

- `btrfs_rmdir()` called `tree_visit(...)`, **ignored its result**, and
  `tree_visit_node()` returned 0 when `blk_read()` failed. A directory whose
  metadata could not be read was therefore indistinguishable from an empty one
  and was removed with its children orphaned.
- `dir_slot()` — the collision-chain search used by every insert and remove —
  treated *any* `tree_lookup()` failure as "this name is not present". A read
  error during a chain probe could therefore insert a duplicate name or act on
  a stale view.
- `inode_get()` capped the copy at `INODE_REC_SIZE` but never required the
  record to *be* that long, so a short record left the tail of the caller's
  buffer uninitialised — and `unlink`/`rename` then decided "is this a
  directory?" from those stale stack bytes.
- `inode_update()` results in unlink, rmdir, link and settimes were discarded:
  a failed link-count or timestamp write was reported as success.

## Production interval

1. `tree_lookup_found()` reports a read/validation failure as `-1` and a
   genuinely absent key as `0` with `found = 0`; `dir_slot()` uses it, so an
   unreadable leaf is an error rather than a free name.
2. `inode_get()` requires exactly `INODE_REC_SIZE`; short, long, missing and
   mistyped records fail closed.
3. `btrfs_rmdir()` replaces the unchecked visitor with the checked bounded
   enumeration (`enum_walk`) and a new `count_children()` callback that
   validates record size, name length, name/inode and type and **skips
   zero-length tombstones**, i.e. a deleted child is not a child. A scan
   failure is `-EIO` and removes nothing; a non-empty directory is
   `-ENOTEMPTY`.
4. `inode_update()` is checked in unlink, rmdir, link and settimes and reported
   as `-EIO`.
5. The swallowing `tree_visit_node()`/`tree_visit()` and its `count_dir_children()`
   are deleted — rmdir was the last caller, so no runtime consumer keeps the
   fail-open visitor. `tree_stats()` (diagnostic audit statistics) still reads
   best-effort and is unchanged on purpose.

Behaviour change to call out: rmdir on a non-empty directory used to return the
generic `-1`, which `vfs_wrap_err()` maps to `-ENOENT`; it now returns
`-ENOTEMPTY`. Existing selftests only assert "not 0", and the guest
`aurafsfd` case rmdir's an emptied directory, so nothing in-tree depended on the
old errno.

## Explicit non-claims

No rollback and no atomicity: a *reported* error can still leave a visible
effect — the name already removed (unlink/rmdir after the directory edit was
published and the inode update then failed), both names present (rename inserts
before it removes), or a stale link count/timestamp. The emptiness scan
validates only blocks reachable from the directory being removed: it is not a
fsck, proves nothing about global separator ranges, unique references or leaf
overlap, and a deep/cyclic chain is only bounded, not proven absent. Raw
namespace/attribute mutations and lookups that bypass the driver still require
external serialisation — the admission gate is unchanged. `tree_stats()` keeps
its best-effort read behaviour. Other filesystem drivers are untouched. No
speed, fairness or latency claim, and this is not a POSIX errno audit of the
whole driver.

## Host test

New `tests/unit/test_aurafs_namespace_errors.c` (23rd AuraFS suite, in the test
registry) uses the real driver, cache and backend; only the block callbacks and
the 4 KiB `kmalloc` seam are modeled.
`make build/test_aurafs_namespace_errors && build/test_aurafs_namespace_errors`:
PASS 14 shapes, 112 checked cases, 92 fired faults, 12 permitted
post-publication partial removals, 0 past-end indices.

- Non-empty directory, legacy and dual-checkpoint: for every backend-read index
  of the real rmdir the call must fail, the directory and both children must
  survive, and the root/append cursor must be untouched; indices inside the
  scan are asserted to be exactly `-EIO`. `kmalloc` failure is `-EIO` with the
  directory intact, and a quiet retry then reports `-ENOTEMPTY`, after which
  removing the children lets rmdir succeed.
- Empty directory sweep: a fired fault is never reported as success; a
  post-publication failure is counted as a permitted partial removal and the
  follow-up call is checked against what is actually on disk.
- unlink and rename sweeps: fired faults are never successes; a fault before the
  directory edit leaves the name in place, later ones may leave the file gone or
  both names present, and the retry converges. `pre_reads()` distinguishes the
  lookup-phase failures (which must be `-1`) from the checked-phase ones.
- Hostile but checksum-valid metadata: inode records that are short, tiny or
  mistyped, and directory records that are short, have an inconsistent name
  length, an unknown type or inode 0 — each must make unlink/rmdir fail with
  the objects intact, and each is repaired by restoring the block.
- A deletion tombstone is not a child: after unlinking the last entries rmdir
  succeeds.
- Negative assertions are explicit: rmdir must never report success on a fired
  fault and must never remove a non-empty directory.

## Baseline and six controls

Script `/home/user/m6ap-controls.py`, sources/logs `/home/user/m6ap-negative-*`
(outside the patch, not shipped). Every variant aborts on its intended
assertion (exit 134 / SIGABRT), none hung:

- baseline: the pre-ap (ao) `btrfs.c` → rmdir of the non-empty directory stops
  being `-ENOTEMPTY`;
- rmdir ignoring the scan result → leftover partial effect is observed;
- non-exact inode record → unlink of the corrupted record succeeds;
- `dir_slot` folding a read error into "absent" → a fired fault is reported as
  success;
- `inode_update` fire-and-forget → a fired fault is reported as success;
- scan accepting a short directory record → rmdir returns `-ENOTEMPTY` instead
  of `-EIO`;
- scan counting tombstones → rmdir of the emptied directory fails.

## Validation

All 23 AuraFS suites (m6 … path_readdir, readdir_errors, namespace_errors) run
unsanitized and again under ASan/UBSan (`detect_leaks=0`): 23 + 23 PASS. M5 host
regression PASS. `make iso` PASS. QEMU filesystem cases: `test_btrfs` 31/31,
`test_aurafs_fd` 38/38, `test_aurafs_dual` 19/19, `test_data_volume` 9/9 —
4/4 PASS, 0 failed, including the guest rmdir/unlink/rename shell receipts, so
the `-ENOTEMPTY` change did not disturb them.
`make -k test-unit` still exits 2 at the two INHERITED upstream build failures
(`test_page_cache`: undefined `vfs_ofd_get`/`vfs_ofd_put`; `test_mprotect`:
stale `mprotect_*` API), both reproduced on a clean `b0f726f`; nothing was
excluded from the tree. Excluding exactly those two, 235/235 remaining unit
binaries build and pass. `check_plan_tables` OK with `--selftest 8/8`,
`check_test_registry` 249 cases, `check_build_hygiene` OK, whitespace diff
clean; `check_width_sweep` reads 72 against 69 on both this tree and clean
`b0f726f` (inherited, not raised). Production `vfs.c` + `btrfs.c` freestanding
clang compile 8/8 (x86_64/i386 `-malign-double`/RV64/A64), compile-only and
without `-Werror` because `btrfs.c` carries the inherited `leaf_rebuild`
`-Wunused-function` warning on clean `b0f726f` as well.
Local toolchain: pinned Rust 1.98.0 with the three bare-metal targets, clang 19,
nasm, qemu 10, xorriso, mtools, ovmf. Logs `/home/user/m6ap-*` outside the patch.

## Remaining

Raw namespace/attribute mutation and lookups that bypass the driver (no
admission, no external serialisation), registry/FD/OFD concurrent
unlink/close/reuse, complete VFS/OFD/ports/background/shared-scratch lifetime,
mount-time/global fsck depth, transactional namespace edits (rollback), and any
auth/EXACT/GC/speed claim stay open. `tree_stats()` remains best-effort.
Delivered as a cumulative patch on clean `b0f726f` containing M6ao + M6ap.
