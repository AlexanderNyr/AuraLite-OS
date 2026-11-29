# AuraFS M6w — snapshot lifecycle admission

Date: 2026-11-24 (Europe/Moscow). GitHub HEAD rechecked before work and
packaging: `f41968996c03f87ab3acf3b359f1b93850981e68`. Continue locally on
delivered M6u+M6v. No assistant commit/push. M6 IN PROGRESS, WEAK, reclaim OFF.

## Contract

Snapshot create/read/roots/release acquire EXCLUSIVE admission on the same
BSS gate as btrfs_init and VFS-open handoff readers. Acquire before token
validation, mount/registry access or caller-output changes. Hold through the
entire private body, including snapshot read backend I/O, then release on
EVERY normally returning body path. Busy returns -EBUSY before any body runs.
There is no spinlock held across I/O or new sleeping/wakeup primitive.

Consequences:

- Snapshot APIs exclude each other, reinit, and covered VFS-open handoffs.
  A read cannot race alias release or init between validation and actual I/O.
  Create publication is inside admission; after it drops, its registered pin
  blocks init via M6u's owner scan. Release cannot race that scan.
- snapshot_release is now int-returning internal kernel API: 0 for success,
  including NULL/stale/double release, or -EBUSY with caller token AND registry
  UNCHANGED. Callers must check status, retain reserved token storage and retry
  later rather than discard the only live handle. Existing test callers assert
  success. Guest self-test reserves static token storage, retaining it across
  a busy cleanup and retrying on a later serialized invocation.
- Successful exact-alias release still invalidates every alias. Enumeration
  adds no extra pin. IDs, format, user ABI, checkpoint policy and reuse unchanged.
- Failed admission takes priority even over invalid/NULL/otherwise-no-op API
  input. Such calls can return EBUSY rather than their quiescent error/no-op.
  Quiescent non-busy validation failures retain their prior return semantics.
- Caller owns token/output memory; concurrent external mutation of those bytes
  is unsupported. No callback/reentry during an active snapshot operation.
  No fairness, bounded progress or wait-free claim; retry later on conflict.

## Deterministic host tests

`make build/test_aurafs_snapshot_gate && build/test_aurafs_snapshot_gate`: PASS.
Uses actual btrfs driver, buffer cache, blkdev and snapshot API, not a modeled
snapshot body. For BOTH legacy and dual-v2:

1. Write OLD!, create a snapshot, overwrite live file with NEW!.
2. Hold an open-reader lease, then a synthetic exclusive lease. Every snapshot
   API refuses EBUSY, including release through an alias, enumeration NULL/0
   and invalid/NULL arguments. Immutable original tokens, sentinel output,
   registry/mount/pool/history/scratch fingerprints and cache counters remain
   exact; zero extra backend reads, probes, write attempts or FLUSH calls.
3. Flush fixture writes before cache reset. A real snapshot_read runs on a
   pthread and pauses in the actual RAM-backend read callback. The main thread
   observes exclusive admission and tests ALL snapshot API calls, open_enter
   and btrfs_init(0/-1) refusal. Preserve full state/cache and zero EXTRA I/O
   during refusal (the reader's preceding backend request is not called zero).
   Resume; read returns exact OLD!, not NEW!. Repeat with injected backend
   error; gate drops on failure and a corrected read succeeds.
4. Validation errors, insufficient enumeration capacity (unchanged output),
   missing path, EOF, stale token and synthetic unmounted state all return
   without leaking admission. Successful alias release consumes final pin;
   quiet init advances epoch, and a new snapshot can be created/released.

Host threads and condition variables deliberately force an API interleaving;
NOT kernel scheduler/SMP, TSan, arbitrary-device or all-operation proof.
Wait for backend pause has a 30-second assertion deadline (not an unbounded
hang if a regression returns before reaching the backend).

## Negative controls and oracle correction

- Remove snapshot_read wrapper admission: FAILS intended EBUSY read assertion.
- Erase release token on busy before returning EBUSY: FAILS intended unchanged
  token assertion against immutable original.

Both final controls exit by assertion (134), NOT timeout. Temporary mutant
sources and logs are `/home/user/m6w-negative-{read-bypass,busy-release-clobber}*`,
not shipped as driver code. The first token-erasure control exposed a flaw in
the test: it compared two mutable aliases that the mutant could zero equally.
That early run then waited for a read whose token had been erased; it timed
out at the tool boundary and was explicitly terminated. Add immutable original
checks and a bounded backend-pause wait. Final positive test and both controls
rerun. Do NOT count the early hang as an intended assertion failure.

## Regressions

- Full `make test-unit -j4`: PASS, then rerun after final test-oracle edits.
- ASan+UBSan: aurafs_m6, aurafs_power, aurafs_open_gate,
  aurafs_snapshot_gate PASS (`ASAN_OPTIONS=detect_leaks=0`); final snapshot
  suite rerun after oracle edits. Power cases P418 + Q512 = 930 modeled cuts.
- M5 host regression: PASS.
- ISO build: PASS. Initial build was deliberately stopped to improve guest
  cleanup's token-storage lifetime; final ISO rebuilt from final driver source.
- QEMU hardened btrfs: 24/24. Exactly two genuine clean receipts and two each
  of live-owner, open-admission and NEW snapshot-admission receipts. Existing
  FAIL/INCONSISTENT rejection and owned-fixture cleanup remain enforced.
- QEMU dual-v2 opt-in: 19/19; real userspace FD: 12/12; /data persistence: 9/9.
  New guest snapshot receipt is a sequential driver seam under held reader/
  exclusive admission, NOT a concurrent userspace remount syscall or race.
- Registry 249, width (448/449 casts, 69/69 x64 includes, cross-arch 0,
  asm-files 27/27), plan tables, git diff --check: PASS.
- Explicit optional skips: host TCC/libtcc1 spike/SH5c, m32 ABI, RV64/AArch64
  execution, unbuilt w32a4_cxx.exe. These are not execution coverage.

Logs outside patch: `/home/user/m6w-{snapshot,m6,open,unit,unit-final,iso-final,
btrfs,dual,fd,data,m5}.log`, four `m6w-aurafs_*-sanitize.log` files and final
snapshot sanitizer log. Bounded legacy/v2 model, not a throughput measurement.

## Still open / delivery

Ordinary raw/port lookup/read/write/sync paths, reachability audit (including
its own registry-enumeration interval), in-flight raw-pointer/background
lifetimes and shared scratch STILL require external serialization. Shared
open readers can overlap one another. Snapshot exclusion does not make the
whole driver concurrent; no retirement, GC, free-block reuse, repair/migration,
EXACT durability, speedup or completed lifecycle phase is claimed.

Two alternative patches: cumulative M6u+M6v+M6w on clean f419689, or incremental
M6w on f419689 plus delivered M6u+M6v. Do not apply both. Clean apply/check and
changed-file bytes/modes verification required for both. No commits/pushes.
