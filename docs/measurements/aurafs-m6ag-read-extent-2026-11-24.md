# AuraFS M6ag — live/snapshot data extent errors are not sparse holes

2026-11-24 Europe/Moscow. GitHub HEAD checked unchanged:
`69e6cd4f1dbc1b9b8ca9dc8c3f1323e93dd50b76` (upstream M6u–M6ae).
Restore clean checkout, cleanly apply delivered M6af, save baseline index/patch.
No commit/push, upstream GUI preserved. SAME lifecycle phase, M6 IN PROGRESS,
WEAK/reclaim OFF. Project-pinned Rust1.98/toolchain restored after snapshot.

## Bounded change

M6af fixed writer lookup but documented remaining read/snapshot extent_get
error-as-hole: a failed tree_lookup returned0 LBA, which btrfs_read_at served
as zero bytes with SUCCESS. That can fabricate contents of a real data extent
instead of returning an IO/metadata error.

Move af's existing extent_find_at definition before read code; common
btrfs_read_at now uses its explicit status. BOTH public btrfs_ops.read and
snapshot_read use this exact common function. Only successful metadata descent
and absent key is a hole. Failed descent/read, invalid leaf count, out-of-range
record data, short/long record, invalid payload length or zero-LBA record
returns error. Snapshot passes captured root to exact lookup, never live root.
No writer helper semantic change. Legacy statusless extent_get_at/get remain
ONLY inspection/self-test locators, not file data read/write paths. Source
callsite inspection confirms data paths use exact status.

No on-disk/extents/syscall/callback ABI change, no new allocation or traversal
scan. This is not full metadata fsck/auth, validation of every node/owner/type/
namespace/key ordering, adversarial-corruption safety or universal path error
propagation. Snapshot path resolution can separately map underlying path
lookup faults to not-found; it does not become a successful fabricated zero
DATA extent via this helper. Other raw metadata/namespace operations remain
outside covered admission unless externally serialized.

## Error and buffer contract

Preserve inherited negative return convention on admitted read error (driver
currently generic-1; VFS may normalize it). If previous chunks were copied,
caller buffer prefix MAY already be changed; no full buffer rollback or new
partial-success count convention. Failed metadata chunk is not memset to zeros.
Buffer is not trustworthy as a successful complete read after negative result.
Genuine holes zero, EOF/count0, NULL validation and clamp behavior unchanged.
Busy refusal before vnode/token/output/cache/IO still covered by old guards;
no new caller ownership/authentication or VFS atime/offset lifetime proof.

Read can change cache/verification stats. Tests do not claim cache rollback or
that failed reads always leave entire output unchanged. No backend durability,
power-cut transaction, recovery/migration/repair/retirement/reuse/GC or speed
claim. WEAK/reclaim OFF remains.

## Exact driver tests

`make build/test_aurafs_read_extent && build/test_aurafs_read_extent`: PASS.
Actual driver/admission/cache/blkdev, not modeled file-read implementation.
Reuse ae fixture and explicitly scoped cache API fault wrappers.

18 shapes,132 checked failure receipts across legacy/v2:

- Dense4-extent and sparse data/hole/data files, both live and snapshot paths.
  Pin OLD tree, change live first byte, verify all read bytes use correct root.
- Exhaustive read API fault positions in each successful read. Every injected
  fault must return negative, not positive zero-filled count. Clear fault and
  quiet retry returns exact expected bytes. Root/size/cursor/token unchanged,
  no write API queue/backend-write attempts in these clean-read fixtures.
  These injections are CACHE API errors, not power/device tear simulation.
- Target second extent metadata lookup AFTER first payload chunk copied:
  negative return, correct first chunk, entire remaining output still sentinel.
  Test dense and genuine-hole second chunk, both live/snapshot. No full buffer
  rollback claim. On genuine holes, a lookup ERROR must still fail, while a
  successful absent key zeros the gap.
- EOF/zero-count/NULL/count UINT64_MAX clipping checked on both paths. Release
  pins and remount with fresh vnode; live data/hole bytes still exact.
- Malformed checksummed fixture records:8-byte,24-byte, wrong payload length,
  zero data LBA. Public live read fails without touching first output chunk.
  Pin malformed root, restore valid live root in FIXTURE ONLY, good snapshot
  and live read work but malformed snapshot still fails. Proves captured-root
  separation; no invalid root switching added to production.
-150 extents force distinct metadata leaves. Verify extent target's leaf differs
  from inode's leaf. Sync/clear clean cache, fail actual BACKEND read of target
  extent leaf, public live/snapshot read at last data offset must fail, output
  sentinel stays, fault counter proves backend seam reached. Inode/path can be
  read successfully. Clear fault, retry returns correct nonzero data byte.
  This is actual backend READ error, not a claimed write/persistence fault.

132 includes104 exhaustive cache API positions,8 dedicated partial-prefix
faults,16 malformed-record live/snapshot failures and4 actual backend leaf
faults. Shapes18 includes8 dense/sparse public lanes,8 malformed configurations,
2 multileaf backend setups. No new forced SMP guest race claim.

### Fixture timing correction, including M6af historical target

Initial prefix fixture assumed one metadata call per lookup and injected at
path_reads+4. It failed prefix assertion: root+leaf takes TWO reads, so fault
was still before first payload. Final fixture MEASURES path/inode/extent descent
cache calls, then targets first metadata read of next extent after actual first
data read. Positive/sanitizer/negative runs use correction. No production code
changed to accommodate timing.

Inspection also exposed M6af's targeted overwrite read#2 was actually INODE
leaf, not extent as its comment claimed. Correct inherited write_gap fixture:
measure full inode_get reads, inject at following call (first extent descent).
M6af's EXHAUSTIVE API fault sweep was separate and remains valid; targeted
receipt is strengthened here, not retroactively claimed correct. Same14 shapes/
88 failures continue PASS. Prior measurement files remain historical records;
this correction supersedes inaccurate single-read seam descriptions.

### Baseline plus four negative controls

All intended assertions exit134, not timeout:

- Saved M6af driver: injected extent failure becomes successful hole, expected
  negative return assertion fails.
- Swallow exact lookup error into lba0: same assertion fails.
- Use live root instead of captured root for extent lookup: snapshot expected
  bytes assertion fails after live first-byte update.
- Reject every true hole in READ only: sparse successful-count assertion fails.
- Remove shared extent record validation: malformed live expected-error fails.

Sources/logs outside patch `/home/user/m6ag-negative-*`. No broken control code
shipped. These controls do not establish arbitrary-corruption safety.

## Regressions and guest scope

Final full make test-unit PASS.14 ASan+UBSan suites PASS (detect_leaks=0):
aurafs_m6, power, open_gate, snapshot_gate, audit_gate, sync_gate, read_gate,
write_gate, open_exclusive, truncate_gate, path_truncate, truncate_tail,
write_gap, read_extent (aurafs_ prefix for all). M5 host regression PASS.
Sanitized admission stress17124 writer successes, no fairness/speed conclusion.

Pinned Rust1.98 ISO PASS; QEMU btrfs30/30, dual-v2 19/19, FD21/21, data9/9.
All final processes exit0. Optional unit skips: TCC/libtcc1 spike/SH5c, unbuilt
w32a4_cxx, m32 ABI, actual RV64/AArch64 execution (compile-only fallback).
Plan negative selftest prints inherited stale GUI opener numbers by design;
main checker/selftest PASS. Residue checker42/doctored-tree selftest PASS.
Logs m6ag-unit.log,14 m6ag-aurafs_*-sanitize.log, m6ag-m5.log, m6ag-iso.log,
m6ag-{btrfs,dual,fd,data}.log outside patch.
Registry249, width448/449 +69/69 +cross0 +asm27/27, plan/diff checks PASS.
Inherited P418+Q512=930 crash-model cases are NOT new read-error durability proof.

NO new guest fault injection receipt: actual QEMU suites are regressions of real
kernel reads, snapshots are host kernel-API tests, data-extent IO faults forced
in exact HOST driver/cache. Do not label those faults as guest SMP/backend
faults. Host multileaf read-failure test separately uses actual RAM backend.
Logs outside patch `/home/user/m6ag-*`.

## Delivery and open phase

Main af+ag cumulative against clean69e6cd4 OR ag-only incremental over already
applied af, not both. Deliver .patch.xz and raw patch. Both clean apply/check,
changed bytes/modes and compressed roundtrip/hash verified. Upstream
M6u–M6ae already included, do NOT reapply older9e09e6b cumulative.

Only data extent error-as-hole gap closed here. Raw namespace/attributes/other
lookup/stat/readdir and complete pointer/VFS/OFD/ports/background/shared-scratch
lifetimes remain open; no full error/namespace/fsck/auth/reclaim/phase closure.
No commits/pushes. SAME M6 phase, WEAK/reclaim OFF.
