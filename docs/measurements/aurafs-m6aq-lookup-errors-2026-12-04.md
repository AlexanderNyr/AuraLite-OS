# AuraFS M6aq — checked point lookups, lookup error ≠ absent, insert-only names

2026-12-04 Europe/Moscow. Base: GitHub `e7c020e` (`M6ao, M6ap update, G1a/G1b
fix`), which carries M6ao + M6ap exactly, so M6aq ships as an incremental only.
No GUI/MM/arch/driver change outside `kernel/fs/btrfs.c`. SAME M6, WEAK/reclaim
OFF.

## The fail-opens this closes

M6ao made the **listing** path validate every block it loads, and M6ap made the
namespace mutations tell "absent" from "unreadable" inside `dir_slot()`. Three
paths kept trusting what they were given:

1. **Point lookups trusted the block layout.** `tree_descend()`, used by every
   `tree_lookup()`, `tree_lookup_found()`, `tree_insert()`, the batched edit
   path and `extent_find_at()`, only checked the SHA-256 trailer and magic. The
   trailer is an unkeyed digest: anyone who can supply a disk image (USB stick,
   a crafted `/data` image) re-seals hostile bytes trivially. With a
   checksum-valid block, `leaf_nslots()`/`root_nptrs()` (up to 2³¹) drove the
   binary searches far outside the 4 KiB buffer, and an item's `doff`/`dsz`
   drove `tree_lookup()`'s `memcpy` far outside it. Host reproduction on
   `e7c020e`: a single resealed leaf with `doff = 0x7ffff000` → **SEGV in
   `tree_lookup` (btrfs.c:515)** under ASan, from a plain `inode_get()`.
2. **`btrfs_path_resolve_at()` folded a lookup error into "absent".** When
   `dir_slot()` failed on the final component, the resolver fell through to the
   not-found branch and returned success with `found = 0`. `btrfs_create()` and
   `btrfs_mkdir()` then created a fresh inode and called `dir_insert()`, whose
   own `dir_slot()` (now succeeding) found the **existing** name and
   `tree_insert()` overwrote it. Host reproduction on `e7c020e`, one transient
   read fault per call:
   - `create("keep")` on an existing file → **success, inode 2 → 3**, the old
     contents orphaned (2/2 fired positions);
   - `mkdir("d")` on an existing directory with a child → **subtree orphaned**
     (2/2 fired positions).
3. **Names were overwrite-on-insert.** `dir_insert()` replaced an existing equal
   name unconditionally, which also made:
   - `btrfs_link(a, b)` with an existing `b` → **rc 0, `b` silently replaced**;
   - `btrfs_rename(a, a)` → the entry was written over itself and then
     removed: **rc 0 and the file was gone**;
   - rename onto a different inode → replaced whatever was there: a directory by
     a file, a non-empty directory (subtree orphaned), with no link-count change
     for the replaced inode, and a directory could be moved into its own
     subtree (detached cycle).

Two smaller gaps in the same paths: `btrfs_read_at()` (live and snapshot reads)
copied the inode record with a cap but no exact-size check — the same stale-stack
class M6ap closed for `inode_get()` — and the resolver descended through any
entry, so `create("file/x")` produced a directory record under a regular file.

## Production interval

1. **`node_load(lba, blk, end)`** — the M6ao `enum_load` rules, moved ahead of
   the tree code and shared: address in `[BTRFS_FIRST_FREE, end)`, node-aligned,
   header self-LBA equals the address, type `BT_ROOT`/`BT_LEAF` only,
   `1 ≤ nptrs ≤ 125` / `nslots ≤ 144`, every child pointer bounded and aligned,
   every item's data inside `[item table end, BTRFS_CSUM_OFFSET)`, strictly
   ascending keys. `enum_load` is gone; readdir, `enum_inode`, `enum_walk` and
   rmdir's scan call `node_load` directly (behaviour unchanged).
2. **`tree_descend()`** loads every level with `node_load(…, tree_end())`, where
   `tree_end()` is the append cursor (every live or snapshot block was appended
   below it). Depth stays bounded by `BTRFS_MAX_LEVELS`, so a cycle is refused
   within the bound.
3. **`path_reload()`** — CoW re-parenting in `tree_insert()` (both the split and
   the in-place branch) and in the batched edit path used to `blk_read()` each
   path node a second time and index it with the remembered child slot. The
   reload is now checked again (a device can return different bytes the second
   time), must still be `BT_ROOT`, and the remembered index must exist in it.
4. **`inode_get_at(root, ino, rec)`** requires exactly `INODE_REC_SIZE`;
   `inode_get()` wraps it and `btrfs_read_at()` (live + snapshot) uses it.
5. **Resolver: error ≠ absent.** `btrfs_path_resolve_at()` returns `-1` when
   `dir_slot()` fails, for the final component as well as intermediate ones; a
   matched record that is not a well-formed live entry (length, inode 0) is an
   error, not a vacancy; and only a `BTRFS_FT_DIR` entry can be descended
   through.
6. **Insert-only names.** `dir_put(…, replace)` behind `dir_insert()`: an
   existing equal name is `-EEXIST` unless the caller explicitly replaces. Only
   rename replaces.
7. **`btrfs_link()`** resolves the destination: existing → `-EEXIST`.
   `btrfs_path_parent()` had no caller left and is deleted.
8. **`btrfs_rename()` decides its destination** (order stays insert-then-remove,
   so a reported failure may leave both names and a retry converges):
   - same entry (same parent, same name): POSIX no-op, `0`;
   - another name of the *same* inode — exactly what an interrupted rename
     leaves — is rewritten and the old name removed, link count untouched (so
     M6ap's convergence contract holds);
   - a different inode: file over directory `-EISDIR`, directory over file
     `-ENOTDIR`, non-empty directory `-ENOTEMPTY` (checked `enum_walk` scan,
     `-EIO` on failure); otherwise replaced, and the replaced inode's link count
     is dropped (directory → 0), reported as `-EIO` on failure, no rollback;
   - a directory into its own subtree (`d` → `d/sub`, component-wise with
     repeated slashes collapsed; `d` → `dx` is allowed): `-EINVAL`;
   - a failure of the old-name removal after the new name was published is now
     `-EIO` (was the generic `-1`); the destination's vnode-cache entry is
     evicted as well as the source's.

Behaviour changes to call out: link onto an existing name is `-EEXIST` (VFS
`vfs_link` already refused that case before reaching the driver, so only
driver-direct callers and the fault path see a difference); rename onto itself
no longer deletes the file; rename type mismatches / non-empty directory /
own-subtree are refused instead of destroying data; a path through a regular
file resolves to an error instead of a free name. Lookup I/O errors keep the
driver's generic `-1` (VFS maps it to `ENOENT`) — the *decision* changed, the
errno did not; this is not a POSIX errno audit.

## Explicit non-claims

No rollback and no atomicity: rename may still leave both names after a
reported failure, and link/unlink/rmdir/rename may leave a published edit with a
failed inode update, as in M6ap. `node_load` validates only the blocks on the
path actually walked: it is not a fsck and proves nothing about global separator
ranges (a child's keys lying inside its parent's separator interval), unique
references, leaf overlap or cross-item consistency; a cycle is bounded, not
proven absent. The subtree check is path-based: aliasing through symlinks or
mounts is not considered (directories cannot be hard-linked here). The replaced
inode of a rename is not reclaimed (reclaim stays OFF). Raw namespace/attribute
mutations and lookups that bypass the driver still require external
serialisation; admission is unchanged. `tree_stats()` stays best-effort.
Other filesystem drivers are untouched. No speed, fairness or latency claim.

## Host test

New `tests/unit/test_aurafs_lookup_errors.c` (24th AuraFS suite, in
`UNIT_TESTS`), real driver, cache and backend; only the block callbacks and the
`kmalloc` seam are modelled. `make build/test_aurafs_lookup_errors &&
build/test_aurafs_lookup_errors`:

`AuraFS M6aq: PASS (14 shapes, 40 hostile checksum-valid blocks x 8 ops, 62
fired + 16 past-end faults, 32 refusals, 36 converged renames)`

- **Hostile leaf**, legacy and dual: 9 resealed shapes on the leaf holding the
  target inode — `nslots` 145 and 2³¹−1, `doff` 0x7ffff000, `dsz` 4096, data
  over the item table, data inside the digest, keys out of order, wrong
  self-LBA, wrong block type. For each, resolve must be an *error* (not absent),
  and read, create, mkdir, unlink, rename, link and stat must all refuse with
  the live root unchanged; restoring the block restores everything.
- **Hostile interior node** (multi-level tree): `nptrs` 0, 126, 2³¹−1, child past
  the cursor, unaligned, 0, beyond the volume, all children pointing at the node
  itself (cycle), keys out of order — same 8 operations, same assertions.
- **Error ≠ absent under faults**: `create`/`mkdir`/`link` onto existing names
  with a read fault injected at every index of the refusing call (plus two past
  the end): never success, inode and contents of the existing file, directory
  and its child unchanged.
- **Insert-only**: `dir_insert` of an existing name is `-EEXIST` with the root
  unchanged; `link` onto an existing name is `-EEXIST` (contents and link counts
  unchanged); a fresh link works; nothing resolves, creates, links or renames
  beneath a regular file.
- **Rename rules**: self-rename (also `//a`) for a file and a directory is a
  no-op; file over file replaces and the replaced inode drops to 0 links;
  `-EISDIR`, `-ENOTDIR`, `-ENOTEMPTY`, `-EINVAL` (`d` → `d/sub`, `d/deep/x`)
  each leave both sides intact; `d` → `dx` (prefix, not subtree) works;
  directory over an empty directory works; two names of one inode converge
  without a link-count change.
- **Rename-over-file fault sweep**: at every read index the destination always
  holds the old or the new inode (never nothing); a fired fault is never a
  success; a leftover source converges on retry.
- **Exact read record**: short and tiny inode records make both the live read
  and a snapshot read fail; restoring the block restores both.

### Negative control on `e7c020e`

The same test, compiled against the unmodified `e7c020e` `btrfs.c`, section by
section (ASan/UBSan): `hostile_leaf` and `hostile_node` fail at "resolve must be
an error"; `create_over_existing` fails at "never success"; `insert_only` at the
`-EEXIST` assertion; `rename_semantics` because `rename(a, a)` deleted `a`;
`read_exact_record` because the short record was read successfully.
`rename_replace_sweep` also passes on `e7c020e` — it is a guard for the new
replace path, not a detector of an old bug. The standalone reproduction
(`create`/`mkdir` replacement, `link` replacement, `rename(a,a)` deletion,
`doff` SEGV) is quoted in the first section.

### Existing suite adjusted

`test_aurafs_namespace_errors` (M6ap) `short_inode_record`: its "item type 99"
shape breaks the leaf's key order, which the checked descent now refuses for
**every** lookup through that leaf — so `exists()` (which maps errors to 0) no
longer sees the object. The invariant the test protects is "not removed"; the
assertion is now `not_absent()` (resolvable *or* an honest error, never a
vacancy), and the existing post-restore unlink/rmdir still prove the objects
survived. Its counts move to 116 checked / 96 fired because rename now resolves
its destination.

## Cost (host, not a speed claim)

`/home/user/m6aq/bench.c` (outside the patch): 50 files + 100 directories on
the 8 MiB fixture, `-O2`, best of 5 inner runs, 3 process runs each.
resolve + 4-byte read: `e7c020e` 31.0–31.5 µs/op, M6aq 31.8–32.1 µs/op
(≈ +2 %, the per-block key-order pass); mkdir: 160.9–163.3 vs 161.7–163.8 µs/op
(noise). Host CPU, the RAM fixture and the verify cache dominate; no QEMU or
device number is claimed.

## Validation

- All 24 AuraFS suites unsanitized via `make -k test-unit` and the new and
  touched ones (lookup_errors, namespace_errors, readdir_errors, path_readdir,
  readdir_gate) again under ASan/UBSan (`detect_leaks=0`): PASS.
- `make -k test-unit`: **exit 0** (the G1a/G1b repairs in `e7c020e` made the
  whole unit suite green; nothing excluded).
- M5 host regression `tests/btrfs/test_m5_host.sh`: PASS.
- `check_test_registry` 249 cases, `check_plan_tables` OK,
  `check_build_hygiene` OK, `git diff --check` clean.
- Production `btrfs.c` freestanding clang compile with `-Werror` (plus the
  kernel's own `-Wno-unused-function`, which covers the inherited
  `leaf_rebuild` warning) for x86_64, i386 `-malign-double`, RV64 and A64: 4/4.
- `make iso`: PASS, no warning from `btrfs.c`.
- QEMU filesystem cases (`IL_TIMEOUT_SCALE=2`): `test_btrfs` 31/31,
  `test_aurafs_fd` 38/38, `test_aurafs_dual` 19/19, `test_data_volume` 9/9 —
  4/4 PASS, so the guest create/rename/unlink/rmdir receipts are unaffected by
  the insert-only and rename-destination rules.
- Toolchain: Rust 1.98.0 with the three bare-metal targets, clang 19, nasm,
  qemu, xorriso, mtools, ovmf. Logs `/home/user/{unit,build_iso,it}_m6aq.log`
  outside the patch.

## Remaining

Global separator-range/fsck depth at mount, transactional (rolled-back)
namespace edits, reclaim of a rename's replaced inode, symlink/mount
aliasing in the subtree check, the generic `-1` errno for lookup I/O errors,
`tree_stats()` best-effort reads, raw-bypass serialisation/admission for raw
mutations, registry/FD/OFD unlink-close-reuse and the complete VFS/OFD/ports/
background/shared-scratch lifetime stay open; no auth/EXACT/GC/speed claim.
