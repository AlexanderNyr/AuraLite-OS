# AuraFS M6y — checkpoint sync lifecycle admission

Date: 2026-11-24 (Europe/Moscow). GitHub HEAD rechecked before work and
packaging: `f41968996c03f87ab3acf3b359f1b93850981e68`. Continue locally on
delivered M6u–M6x. No assistant commit/push. M6 IN PROGRESS, WEAK/reclaim OFF.

## Contract

The AuraFS driver .sync hook now takes exclusive admission on the shared BSS
lifecycle gate. Acquire BEFORE mount/generation/geometry validation, cache or
device access. Hold through append-data flush, pre-device-FLUSH, active-super
read, candidate metadata verification, history recording, target queue/write/
flush, post-device-FLUSH, backend readback, active-super/generation update,
statistics and diagnostic logging. Release on EVERY normally returning body
success/error. The previous body is private btrfs_sync_held; internal lower-
level helpers do not reenter public lifecycle admission.

Conflicts with VFS-open handoff, init, snapshot API, audit or another driver
sync return -EBUSY before any DRIVER operation. No publication state/cache/
device changes on refusal. No sleeping queue, I/O spinlock, fairness or bounded
progress claim. Disk format, checkpoint selection/publication ordering,
mandatory v2 candidate check, barrier/readback policy and WEAK class unchanged.

An ADMITTED failed sync can already have flushed append blocks or written a
checkpoint. This change promises neither rollback nor unchanged media on
admitted error. It only releases admission and preserves existing error
semantics. Ordinary remount must never force-clear a held gate.

## Crucial VFS boundary

This is NOT admission around the entire vfs_fsync call. Existing VFS performs
page_cache_flush BEFORE invoking a mount-wide .sync hook. That earlier flush
may issue raw writes even if this driver hook later returns EBUSY. Therefore
there is NO syscall-wide zero-I/O/atomicity/mapped-page safety claim. Ordinary
raw write/read/lookup, port paths and background lifetimes still require
external serialization, including raw page-cache writeback. The gate does
not yet serialize all shared-scratch users.

Existing vfsm_sync_owner_of propagates negative errno other than historical
bare -1; vfs_fsync/fdatasync preserve EBUSY. Extend test_fsync_m3 to check both
EBUSY results and that page-cache flush count STILL increments first. This
links REAL vfsmount, uses a fake driver and a TRANSCRIPTION of VFS fsync bodies
with counting page-cache stubs; NOT an actual kernel concurrent fsync test.
Generic vfs_sync_all keeps its existing successful-mount count semantics;
no new userspace retry loop or global-sync error ABI is introduced.

## Deterministic host test

`make build/test_aurafs_sync_gate && build/test_aurafs_sync_gate`: PASS.
Actual driver/cache/blkdev sync; RAM-device callbacks and pthreads force
interleavings, not a modeled sync body. For legacy AND dual-v2:

1. Format/create/write/sync fixture. Hold an open-reader, then a synthetic
   exclusive lease: driver sync returns EBUSY with exact mount/pool/registry/
   history/scratch fingerprints, cache counters and zero backend probes,
   reads, write attempts or FLUSH changes.
2. New dirty append data; run actual sync on a pthread. Pause IN backend
   callback at pre-FLUSH, post-FLUSH or final target readback. Test all three
   with normal return and injected EIO: 12 pinned pauses over both formats.
3. While paused: exclusive gate retained, active slot/generation not yet
   advanced. Deny init(0/-1), open_enter, sync, audit and all snapshot APIs.
   Check exact state/cache/counters, unchanged immutable original/alias tokens,
   sentinel report/output, and zero EXTRA I/O during each refusal. The active
   sync's preceding writes/FLUSH are NOT described as zero I/O.
4. Resume. Success advances generation once and publishes expected target;
   injected failure leaves in-memory active slot/generation unchanged and
   drops gate. Target media need NOT be unchanged. Corrected sync succeeds,
   snapshot remains readable and audit succeeds.
5. With no registered snapshots and every vnode vfs_refs zero, repeat successful
   readback pause in both formats: admission ALONE excludes remount (2 more
   pauses, 14 total). Validate generation-exhaustion/unmounted errors and v2
   candidate-guard OOM drop admission. Quiet sync/remount succeeds; NEW! bytes
   survive and mount epoch advances.

Backend-pause wait has a 30-second assertion deadline. No kernel scheduler/SMP,
TSan, arbitrary-hardware, fairness, throughput or all-operation proof.

## Negative controls

- Remove sync wrapper gate: assertion `btrfs_ops.sync(NULL) == -EBUSY` fails.
- Drop admission immediately after pre-FLUSH: assertion that exclusive gate
  remains held during the later paused checkpoint interval fails.

Both controls exit by assertion (134), not timeout. Mutant sources/logs are
`/home/user/m6y-negative-{bypass,early-drop}-{driver,history,test}.c` and matching
logs, outside the delivered driver patch. They check both entry refusal and
whole-publication-interval ownership, not just a preflight gate check.

## Regression receipts

- Full make test-unit: PASS; M3 fsync test 7/7 (new assertions within cases).
- ASan+UBSan: aurafs_m6, aurafs_power, aurafs_open_gate,
  aurafs_snapshot_gate, aurafs_audit_gate and aurafs_sync_gate PASS;
  `ASAN_OPTIONS=detect_leaks=0`.
- P418 + Q512 = 930 bounded modeled crash cases; M5 host regression PASS.
  Power-loss simulation already resets gate BSS after killing modeled threads;
  longjmp may now abandon sync as well as init. Only its comment changed;
  ordinary driver init/sync NEVER clears somebody else's lease.
- ISO build PASS. QEMU hardened btrfs 26/26: exactly two clean receipts and
  two each live-owner/open/snapshot/audit/NEW sync-refusal receipts. Retain
  owned-fixture cleanup and FAIL/INCONSISTENT rejection.
- QEMU dual-v2 opt-in 19/19; real userspace FD 12/12; /data persistence 9/9.
  Guest sync receipt is a sequential held-reader/exclusive driver seam, not
  concurrent userspace remount/fsync or a new remount syscall.
- Registry 249, width (448/449 casts, 69/69 includes, cross-arch 0,
  asm-files 27/27), plan tables and git diff --check PASS.
- Optional full-unit skips: host TCC/libtcc1 spike/SH5c, m32 ABI,
  RV64/AArch64 execution and unbuilt w32a4_cxx.exe. Not execution coverage.

Logs outside patch: `/home/user/m6y-{sync,fsync,m6,power,unit,iso,btrfs,dual,fd,
data,m5}.log` and six `m6y-aurafs_*-sanitize.log` files. Final comments clarify
raw operations remain unguarded; no further executable behavior changes.

## Delivery and remaining phase

Cumulative M6u–M6y applies on clean f419689. Alternative incremental M6y applies
on f419689 plus delivered M6u–M6x. Do not apply both. Verify clean apply/check
and all changed-file bytes/modes equality for both; no commits/pushes.

Continue the SAME lifecycle phase: ordinary raw/port operation admission,
complete in-flight/background ownership and shared scratch remain open. No
retirement, reclaim, GC/reuse, migration, repair, EXACT or speedup claim.
