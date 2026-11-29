# AuraFS M6x — whole-audit lifecycle admission

Date: 2026-11-24 (Europe/Moscow). GitHub HEAD rechecked before work and
packaging: `f41968996c03f87ab3acf3b359f1b93850981e68`. Local continuation on
delivered M6u+M6v+M6w. No assistant commit/push. M6 IN PROGRESS, WEAK/reclaim OFF.

## Contract and boundaries

Public aurafs_reachability_audit now acquires EXCLUSIVE admission on the same
BSS lifecycle gate as init, snapshot APIs and VFS-open handoff. Acquire before
validation, state access, allocation and caller output changes; hold across
cache-visible checkpoint read, live/snapshot/history root collection, ALL
traversal I/O, success-only report publication and error cleanup. All normally
returning paths release the gate. Busy returns -EBUSY before body execution;
even NULL calls may return busy before the usual invalid-input result.

Use private aurafs_snapshot_roots_held INSIDE the held audit: calling public
roots would recursively fail EBUSY. Snapshot registry cannot change through
covered snapshot APIs after enumeration while the audit traverses its tokens.
This closes that lifecycle interval, not arbitrary concurrent mutation of the
filesystem. Other audit calls, snapshots, VFS-open handoffs and init refuse
until audit returns. No spinlock held over I/O, new wait queue, fairness or
bounded-progress promise. No traversal policy/limits, on-disk or user ABI change.

Ordinary/raw/port operations and background lifetimes remain externally
serialized, including raw write/sync/lookup/read and shared scratch usage.
The audit is STILL diagnostic, NOT an authorization to reclaim unreferenced
blocks or evidence of the durable checkpoint image. No root retirement,
free-space reuse, GC, migration, repair, EXACT or speed claim.

## Host test

`make build/test_aurafs_audit_gate && build/test_aurafs_audit_gate`: PASS.
Actual btrfs driver, buffer cache and RAM blkdev; actual audit, not a modeled
body. Run legacy and opt-in dual-v2:

- Build OLD!/snapshot/NEW! fixture and sync before clearing the fixture cache.
- Open-reader lease and synthetic exclusive lease each make audit(report/NULL)
  return EBUSY. Sentinel report, mount/pool/registry/history/scratch fingerprints,
  cache counters and backend probe/read/write-attempt/FLUSH counts unchanged.
- Pause a real audit pthread IN backend read: first at cache-visible super,
  BEFORE snapshot root enumeration; second at live metadata root DURING tree
  traversal, after root collection. Repeat both stages with normal and injected
  failing read: 8 pinned-audit pauses total over both formats.
- While paused: report remains unpublished; deny other audit, init(0/-1),
  VFS-open admission and every snapshot API (including exact alias release).
  Preserve immutable token originals, sentinel outputs and exact driver state;
  no EXTRA backend I/O during refusal (the paused audit's own prior request
  is not described as zero I/O).
- Resume: successful report's named fields match quiescent reference; failing
  read leaves byte-exact original report. Corrected retry succeeds and gate
  returns to zero. Internal snapshot enumeration must not self-refuse.
- Release all snapshots and keep every vnode vfs_refs zero. Pause another
  traversal in each format: admission ALONE must refuse remount, with no
  persistent owners as a fallback explanation (2 additional pauses).
- OOM, NULL, synthetic unmounted and history-overflow refusals leave gate zero;
  unchanged report, successful corrected audit and quiet epoch-advancing init.

Backend-pause wait asserts after a 30-second deadline instead of hanging if a
regression returns early. Host pthread/atomic interleaving is NOT kernel
scheduler/SMP, TSan, arbitrary device or all-filesystem-operation proof.

Initial success-report memcmp failed because struct aurafs_reachability has
unspecified padding; report assignment need not publish deterministic padding.
Compare named fields on SUCCESS. Byte-exact sentinel checks remain mandatory
where the API must not touch output (busy/error), and all final runs pass.
No driver semantic change was made to hide that test-oracle issue.

## Negative controls

- Bypass public audit acquisition/release: expected assertion failure at
  `aurafs_reachability_audit(&report) == -EBUSY`.
- Release exclusive admission immediately after snapshot enumeration: expected
  assertion failure that the gate is exclusive while paused DURING traversal.

Both final mutants exit by assertion (134), not timeout. Sources/logs outside
patch: `/home/user/m6x-negative-{bypass,early-drop}-{driver,history,test}.c`
and corresponding `.log` files. This specifically checks whole-interval
ownership rather than a superficial registry-only critical section.

## Regression receipts

- Full make test-unit: PASS.
- ASan+UBSan aurafs_m6, aurafs_power, aurafs_open_gate,
  aurafs_snapshot_gate and aurafs_audit_gate: PASS (`detect_leaks=0`).
- P418 + Q512 = 930 bounded modeled crash cases; M5 host regression: PASS.
- ISO build: PASS. Hardened QEMU btrfs: 25/25, exactly two genuine clean
  receipts and two each live-owner/open/snapshot/NEW audit-admission receipts;
  existing owned-fixture cleanup and FAIL/INCONSISTENT rejection retained.
- QEMU dual-v2 opt-in 19/19; real userspace FD 12/12; /data persistence 9/9.
  New guest seam holds reader/exclusive admission and checks busy report
  preservation. It is sequential, NOT a concurrent userspace remount/open race.
- Registry 249, width (448/449 casts, 69/69 includes, cross-arch 0,
  asm-files 27/27), plan tables and git diff --check: PASS.
- The inherited open-gate sanitizer stress run observed writer successes=0;
  try-only admission deliberately has no fairness/progress promise. That run
  does NOT prove writer progress or stress overlap; deterministic admission
  tests separately force the exclusive paths.
- Optional full-unit skips remain explicit: host TCC/libtcc1 spike/SH5c,
  m32 ABI, RV64/AArch64 execution and unbuilt w32a4_cxx.exe. Not coverage.

Logs outside patch: `/home/user/m6x-{audit,m6,unit,iso,btrfs,dual,fd,data,m5}.log`
and five `m6x-aurafs_*-sanitize.log` files. No throughput claim.

## Delivery

Two alternatives: cumulative M6u–M6x on clean f419689, or incremental M6x on
f419689 plus delivered M6u–M6w. Do not apply both. Both verified by clean
apply/check and changed-file bytes/modes equality. No commits or pushes.
M6 and the SAME lifecycle phase remain open; all-operation ownership/quiescence
and shared-scratch work must precede safe retirement/reuse.
