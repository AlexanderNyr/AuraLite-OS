# AuraFS M6ah — public driver stat admission and staged result

2026-11-24 Europe/Moscow. GitHub HEAD rechecked unchanged:
`69e6cd4f1dbc1b9b8ca9dc8c3f1323e93dd50b76`. Continue delivered af+ag in current
working checkout (directory still named m6ag). Save prerequisite index/patch.
Upstream GUI unchanged, no commits/pushes. SAME M6 phase IN PROGRESS,
WEAK/reclaim OFF. No format opt-in/mount-validation policy change.

## Contract and exact scope

Public AuraFS .stat previously used common metadata scratch with NO admission.
Acquire existing exclusive lifecycle gate BEFORE vnode/output validation; keep
through lookup, field preparation and result copy. Every normally returning
success/error releases. Busy EBUSY precedes input/output/cache/backend access.
Public stat under existing open/other covered lease deliberately refuses;
no recursive-owner bit shortcut or new held-stat callback.

Private held body now checks NULL vnode/output/fs_data safely, reads inode,
constructs complete local vfs_stat, copies it ONLY on success. Ordinary admitted
negative return leaves caller output unchanged instead of old eager clearing.
This does NOT mean memcpy/storage publication is atomic or that caller can
concurrently access output; storage and pointer validity remain caller-owned.
Arbitrary faults/signals midway through copy are not a rollback contract.
Stat performs no filesystem write, append/root publication or device barrier.

Read exact inode length locally:65-byte output capacity detects oversized
record even though tree_lookup clips to capacity, require fixed64 bytes before
field decode. Reject short/long records, preventing stat from decoding missing
uninitialized bytes. Other inode_get consumers are NOT rewritten. Existing
metadata range/type/ordering/trust assumptions still apply: not complete inode
fsck, malicious metadata/auth/corruption safety or universal error propagation.
No new heap/scan/callback-layout/syscall/disk-format ABI or performance claim.

### Explicit remaining lifetime gaps

Driver interval ONLY. VFS path stat still resolves borrowed vnode BEFORE
invoking .stat: that lookup-to-call interval is NOT fixed by a driver gate.
Cached fstat, default VFS vnode-field stat, symlink/lstat paths and raw
namespace/attributes/lookup/readdir are NOT generally guarded by this change.
A stale vnode acquired before entry cannot be repaired by acquiring admission
later. Raw callbacks still require external serialization. Complete VFS/OFD/
ports/background/shared-scratch ownership remains open. No all-operation mutex,
queue/fairness/progress bound, retirement/reuse/reclaim/EXACT or M6 closure.

## Host deterministic test

`make build/test_aurafs_stat_gate && build/test_aurafs_stat_gate`: PASS.
Actual production .stat/held body, cache, blockdev. Backend read pause invokes
real RAM read then waits; error variant returns IO error after wait. Forwarding
memcpy test seam wraps actual production result-copy call, pausing just before
or just after actual copy. It does NOT model stat implementation or modify
production copy semantics. No pause added to production driver.

16 forced pauses: legacy/v2 x snapshot-pinned/no-owner x four cases:

1. First backend metadata read, normal return.
2. Same read, injected backend error return.
3. Local result ready, BEFORE caller-output copy (caller sentinel intact).
4. AFTER result copied but before copy returns (correct output already visible
   in test after condition-variable synchronization; gate STILL writer).

During each pause:

-Stat owns exclusive gate through IO/result publication. File has zero OFD refs;
 no-owner lane has no snapshot registration, so OPERATION GATE ALONE refuses
 remount/init. Pinned lane also covered. Both init prefer modes tested.
-Competing stat (including NULL vnode/output) EBUSY without touching output.
 Read/write/truncate/sync/open enter, snapshot create/read/roots/release/alias,
 audit all EBUSY. Known mount/pool/registry/history/scratch fingerprint, output/
 token/report sentinels, cache counters unchanged, zero EXTRA capacity probes/
 backend reads/write attempts/FLUSH for refused attempts. Admitted first IO is
 NOT claimed absent. Does not fingerprint arbitrary external state.
-Join releases gate on success/error; only successful result published. Error
 output sentinel preserved. Quiet stat retry returns correct file type/mode/
 size/inode/atime/mtime, snapshot release/sync succeed.

Additional errors: NULL vnode/output, NULL fs_data, missing inode, short8-byte
and oversized65-byte inode records (explicit checksummed FIXTURE roots only).
Error output and lease preserved/released as appropriate; restore valid fixture
root and stat works. Directory stat correct; sync/remount/fresh vnode stat
correct. No dynamic mount, stale pointer, caller-buffer-race or kernel-SMP proof.

## Baseline and negative controls

Saved ag driver +5 mutants all exit134 at intended assertion, NOT timeout:

-Baseline ag: public stat ignores existing lease; busy result assertion fails.
-Bypass stat gate: same assertion fails.
-Release immediately after acquire: metadata-pause exclusive-state fails.
-Release before result copy: pre-copy exclusive-state fails.
-Clear caller output before acquisition: busy output-sentinel assertion fails.
-Ignore inode record size: malformed-record expected-error/output check fails.

Sources/logs `/home/user/m6ah-negative-*` outside patch. No broken controls in
production deliverable. Test pause deadline30s, control executable timeout60s.

## Actual guest scope

Two new aurafsfd receipts use libc stat -> SYS_STAT -> VFS -> AuraFS .stat on
empty regular fixture and /data mount directory. These are path STAT, not
cached fstat masquerading as driver test. Existing FD/O_TRUNC/shrink-grow/gap/
marker/remount checks retained. Add kernel sequential busy receipt under open
lease, requiring output/root/cursor unchanged; hardened btrfs gate requires
receipt twice, once per genuine self-test. This is sequential compiled-kernel
admission evidence, NOT a forced concurrent guest remount/stat race. Host test
is where backend/publication pauses occur.

## Validation

Full make test-unit PASS;15 ASan+UBSan suites PASS (detect_leaks=0):
aurafs_m6, power, open_gate, snapshot_gate, audit_gate, sync_gate, read_gate,
write_gate, open_exclusive, truncate_gate, path_truncate, truncate_tail,
write_gap, read_extent, stat_gate (aurafs_ prefix for all). M5 host PASS.
Sanitized admission stress20000 writer successes, no fairness/speed conclusion.

Pinned Rust1.98 ISO PASS. QEMU btrfs31/31 (new repeated busy-stat receipt),
dual-v2 19/19 (runs updated actual FD test too), FD23/23 (two path-stat receipts),
data9/9. All final processes exit0. Optional unit skips: TCC/libtcc1 spike/SH5c,
unbuilt w32a4_cxx, m32 ABI, actual RV64/AArch64 execution (compile-only fallback).
Plan negative selftest prints inherited stale GUI opener numbers by design;
main checker/selftest PASS. Residue checker42/doctored-tree selftest PASS.
Logs m6ah-unit.log,15 m6ah-aurafs_*-sanitize.log, m6ah-m5.log, m6ah-iso.log,
m6ah-{btrfs,dual,fd,data}.log outside patch.
Registry249, width448/449 +69/69 +cross0 +asm27/27, plan/diff checks PASS.
Inherited P418+Q512=930 bounded crash cases add NO stat durability or whole-FS
atomicity guarantee. Logs `/home/user/m6ah-*` outside patch.

## Delivery

Main af–ah cumulative on clean69e6cd4 OR ah-only over already-applied af+ag,
not both. Upstream M6u–M6ae already included. Deliver compressed .patch.xz and
raw patch. Both clean apply/check, all changed bytes/modes and compressed
roundtrip/hash verified. No commit/push. Same phase remains open, WEAK/reclaim OFF.
