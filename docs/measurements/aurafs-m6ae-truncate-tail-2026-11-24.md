# AuraFS M6ae — CoW truncate tail and checked private-root publication

Date2026-11-24 Europe/Moscow. GitHub HEAD checked unchanged
`9e09e6b52f791c7ef24ba8661a8931c1e65d443f`. Continue on M6u–M6ad.
No commit/push, SAME lifecycle phase, M6 IN PROGRESS, WEAK/reclaim OFF.

## Workspace restoration

Prior working directory again lacked .git/fs sources. New clean clone m6ae;
M6ad cumulative also absent after restore, so restore using preserved M6ac
cumulative plus preserved M6ad incremental. Both applied cleanly. Save full
prerequisite index/patch before ae edits. No speculative recreation of ad.
Upstream GUI unchanged. Restore clang/LLD/LLVM,NASM,QEMU,xorriso/mtools and
project-pinned Rust1.98.0 plus required x64/RV/A64 targets. Fix execute mode of
persisted rustup tool (not repo). Do NOT use unsupported newest Rust or alter
GUI lint/source. Environment log outside patch m6ae-tools.log.

## Bug and bounded fix

M6ad's real guest assertion exposed old data after AFTER -> shrink2 -> grow5:
AFTER reappeared instead of AF plus three zeros. Existing shrink dropped ONLY
fully out-of-range extent records; partial extent payload remained untouched.
Read clips to inode size, but subsequent extension made those bytes visible.
This defect was reproduced on the saved pre-ad driver, both legacy/v2. The
historical ad report remains unchanged as a record; this receipt supersedes
its unresolved-truncate status, not unrelated lifetime/semantic gaps.

New truncate computes cutoff=min(old_inode_size,new_size). Walk ORIGINAL tree,
never private edited tree while enumerating. For matching extents:

- Validate fixed extent record length/alignment/payload length.
- Drop extent records starting at or beyond cutoff on PRIVATE root.
- For partial cutoff extent, read/verify data and type; if tail has nonzero
  bytes, allocate NEW data block, zero remaining payload, checksum/queue it,
  insert a NEW extent record on private root. Already-zero tail needs no CoW,
  but its data read still must succeed. No in-place old block writes.
- Insert changed inode on private root; only then publish bm.tree_root_lba
  and both vnode sizes. Existing admission covers this entire body.

Using min also sanitizes an old pre-fix hidden tail on GROWTH of that file.
No migration/repair-on-mount/volume sweep or format change; old snapshots keep
their old bytes and inode sizes. Extent record format still fixed16 bytes with
DATA_PAYLOAD length. No new syscall/callback ABI or permissions-policy change.

### Error and resource contract

Old tree_visit returns empty success on read errors and original truncate
ignored remove errors. Do NOT rely on it for this operation: add truncate-only
checked iterative DFS. Heap holds8 node frames (~33KiB); cap4194304 loop
iterations, validate node types/count bounds and item data ranges, refuse
excess depth/steps/read/OOM. Walk reads all metadata (not just target inode's
branch). Other legacy tree_visit callers are UNCHANGED. This is not full
fsck, proof of sorted/unique/namespace consistency, anti-malicious metadata,
complete cycle detection or bounded wall-clock/IO latency. Existing mount
validation/serialization assumptions still apply. Allocation/limits may newly
refuse a truncate, including growth. No speed claim.

Propagate remove/data/insert/read/heap failures. Live root and vnode sizes
remain OLD for checked failures; snapshots' referenced bytes remain untouched.
This is RUNTIME PRIVATE PUBLICATION, NOT transactional persistence. Cursor,
verification stats, dirty cache and backend may change on failure. Partial
private blocks become append-only garbage; cursor NEVER rolls back, no reuse/
reclaim. Buffer-cache success is a queue acknowledgment, backend write errors
may be deferred/weakly propagated as previously documented. No arbitrary-device
error, power-cut atomicity, exact durability or no-writes-on-error claim.

Raw namespace/attributes/other lookups/stat/readdir can bypass admission unless
externally serialized. No all-operation/scratch/OFD/port/background lifetime
closure. No special forged-context/epoch authentication. M6 still open.

### Remaining old-file write-gap caveat

This fixes truncate and subsequent writes after a SUCCESSFUL fixed shrink.
An untouched old file with a pre-fix hidden tail can still expose it through
legacy sparse WRITE without a normalizing truncate first: existing writer
copies old extent without clamping its tail to inode EOF. No mount-time
normalization is added. Separate writer gap/old-volume correctness work remains;
do not generalize this receipt into all old-file gap confidentiality.

## Tests

`make build/test_aurafs_truncate_tail && build/test_aurafs_truncate_tail`: PASS.
Actual driver/cache/blkdev, deterministic cache API fault shims clearly scoped.

16 shape runs across legacy/v2:

- patterned three extents plus short fourth; truncate at0,1,payload-1,payload,
  payload+1,last-byte; grow across former extents and beyond original EOF.
- OLD snapshot before shrink and CUT snapshot after; old bytes unchanged,
  cut snapshot size/prefix unchanged after growth, live tail zeros.
- sync/remount with fresh vnode, same-size truncate, later write beyond cut
  boundary leaves gap zero. Partial boundary LBA changes (CoW not in-place).
- sparse hole at boundary followed by removed data extents, growth all zero.
- seed exact pre-fix state (inode size2, extent AFTER) using internal fixture;
  growing returns AF+zeros (on-demand truncate normalization).
-150 extents force multi-leaf walk/removal, grow/read all blocks, sync.

68 injected failure cases:

- Each cache API read position(20) and write position(11) in successful shrink,
  both formats:62 cases. Shim returns error BEFORE actual cache API at chosen
  call; NOT a claimed backend/persistence fault. Correctly names fault domain.
- Heap OOM and allocation ENOSPC both formats:4 cases.
- Actual backend read failure on last metadata child in150-extent tree, after
  earlier private edits consumed append space, both formats:2 cases. Clear
  clean cache first; failure must propagate, live root/size remain OLD, cursor
  advanced allowed, quiet retry succeeds. Detects old read-as-empty hazard.

For each API fault: admission released, live root and both sizes unchanged,
OLD live bytes and snapshot still read; disable fault and retry shrink/grow,
zero tail verified. No state/cache/cursor equality claim on ADMITTED failure.

### Updated inherited pause fixtures

M6ac/M6ad tests formerly REQUIRED an intermediate live-root change to locate a
late queue seam. That behavior is exactly what ae removes. Keep real forwarding
cache shim but now pause on queue#2 and require root STILL initial while cursor
advanced; size remains old. No fixture pretends queue#2 is final publication or
device IO. Both inherited suites PASS after update. Their old evidence files
remain historical observations; private publication invariant supersedes them.
M6ad resolver/stamp seams still modeled, production exact function unchanged.

### Four negative controls

All terminate at intended assertion134, NOT timeout:

1. Skip tail zero: zero-tail byte assertion fails.
2. Write old LBA in place: CoW LBA-change assertion fails.
3. Publish after first private removal: late-read failure old-root invariant
   fails after intermediate edits.
4. Swallow checked traversal read failure: late-read expected-error assertion
   fails (old tree_visit behavior must NOT leak into new walk).

Sources/logs outside patch `/home/user/m6ae-negative-*`.

### Real userspace receipt

Restore EXACT zero-fill assertion that FAILED ad: using libc SYS_TRUNCATE on
/data/m6ac-trunc after writing AFTER, shrink2 then grow5, read AF+three zeros.
Explicit fourth path-truncate receipt required by FD gate. Keep shrink,
missing-error/unwind, empty, actual O_TRUNC, program exit/marker/remount gates.
This is actual kernel VFS/driver, sequential, not a forced kernel-SMP race.

## Regression results

Final full make test-unit PASS. Twelve ASan+UBSan suites PASS
(detect_leaks=0): aurafs_m6, power, open_gate, snapshot_gate, audit_gate,
sync_gate, read_gate, write_gate, open_exclusive, truncate_gate, path_truncate,
truncate_tail (aurafs_ prefix for all). M5 host regression PASS. Sanitized open
stress19936 writer successes, no fairness conclusion.

Pinned Rust1.98 ISO PASS. QEMU btrfs30/30, dual-v2 19/19, FD19/19, data9/9;
all final processes exit0. Formerly failing actual shrink/grow zero-tail receipt
present in both legacy FD and recovered dual-v2 userspace runs. Optional full
unit skips: TCC/libtcc1 spike/SH5c, unbuilt w32a4_cxx, m32 ABI, actual RV64/
AArch64 execution (compile-only fallback). These are NOT execution coverage.
Plan negative selftest prints inherited stale GUI opener line numbers by design;
main checker/selftest PASS. Residue checker42 + doctored-tree selftest PASS.
Registry249, width448/449 +69/69 +cross0 +asm27/27, plan and diff checks PASS.
No extra crash-model cases: inherited P418+Q512=930 do NOT prove truncate power
atomicity. Logs outside patch `/home/user/m6ae-*`.

## Delivery / closure

Cumulative on clean9e09e6b OR ae incremental on already applied M6u–M6ad, not
both. Both clean apply/check and all changed-file byte/mode equality verified. Preserve GUI,
format opt-in/required mount validation policy, no commits/pushes. No automatic
legacy migration/retirement/reuse/GC/EXACT/speed. SAME M6 lifecycle phase remains
open; raw namespace/attribute/other lookup/stat/readdir and complete pointer/
OFD/ports/background/scratch ownership plus old-file WRITE gap still pending.
