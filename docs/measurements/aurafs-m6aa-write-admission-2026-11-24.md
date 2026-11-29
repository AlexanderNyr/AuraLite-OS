# AuraFS M6aa — driver CoW-write lifecycle admission

Date: 2026-11-24 (Europe/Moscow). GitHub HEAD rechecked before work and
packaging: `f41968996c03f87ab3acf3b359f1b93850981e68`. Continue locally on
delivered M6u–M6z. After suffix z use aa; this is the SAME M6 lifecycle phase,
not M6 completion. No assistant commit/push. IN PROGRESS, WEAK/reclaim OFF.

## Contract

Driver .write takes exclusive admission on the shared BSS lifecycle gate
BEFORE vnode/buffer validation. Hold through old metadata/extent reads, new
data allocation/queueing, private edit/record staging, private tree edits,
final live-root and vnode-size publication and normal return. Every normally
returning error/success/zero result releases. Conflicting init, VFS-open
handoff, snapshot/audit/checkpoint-sync/file-read/file-write return -EBUSY
before body, caller input, cache or device access. No I/O spinlock, waiting
queue, fairness, wait-free or bounded-progress promise.

Make NULL-vnode handling safe inside the held body as well (historically it
was dereferenced first). Other valid-call semantics unchanged. No on-disk
format, user ABI, publication-order or durability-class change.

Only .write is covered. Truncate, namespace and attribute hooks remain raw;
some run INSIDE VFS-open's reader lease. Simply adding a nested exclusive
wrapper to those hooks would make a covered open refuse itself. They still
need appropriate admission/ownership design, including shared scratch among
concurrent opens. Raw vnode/input lifetime before entry and VFS timestamps,
OFD offsets/O_APPEND placement, page-cache/mmap handling and metadata after
return remain caller-owned. No whole VFS write/pwrite/append transaction,
stale-pointer repair or all-operation/kernel-SMP synchronization claim.

An admitted failed write can consume append cursor, queue unreachable blocks
and change cache/media. NO allocation/cache/IO rollback promise; only busy
refusal is side-effect-free. Existing write publication behavior is retained.

## Deterministic host test

`make build/test_aurafs_write_gate && build/test_aurafs_write_gate`: PASS.
Actual btrfs/cache/blkdev .write, not a modeled write body. Host pthread
interleaving with RAM-backend callbacks, for legacy and dual-v2:

1. Quiescent setup resets file with raw truncate, writes patterned OLD file,
   separates its data extents by eight allocated padding blocks, then syncs.
   The raw truncate is fixture setup ONLY, not newly gated functionality.
   Padding defeats two-block forward cache prefetch, keeping real cache code
   unchanged; it is allocated/unreferenced append space, NOT reusable space.
2. Hold an open-reader lease, then a synthetic exclusive lease. Valid .write
   and invalid NULL/overflow/zero combinations return EBUSY. Exact mount/pool/
   registry/history/scratch fingerprints, input bytes, cache counters and
   backend probe/read/write-attempt/FLUSH counts unchanged.
3. Snapshot OLD file; run actual extending overwrite on a pthread. Pause IN
   backend read at root metadata BEFORE staging, or second old-data extent
   AFTER first new block append/queue. Repeat normal and injected EIO at both
   stages in both formats: 8 pinned pauses. At late pause assert cursor has
   ALREADY advanced while published root and file size remain OLD; early
   pause cursor is unchanged. No vnode refs are fabricated.
4. While paused, gate remains exclusive; init(0/-1), covered read/write,
   open admission, sync, audit and all snapshot calls refuse. Preserve immutable
   original/alias tokens, sentinel report/read output, exact known driver/cache
   fingerprints and zero EXTRA backend I/O. Do not describe the active write's
   earlier append/cache changes as zero effects. M6u fingerprint names known
   mount/pool/registry/history/scratch state; it does not directly hash the
   function-local static edits/records arrays. Whole-body admission and mutant
   controls are the evidence for their exclusion among covered operations.
5. Resume. Injected read error releases gate, returns failure and leaves OLD
   live root/size/bytes for these tested pre-publication faults; late failure
   may leave append allocations and dirty unreachable blocks. Success publishes
   NEW root/size. Corrected write yields exact NEW live bytes; registered
   snapshot still returns exact OLD length/bytes. Release, sync and audit work.
6. With no snapshots and every vnode vfs_refs zero, repeat late pause per
   format: admission ALONE refuses remount (2 extra pauses; 10 total).
7. NULL vnode/buffer, directory, zero count, position/count overflow and
   ENOSPC paths release gate. Restore fixture allocation ceiling, sync and
   quiet-remount; get FRESH vnode and compare exact NEW bytes/length.

Backend-pause wait has a 30-second assertion deadline. Not kernel scheduler/
SMP, TSan, arbitrary hardware, performance, all-mutation atomicity or reclaim
proof. Larger writes/batching and historical fault paths remain regression
coverage, not a new blanket transaction guarantee.

## Negative controls

- Bypass .write wrapper gate: intended EBUSY valid-vnode write assertion fails.
- Drop admission after first new data-block append: exclusive-state assertion
  fails while paused later at second old-data extent before root publication.

Both mutants exit by assertion (134), not timeout. Sources/logs outside patch:
`/home/user/m6aa-negative-{bypass,early-drop}-{driver,history,test}.c` and
corresponding logs. Check entry refusal AND whole-staging/publication lifetime,
not merely a preflight guard. Final positive and both controls pass their
expected outcomes.

## Regressions

- Full make test-unit PASS.
- ASan+UBSan aurafs_m6, aurafs_power, aurafs_open_gate,
  aurafs_snapshot_gate, aurafs_audit_gate, aurafs_sync_gate,
  aurafs_read_gate and aurafs_write_gate PASS (`detect_leaks=0`).
- P418 + Q512 = 930 bounded modeled crash cases; M5 host regression PASS.
  No extra write-crash model scenarios are claimed merely from adding a gate.
- ISO build PASS. Hardened QEMU btrfs 28/28: exactly two genuine clean receipts
  and two each live-owner/open/snapshot/audit/sync/read/NEW write-refusal
  receipts. Retain owned-fixture cleanup and FAIL/INCONSISTENT rejection.
- QEMU dual-v2 opt-in 19/19; real userspace FD 12/12; /data persistence 9/9.
  New write guest seam is sequential held-reader/exclusive NULL-vnode refusal
  before validation, not concurrent userspace pwrite/remount or a new syscall.
  Existing FD case exercises actual quiescent VFS open/write/read behavior;
  it does NOT establish O_TRUNC admission semantics.
- Registry 249, width (448/449 casts, 69/69 includes, cross-arch 0,
  asm-files 27/27), plan tables and git diff --check PASS.
- Explicit optional unit skips: TCC/libtcc1 spike/SH5c, m32 ABI,
  RV64/AArch64 execution and unbuilt w32a4_cxx.exe. Not execution coverage.

Logs outside patch: `/home/user/m6aa-{write,m6,open,unit,iso,btrfs,dual,fd,data,m5}.log`
and eight `m6aa-aurafs_*-sanitize.log` files. No throughput claim.

## Delivery / remaining phase

Two alternatives: cumulative M6u–M6z plus M6aa on clean f419689, or incremental
M6aa on f419689 plus delivered M6u–M6z. Do not apply both. Clean apply/check and
all changed-file bytes/modes equality verified for each. No commits/pushes.

Continue the SAME lifecycle phase: truncate/namespace/lookup/stat/readdir/
attribute admission, other port/background paths and full operation/pointer
ownership/shared scratch still require external serialization and further
work. No safe retirement, reclaim/GC/reuse, migration, repair, EXACT or speedup
claim. M6 IN PROGRESS, WEAK/reclaim OFF.
