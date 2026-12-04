# AuraFS M6ao — runtime readdir error propagation and checked enumeration

2026-12-02 Europe/Moscow. GitHub advanced to
`b0f726ff6f0f737c3a73db263f45dcb775a3f74d` (`M6af-M6an update`), which imports
the delivered af–an series byte-identically (all 39 files compared). Nothing
delivered so far had to be re-applied; this increment is ao-only on top of that
commit. No GUI/MM/arch/driver/buffer-cache change, no commit, no push. SAME M6,
WEAK/reclaim OFF.

## Production interval

am/an left one explicit debt in the runtime listing path: `tree_visit_node`
swallowed `blk_read` failure into a zero result, so a directory could report
*empty success* after a failed metadata read, and a failed inode-record read
left `st_size` 0 in an otherwise "successful" entry — a listing that lies is
worse than a listing that fails. M6ao removes that behaviour for readdir only.

Readdir now runs its own checked traversal in `kernel/fs/btrfs.c`:

- `enum_load()` reads one block and validates it before any item is trusted:
  address inside `[BTRFS_FIRST_FREE, captured end)`, block alignment, block
  within the captured append end, header LBA equal to the requested LBA,
  header type in {BT_ROOT, BT_LEAF}, item/pointer count within
  `MAX_LEAF_ITEMS`/`MAX_NODE_PTRS`, strictly increasing key order, per-item
  payload offset/size inside the leaf payload area, and — for interior nodes —
  every child address checked and aligned. `blk_read` still performs the
  existing magic and SHA-256 verification.
- `enum_inode()` looks up the referenced inode on the captured root with the
  same checks (bounded to `BTRFS_MAX_LEVELS`, 8 frames) and requires the record
  size to be exactly `INODE_REC_SIZE`; a missing/short/oversized record is an
  error, never `size=0`.
- `enum_walk()` is a bounded DFS over heap frames (`BTRFS_MAX_LEVELS` node
  frames, `AURAFS_MOUNT_MAX_STEPS` steps, no recursion, no per-entry stack
  growth) that distinguishes "buffer full" (positive callback result, ordinary
  truncation at the caller's cap) from "error" (negative). Root and append end
  are captured once per call, so a concurrent append cannot make the walker
  read past what it validated.
- `dir_emit()` keeps the am contract (in-place copy into the caller's array,
  no rollback) but now validates before publishing beyond the copy: zero-length
  collision tombstones are skipped, short records, empty/over-long names,
  embedded NUL or `/`, unknown type and inode 0 are rejected, the inode record
  is read with `enum_inode()` and its size copied; a failing entry aborts the
  listing.

`btrfs_readdir_held()` maps any traversal failure to `-EIO` and no longer
returns a count. `btrfs_readdir()`'s admission interval, argument priority
(NULL vnode, non-directory, `max <= 0`, NULL output) and the VFS routing added
in am/an are unchanged. Legacy `tree_visit_node` is untouched for its other
callers (rmdir and the mount-time auditor), so no unrelated consumer changed
behaviour.

Explicit non-claims: a negative listing may leave an already-copied prefix and
one partially initialized failing entry in the caller's buffer (no rollback, no
atomic publication, no caller-buffer ownership). Validation is local to the
blocks reachable from the listed directory — it is NOT a full fsck, does not
prove global separator ranges, unique metadata references, leaf-overlap
freedom, or cross-item type consistency. Width/cap semantics: once the caller's
cap is filled the walker stops at the next live entry without validating it,
which is truncation, not error. A cycle or an over-deep interior chain is
rejected only when the depth bound is reached; nothing proves absence of
aliasing elsewhere in the tree. Raw namespace/attributes mutations that bypass
the driver still require external serialization.

## Exact-function host test

`tests/unit/test_aurafs_readdir_errors.c` (new, included in the FS test
registry) reuses the real driver, cache, backend and `btrfs.c`; only the
block-device read/write callbacks and the 4 KiB `kmalloc` failure seam are
modeled. `make build/test_aurafs_readdir_errors && build/test_aurafs_readdir_errors`:
PASS 8 shapes, 420 checked faults.

- Shapes: legacy and dual-checkpoint volume × empty / single entry / 80 entries
  (multi-leaf), plus the malformed-metadata shape for both volumes.
- For every cache-API read index of a real listing (both cap=100 and cap=1),
  the injected failure must return `-EIO` — never a zero/partial success — and
  must not change the root, the append cursor, the backend write count or the
  flush count. The untouched retry afterwards must still produce the exact
  expected dirent array (count/order/name/type/inode/size).
- `kmalloc` failure (zero reads performed), a genuine backend root read fault
  and the same after `sync` + remount are all `-EIO` with unchanged state, then
  a quiet retry succeeds.
- Checksum-valid hostile metadata: item count above the leaf limit, payload
  offset into the checksum trailer, payload size past the block, name length
  disagreeing with the record, empty name, `/` in a name, inode 0, unknown
  type, inode record short/long, inode item type mismatch, interior node with a
  cycle, wrong block type, pointer count above the limit and a child pointer at
  the append cursor. Each is `-EIO` with no admission state, cache or device
  write changed; each is repaired by restoring the block and listing again.
- Negative assertions are explicit: the failing call must not return `0`, and
  the referenced file's size must not be reported as 0 — the am behaviour is
  precisely what these assertions reject.

Two older suites were corrected where they had been encoding the old debt:
`test_aurafs_readdir_gate.c` and `test_aurafs_path_readdir.c` asserted the
swallowed-IO convention (root read failure → success with only the modeled
mount entry). They now assert `-EIO` and that the VFS mount append is skipped,
with the stale comments/receipt strings rewritten to describe the checked
behaviour. No other assertion was relaxed.

## Baseline and five additional controls

Script `/home/user/m6ao-controls.py`, sources/logs `/home/user/m6ao-negative-*`
(outside the patch; not shipped). Every variant aborts on an intended assertion
(exit 134 / SIGABRT), none hung:

- baseline: pre-ao `btrfs.c` from `b0f726f` → `readdir(...) == -EIO` fails;
- swallow walk error (`return e.count`) → same assertion fails;
- inode-read failure tolerated as size 0 → same assertion fails;
- allocation failure returns success → `-EIO && read_calls == 0` fails;
- cap-full treated as error → legit `cap=1` count assertion fails (guards
  against over-correcting truncation into failure);
- `/`-containing name accepted → malformed-metadata assertion fails.

## Validation

22 FS suites (m6 through path_readdir, plus the new readdir_errors) each run
unsanitized and again under ASan/UBSan with `detect_leaks=0`: 22+22 PASS. M5
host regression PASS. `make iso` PASS (dual ISO built). QEMU integration
filtered to the filesystem cases, run without competing build load:
`test_btrfs` 31/31, `test_aurafs_fd` 38/38, `test_aurafs_dual` 19/19,
`test_data_volume` 9/9, 4/4 PASS, 0 failed. `test_perf_smoke` 52/44 PASS on an
idle host; an earlier run of the same case while a `-j6` unit build was
saturating the sandbox missed its 75 s `perf-gate-end` pattern, which is a
host-load artifact, not a listing regression — recorded rather than hidden.

`make -k test-unit` still exits 2 at two INHERITED upstream build failures:
`test_page_cache` (undefined `vfs_ofd_get`/`vfs_ofd_put`) and `test_mprotect`
(stale `mprotect_update_vma_range`/`mprotect_remap_present_pages` API). Both
reproduce identically on a clean `b0f726f` checkout, so they are not ao work and
were NOT excluded from the tree — no ratchet, MM or GUI file was touched.
Excluding exactly those two targets, 234/234 remaining unit binaries build and
pass (0 failures, 0 skips). `check_plan_tables` PASS with `--selftest 8/8`,
`check_test_registry` 249 cases registered, `check_build_hygiene` OK, whitespace
diff clean. The `check_width_sweep` ratchet reads 72 direct x86_64 includes
against 69 on BOTH this tree and a clean `b0f726f`; inherited, not raised.
Production `vfs.c` + `btrfs.c` freestanding clang compile 8/8
(x86_64/i386 `-malign-double`/RV64/A64) for both files; compile-only, not non-x64
runtime evidence. That check runs without `-Werror` because `btrfs.c` carries an
inherited `-Wunused-function` warning for `leaf_rebuild` on clean `b0f726f` too —
the warning is left visible, not silenced. Logs `/home/user/m6ao-*` and
`/home/user/m6ao-*-{iso,integration,unit,production}*.log` outside the patch.

## Remaining and delivery

Only the driver/runtime listing interval is closed: enumeration errors now
propagate, records reachable from the listed directory are validated and the
observed size is real. Still open: raw namespace/attribute mutation and lookups
that bypass the driver, registry/FD/OFD concurrent unlink/close/reuse, complete
VFS/OFD/ports/background/shared-scratch lifetime, mount-time and global fsck
depth, and any auth/EXACT/GC/speed/fairness claim. Legacy `tree_visit` consumers
kept their own (unchecked) behaviour **at this step**; M6ap
(`docs/measurements/aurafs-m6ap-namespace-errors-2026-12-02.md`) closes that —
the visitor and its last caller are gone. WEAK/reclaim OFF, SAME M6, no phase
closure.

Delivered as the ao-only incremental patch on clean `b0f726f` (xz), the
previous af–an cumulative is already upstream and must not be re-applied on top
of it.
