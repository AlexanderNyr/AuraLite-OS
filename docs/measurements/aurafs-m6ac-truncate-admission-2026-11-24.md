# AuraFS M6ac — public truncate and admitted O_TRUNC dispatch

Date: 2026-11-24 (Europe/Moscow). GitHub HEAD rechecked:
`9e09e6b52f791c7ef24ba8661a8931c1e65d443f`. Continue on ported M6u–M6ab.
Keep upstream GUI code/plan/entry and M6ab's disclosed residue registration
repair. No commit/push. SAME lifecycle phase, M6 IN PROGRESS, WEAK/reclaim OFF.

## Contract

Public driver .truncate now takes exclusive lifecycle admission before vnode
validation through all extent/inode edits and size updates. Every normally
returning success/error releases. Busy returns EBUSY before body/cache/device
access. Make quiescent NULL vnode fail safely as well. No I/O spinlock,
blocking queue, fairness or bounded-progress claim.

O_TRUNC in vfs_open ALREADY holds exclusive admission; recursively calling
public .truncate would self-refuse. Add optional INTERNAL vfs_ops.truncate_open
for the held body. VFS passes its actual stack guard into the open body and
uses vfs_open_truncate_admitted: require vnode's exact ops pointer in acquired
guard set, then invoke held callback WITHOUT reacquire/release. Guard remains
held until outer body's error or OFD ref publication. Public path still calls
public gated .truncate. Other drivers keep old public fallback; absent hooks
retain existing no-op O_TRUNC behavior. Type/access/permission checks stay in
VFS. Reject held-hook registration without paired enter/leave and unwind.

This is a TRUSTED kernel callback/context contract, not authentication or a
stale-vnode/epoch validity check. Directly calling truncate_open, forging or
copying stale guard context is unsupported. A gate bit alone is NOT evidence
of thread ownership. Helper rejects missing/empty/foreign/ended guard objects;
normal guards come from the wrapper's bounded boot-stable mount-table scan.
No dynamic mount synchronization or per-thread reentry framework is added.

Kernel struct vfs_ops grows; existing Makefile dependencies rebuild kernel
and unit consumers. No userspace ABI/disk format/checkpoint-policy change.
Snapshot/read/write/sync/audit/open admission remains as previously bounded.

## Important non-goals

Truncate still publishes INTERMEDIATE roots while dropping extents, before
vnode size update. Existing tree_visit / trunc_drop_extent error propagation
is weak (some lower-level failures can be ignored); this step does NOT fix
that, make mutation transactional, certify rollback or add a new fail-closed
truncate guarantee. Admitted errors can alter cursor/root/cache/media.
Only BUSY is side-effect-free. Covered readers are excluded, but unguarded
namespace/stat/readdir/attribute callbacks can still race unless externally
serialized. This is not an all-operation shared-scratch proof.

Raw vnode validity before entry remains caller-owned. In particular the
standalone VFS path-truncate lookup-to-driver-call interval is NOT gated by
this change: a driver lease cannot repair a stale pointer acquired earlier.
O_TRUNC's open interval is covered by its full acquired guard. No complete
VFS/OFD/port/background lifetime, safe retirement/reuse, GC, migration/repair,
EXACT durability or speedup claim.

## Host test and timing correction

`make build/test_aurafs_truncate_gate && build/test_aurafs_truncate_gate`: PASS.
Actual btrfs/cache/blkdev with two entry lanes: public truncate and exact
VFS-context/held dispatch with MODELED open body/OFD publication. Kernel VFS
permissions/FD allocation are not executed by the host model.

For legacy/v2 x public/open:

- Prepare patterned two-extent OLD file and sync before dropping clean cache.
- Pause at first real backend metadata read, normal and injected failing read.
  Busy public truncate/NULL truncate, read/write/sync, remount, open and every
  snapshot/audit call preserve known mount/pool/registry/history/scratch,
  sentinel outputs/tokens, cache counters and zero EXTRA backend probes/reads/
  write attempts/FLUSH. First-body prior effects are not described as zero.
- For late pause, interpose fs_write_block ONLY IN TEST, forwarding to actual
  cache unchanged. Pause at a queued metadata write AFTER an observed first
  intermediate root transition. Assert cursor advanced/root changed while
  vnode size is still OLD; gate must remain exclusive. This is a cache queue
  seam, NOT a claimed device write or persistence barrier.
- Initial fixture assumed queue #2 meant root publication. A leaf+parent edit
  disproved that assertion. Final pause keys on ACTUAL intermediate-root change,
  not fixed queue count. Production cache/driver semantics were not changed to
  accommodate timing. All final positive/control/sanitizer runs use correction.
- Early read failure returns error with initial root/size intact for this
  tested pre-edit fault. Late test is success-only; no claim that arbitrary
  late lower-level faults reliably propagate or roll back. All normal returns
  release gate, corrected public truncate succeeds, OLD snapshot bytes survive,
  public live read returns EOF and sync works.
- Repeat late pause with NO snapshot and zero vnode refs: admission ALONE
  refuses remount. Open lane publishes modeled ref before releasing guard;
  M6u owner scan then blocks remount until final ref drop. Quiet init advances
  epoch; obtain fresh vnode, read empty file. 16 total forced pauses.
- NULL/directory public errors release. Fake-driver dispatch probe verifies
  held callback/error rather than public fallback, retains lease through error
  return, then releases outer guard. Missing pair registration (also after an
  acquired pair), NULL/empty/foreign/ended guard reject; legacy callback and
  no-hook behavior preserved. Existing exclusive-open host model now calls
  the same admitted helper instead of raw truncate inside its lease.

Pause wait has a 30-second assertion deadline. Host scheduling/counters are
not kernel-SMP, TSan, arbitrary-device, progress or all-truncate atomicity proof.

## Negative controls

All final mutants terminate by intended assertion (134), NOT timeout:

1. Bypass public truncate gate: busy-truncate assertion fails.
2. Drop admission after inode read, before edits: exclusive-state assertion
   fails at late queue pause.
3. Route held callback through public fallback: fake-driver route/error probe
   fails immediately, before threaded waits (real AuraFS would self-EBUSY).

Sources/logs outside patch: `/home/user/m6ac-negative-{bypass,early-drop,route}*`.
No broken control code shipped as production driver.

## Actual guest O_TRUNC and regressions

Extend userspace aurafsfd on disposable /data image: create TRUNC payload,
open O_RDONLY|O_TRUNC and verify payload unchanged (existing behavior), then
open O_RDWR|O_TRUNC, fstat size zero/read EOF, write/read AFTER and cleanup.
This is REAL kernel VFS open/driver dispatch, not modeled host permissions or
OFD code. Gate asserts all three new receipts; failures/exit status remain
checked. Not a forced concurrent userspace truncate/remount race.

- Full make test-unit PASS.
- Ten ASan+UBSan suites PASS: aurafs_m6, power, open_gate, snapshot_gate,
  audit_gate, sync_gate, read_gate, write_gate, open_exclusive, truncate_gate
  (each prefixed aurafs_; detect_leaks=0).
- P418 + Q512 = 930 bounded crash cases; M5 host regression PASS. No new
  truncate-crash model cases or power-loss atomicity claim added.
- ISO PASS. Hardened QEMU btrfs 30/30: exactly two genuine clean receipts and
  two each inherited lifetime/admission receipts plus NEW direct-busy truncate
  seam. Owned-fixture cleanup and FAIL/INCONSISTENT rejection retained.
- Initial dual-v2 run FAIL 17/19: all O_TRUNC checks and program exit 0
  occurred, but shell prompt did not return by 240s, so later queued commands
  did not run. Cause NOT established; not silently treated as success. Fresh
  separate retry passed, without source/harness/timeout changes. First log
  retained `/home/user/m6ac-dual.log`, retry `m6ac-dual-retry.log`.
- QEMU retry dual-v2 19/19 (also runs updated aurafsfd), FD 15/15 (three NEW O_TRUNC
  receipts), /data persistence 9/9.
- Registry 249, width (448/449 casts, 69/69 includes, cross-arch 0,
  asm-files 27/27), plan tables, residue checker/selftest and diff --check PASS.
- Optional skips: TCC/libtcc1 spike/SH5c, m32 ABI, RV64/AArch64 execution,
  unbuilt w32a4_cxx.exe. Not execution coverage.

Logs outside patch: `/home/user/m6ac-{truncate,build,open,m6,unit,iso,btrfs,dual,
fd,data,m5}.log` and ten `m6ac-aurafs_*-sanitize.log` files. No throughput claim.

## Delivery

Main cumulative on clean 9e09e6b includes ported M6u–M6ab and M6ac. Incremental
M6ac requires 9e09e6b plus already-ported M6u–M6ab. Choose ONE, not both. Clean
apply/check and all changed-file bytes/modes equality verified. No commits/
pushes. SAME phase: namespace/attribute/lookup/metadata and complete pointer/
OFD/port/background/shared-scratch ownership remain open. M6/reclaim unchanged.
