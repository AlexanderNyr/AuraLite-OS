# AuraFS M6z — driver file-read lifecycle admission

Date: 2026-11-24 (Europe/Moscow). GitHub HEAD rechecked before work and
packaging: `f41968996c03f87ab3acf3b359f1b93850981e68`. Local continuation on
delivered M6u–M6y. No assistant commit/push. M6 IN PROGRESS, WEAK/reclaim OFF.

## Contract

Driver .read now takes exclusive admission on the shared BSS lifecycle gate
BEFORE dereferencing/validating vnode or touching caller output. Hold through
metadata lookup, extent lookup, every data read and caller-buffer copy, until
normal return; every error, EOF/zero result and success releases admission.
Conflicts with init, VFS-open handoff, snapshots, audit, checkpoint sync or
another driver .read return -EBUSY with no vnode/output/cache/device access.
No I/O spinlock, blocking wait queue, fairness or bounded-progress promise.

The private read_at helper stays private: snapshot_read calls it from inside
its already-exclusive body, NOT by recursively acquiring the public read gate.
No format, traversal, read-result, barrier or durability-class policy change.

This is the DRIVER hook interval ONLY. A caller's raw vnode pointer acquired
before admission may already be stale: it still requires valid lifetime/
external serialization. Admission does not validate epochs or repair pointers.
VFS read/pread can update atime AFTER the hook returns, outside this gate;
page-cache/mmap reads may follow other paths. No whole VFS read/pread/mmap or
OFD offset/close synchronization claim. Ordinary writes, lookup/stat/readdir,
attributes, port paths and background operations remain externally serialized.
Shared scratch is protected only among COVERED operations, not all users.

An admitted multi-block read may copy a prefix and then return an error under
existing driver semantics. No transactional/unchanged-output promise on such
an error. ONLY busy refusal guarantees no output modification.

## Deterministic host fixture/test

`make build/test_aurafs_read_gate && build/test_aurafs_read_gate`: PASS.
Actual btrfs/cache/blkdev driver read with RAM backend and pthread interleaving,
not a modeled read body. Run both legacy and dual-v2:

- Write a patterned DATA_PAYLOAD+31-byte file, sync it, and clear only clean
  fixture cache state. Hold an open-reader lease, then a synthetic exclusive
  lease: read(valid vnode), read(NULL) and invalid/zero combinations all refuse
  EBUSY before validation. Exact mount/pool/registry/history/scratch fingerprints,
  output, cache counters and backend probes/reads/write-attempts/FLUSH unchanged.
- Pause the actual read IN backend callback at live-root metadata (before
  output) or second data extent (after copying first full payload). Repeat
  both stages with success and injected EIO, in both formats: 8 pinned pauses.
- While paused: gate exclusive, output has exactly expected prefix/sentinel
  suffix. Deny init(0/-1), another read, open admission, sync, audit and all
  snapshot APIs including exact alias release. Immutable token originals and
  sentinel report/output preserved; exact driver/cache state and no EXTRA
  backend I/O during refusal. The active read's own request is not counted as
  zero I/O. No fabricated vnode refs are used.
- Resume. Success returns exact pattern. Early error leaves untouched output;
  late error leaves the already-copied prefix and sentinel suffix, not a false
  rollback promise. Every path drops gate; corrected read succeeds. The driver
  read itself adds no write attempts/FLUSH. Snapshot release and sync work after.
- Release all snapshots and keep vnode vfs_refs zero. Repeat second-data pause
  per format: read admission ALONE refuses remount (2 extra pauses; 10 total).
- NULL vnode/buffer, directory, zero count, EOF, UINT64_MAX position and huge
  count clamping paths release the gate. Quiet remount advances epoch; obtain
  a FRESH vnode via lookup, read and compare exact bytes.

Backend-pause wait asserts after a 30-second deadline. Host pthread/atomic
interleaving is NOT kernel scheduler/SMP, TSan, arbitrary hardware, fairness,
performance or all-operation proof. Existing FD guest gate below exercises
quiescent actual userspace read behavior, not forced concurrent EBUSY routing.

### Cache readahead fixture correction

Initial contiguous fixture paused at second extent too early: unmodified
cache's two-block readahead could fetch that LBA BEFORE first payload copy.
The prefix-timing assertion correctly failed; this was a test-timing assumption,
not evidence of a driver bug. Separate data extents by eight allocated padding
blocks, beyond the actual two-block readahead window. Keep REAL cache code
unchanged. Metadata is allocated after data and forward prefetch cannot fetch
these data extents backward. Now the test directly asserts the copied prefix
at the second-data pause and injected fault returns an actual read error.
Padding is allocated/unreferenced append space, NOT reclaimable/free space.
Final positive, sanitizer and negative-control runs use this corrected fixture.

## Negative controls

- Remove public .read gate: intended EBUSY assertion on valid-vnode read fails.
- Release gate between payload chunks: intended exclusive-state assertion
  fails while actual read is paused on the second-data request.

Both final mutants terminate by assertion (134), not timeout. Sources/logs
outside patch: `/home/user/m6z-negative-{bypass,early-drop}-{driver,history,test}.c`
and corresponding logs. They check entry refusal and full multi-chunk lifetime,
not just an initial preflight lock.

## Regression receipts

- Full make test-unit PASS.
- ASan+UBSan aurafs_m6, aurafs_power, aurafs_open_gate,
  aurafs_snapshot_gate, aurafs_audit_gate, aurafs_sync_gate and
  aurafs_read_gate PASS (`ASAN_OPTIONS=detect_leaks=0`).
- P418 + Q512 = 930 bounded modeled crash cases; M5 host regression PASS.
- ISO build PASS. Hardened QEMU btrfs 27/27, exactly two genuine clean receipts
  and two each live-owner/open/snapshot/audit/sync/NEW read-refusal receipts;
  preserve owned-fixture cleanup and FAIL/INCONSISTENT rejection.
- QEMU dual-v2 opt-in 19/19; real userspace FD 12/12; /data persistence 9/9.
  New read seam is sequential held-reader/exclusive NULL-vnode refusal BEFORE
  validation; NOT a concurrent userspace read/remount or new syscall.
- Registry 249, width (448/449 casts, 69/69 includes, cross-arch 0,
  asm-files 27/27), plan tables and git diff --check PASS.
- Optional unit skips remain explicit: TCC/libtcc1 spike/SH5c, m32 ABI,
  RV64/AArch64 execution and unbuilt w32a4_cxx.exe. Not execution coverage.

Logs outside patch: `/home/user/m6z-{read,m6,open,unit,iso,btrfs,dual,fd,data,m5}.log`
and seven `m6z-aurafs_*-sanitize.log` files. No throughput claim.

## Delivery / remaining phase

Two alternatives: cumulative M6u–M6z on clean f419689, or incremental M6z on
f419689 plus delivered M6u–M6y. Do not apply both. Clean apply/check and all
changed-file bytes/modes equality verified for each; no commits/pushes.

Continue the SAME lifecycle phase. Ordinary mutation/lookup/metadata and
port/background admission, complete pointer/operation ownership and shared
scratch remain open. No safe retirement, reclaim/GC/reuse, migration, repair,
EXACT or speedup claim. M6 remains IN PROGRESS, WEAK/reclaim OFF.
