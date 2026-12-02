# AuraFS M6ai — VFS path-stat lookup-to-result admission

2026-11-24 Europe/Moscow. GitHub HEAD checked unchanged:
`69e6cd4f1dbc1b9b8ca9dc8c3f1323e93dd50b76` (upstream through ae).
Restore clean checkout + delivered af–ah cumulative; save baseline index/patch.
No commit/push, GUI unchanged. SAME lifecycle phase, M6 IN PROGRESS,
WEAK/reclaim OFF. Tool environment restored with project-pinned Rust1.98.

## Specific ah gap closed

Driver .stat admission starts AFTER VFS already borrowed vnode from resolver.
It cannot make an earlier invalidated pointer safe. Now VFS vfs_stat acquires
existing bounded hooked-mount guard BEFORE resolve_path and retains it through
callback/default result copy/error handling. Reuses same boot-stable/quiescent
mount table policy as open/path truncate; exact pair aliases deduplicate.
Conservative scope may EBUSY unrelated/reentrant stat. No fairness/queue bound.

NULL output still returns EFAULT BEFORE guard or lookup (old priority). Missing
path returns ENOENT after unwinding guard. NULL vnode ops now EINVAL, not crash.
Other error wrapping and legacy nonnegative returns preserved. Default vnode
fields/default modes remain same, computed in local result then copied under
guard. Generic unhooked driver may still modify output on error as before;
this function does NOT promise output rollback for every filesystem.

Extract EXACT production entrypoint into vfs_stat_path.h, included at original
vfs.c location after resolver/error helpers. No second implementation. Header
is rebuild dependency for all kernel object architecture variants. Host tests
supply modeled resolver/mount/error seams; they do not execute full resolver,
symlink registry, credentials, syscall marshalling or real kernel scheduling.

## Explicit held callback, not recursive public stat

Append INTERNAL vfs_ops.stat_held. AuraFS registers private body already used
by public .stat wrapper. Public driver .stat remains independently admitted;
VFS path body uses vfs_stat_admitted with actual acquired guard. Require exact
vnode ops pointer in acquired set before calling held callback; NULL/empty/
foreign/ended guard rejects EINVAL. No gate-bit-as-thread-owner shortcut.

Reject stat_held without BOTH open hooks during mount scan, unwind earlier
pairs and refuse before lookup. Validation also applies to other guard users
(open/path truncate), rather than silently ignoring malformed registration.
No public-hook requirement for held-only driver beyond stated paired lease
contract; absent held hook retains old public callback dispatch. Absent both
stat callbacks retains vnode-field default behavior.

Trusted context only until wrapper end; NOT authorization, authentication,
per-thread recursive ownership, malicious forged/copied stale context or epoch
validation. Raw held-callback calls are unsupported. Internal ops layout grows,
so rebuild kernel/test consumers. Existing vfs.h + new header dependencies force
that; no disk/syscall/userspace-stat-layout/format/permissions-policy change.

## Host exact-function test

`make build/test_aurafs_path_stat && build/test_aurafs_path_stat`: PASS.
Reuse ah real driver/cache/backend and forwarding result-copy seam, excluding
its main only.24 pauses:

-legacy/v2 x pinned/no-owner x lookup, first backend metadata read success,
 same read error, pre-driver-output copy, post-driver-output copy:20.
-legacy/v2 x pre/post DEFAULT copy for an unhooked unrelated target:4. Real
 AuraFS mount lease still held, demonstrating conservative fallback interval.

During pause gate is writer; file has zero OFD refs. No-owner lane has no pin,
so operation admission ALONE refuses both init prefer modes. Competing VFS stat
returns EBUSY BEFORE resolver count advances, output sentinel unchanged; NULL
output remains EFAULT/no lookup. Direct stat/open/read/write/truncate/sync and
snapshot create/read/release refuse. Known fingerprint/cache/probe/backend IO
unchanged for BUSY attempts, output/token/input sentinels preserved. Admitted
first IO is not described as zero. Existing ah suite covers additional audit/
snapshot-roots/aliases and public driver error paths separately.

Join releases on success/error; quiet stat retry, pin release, sync/remount and
fresh lookup/stat work. Failed AuraFS metadata read does not publish output.
Result checks and publication use actual driver copy; memcpy is not an atomic
storage primitive or permission for unsynchronized caller access before return.

Fake-driver tests cover held route rather than public route, ENOSPC unwind,
exact alias dedup, NULL/empty/foreign/ended guards, malformed pair both alone
and after earlier acquisition, EFAULT priority even with malformed table,
missing path/NULL ops, legacy -1->EIO and positive17/zero return, default FILE/
DIR modes and explicit mode/uid/gid/size/inode/nlink/blocks/timestamps.

## Baseline + five controls

All fail intended assertion134, NOT timeout:

-ah VFS function (no prelookup guard): exclusive-state check fails at lookup.
-Remove new guard: same check fails.
-Route held callback through public stat: expected success fails (self-EBUSY).
-Release immediately after acquiring: lookup exclusive-state fails.
-Release before default copy: fallback publication exclusive-state fails.
-Accept unpaired stat_held: malformed-registration expected-error/no-lookup
 assertion fails instead of unwinding before resolver.

Sources/logs outside patch `/home/user/m6ai-negative-*`.30s pause deadline,
60s control timeout. No broken controls shipped. Existing ac/ad/ah fixtures
remain intact except ah main guard for reuse; all existing scenarios rerun.

## Actual guest scope

Existing real libc STAT regular-file/directory receipts now exercise new VFS
held dispatch; they would self-EBUSY if routed through public AuraFS stat.
Add missing-path -> successful directory-stat retry (real error unwind), and
unrelated root-filesystem stat (legacy/default path preserved). Existing FD/
O_TRUNC/shrink-grow/sparse-gap/marker/remount checks retained. Actual guest is
SEQUENTIAL, not forced SMP lookup/remount interleaving. Forced resolver/output
pauses are host exact-function tests with explicit modeled resolver/mount seams.

## Validation

Full make test-unit PASS;16 ASan+UBSan suites PASS (detect_leaks=0):
aurafs_m6, power, open_gate, snapshot_gate, audit_gate, sync_gate, read_gate,
write_gate, open_exclusive, truncate_gate, path_truncate, truncate_tail,
write_gap, read_extent, stat_gate, path_stat (aurafs_ prefix for all). M5 host
regression PASS. Sanitized admission stress19062 writer successes; no fairness,
speed or bounded-progress conclusion.

Pinned Rust1.98 ISO PASS. QEMU btrfs31/31, dual-v2 19/19 (runs updated actual
FD program too), FD25/25 (two new missing-retry/root stat receipts), data9/9.
All final processes exit0. Optional unit skips: TCC/libtcc1 spike/SH5c, unbuilt
w32a4_cxx, m32 ABI, actual RV64/AArch64 execution (compile-only fallback).
Plan negative selftest prints inherited stale GUI opener numbers by design;
main checker/selftest PASS. Residue checker42/doctored-tree selftest PASS.
Logs m6ai-unit.log,16 m6ai-aurafs_*-sanitize.log, m6ai-m5.log, m6ai-iso.log,
m6ai-{btrfs,dual,fd,data}.log outside patch.
Registry249, width448/449 +69/69 +cross0 +asm27/27, plan/diff PASS.
Inherited P418+Q512=930 crash cases are not a new stat power/durability proof.
Logs `/home/user/m6ai-*` outside patch.

## Remaining phase and delivery

Path vfs_stat interval closed ONLY among covered operations. Initial symlink/
lstat registry paths, cached fstat/default helpers outside this function, raw
namespace/attrs/other lookups/readdir and complete pointer/VFS/OFD/ports/
background/shared-scratch ownership remain open. Raw bypassing mutations can
still race unless externally serialized. No full stat-family/fsck/auth,
transactional persistence/EXACT/safe retirement/reuse/GC/speed or phase closure.

Main af–ai cumulative on clean69e6cd4 OR ai-only over already-applied af–ah,
not both. Upstream through ae already included. Deliver .patch.xz/raw patch;
both clean apply/check, all changed bytes/modes and compressed roundtrip/hash
verified.
No commits/pushes. SAME M6 phase open, WEAK/reclaim OFF.
