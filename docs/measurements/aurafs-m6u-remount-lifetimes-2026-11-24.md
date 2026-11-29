# M6u — refuse destructive reinit while explicit lifetime owners remain

Date: 2026-11-24, Europe/Moscow. GitHub now contains the user's cumulative
commit **f41968996c03f87ab3acf3b359f1b93850981e68**, `M6a-M6t update`.
Its full-index binary diff against fbab5ed matches the delivered cumulative
patch exactly (SHA-256 aab82270cf5227152f7b5ec66ec8245c8692f40fdcf8137f9751770f529d4e67).
This slice is an incremental local patch on f419689, NOT another a–t overlay.
No commit/push performed by the assistant.

## Plan position

Begin the lifecycle/concurrency phase before any root retirement/reuse work.
The first concrete hazard: btrfs_init unconditionally reset snapshot registry,
epoch/history and vnode pool, even if live OFDs still pointed into that pool
or registered snapshot owners still relied on the old root. M6u adds remount
admission that refuses to destroy those explicit owners under the existing
serialized-caller contract.

This is a bounded safety improvement, NOT closure of the lifecycle/concurrency
phase. Required next work remains an actual operation/open/close vs remount
exclusion protocol and complete root lifetime accounting before retirement.
No spinlock is held across disk I/O, and no ad-hoc blocking mutex is introduced.

## New contract

At the VERY START of btrfs_init, before any destructive mutation or probing:

1. Scan all 64 vnode-pool slots for nonzero `vnode.vfs_refs`, using an atomic
   acquire load. Do not require in_use or a valid pathname: unlinked/invalidated
   OFD vnodes are still lifetime owners. Directory OFDs count too.
2. Scan all 32 registered snapshot tokens for nonzero registration_id.
3. If either is present, return **-EBUSY** and log:

```text
[aurafs] remount refused: live vnode/snapshot pins; current mount preserved
```

The same rule applies to legacy and v2, same-device and different/invalid
target-device requests. The driver is still a singleton with shared globals;
it cannot safely reset that state to serve another device while owners live.

The busy path does not clear mount state, vnode pool, snapshot registrations,
history, verification cache, scratch, epoch or ID counters. It does not probe
capacity, access the block cache, issue backend reads/writes/FLUSH, allocate
memory or perform format work. Kernel log output is its only intended side
effect; it is NOT a side-effect-free function in the absolute sense.

After the last owning OFD ref and registered snapshot pin is released, a
QUIESCENT caller may attempt reinit. Released/value-only snapshot aliases
are not independent pins, as before. Successful actual mount advances epoch
and leaves old aliases stale. A genuine admitted mount can still fail and
leave mounted false using existing semantics: EBUSY preservation is NOT an
atomic mount-switch/rollback guarantee for media errors.

Snapshot API/header documentation changes accordingly: an active registered
snapshot now prevents reset, rather than being silently invalidated by a mount
attempt. Callers must explicitly release all registered pins first. There is
no forced-unmount bypass or new userspace remount ABI in this patch.

## Concurrency and lifetime boundaries (important)

The scan is NOT atomic with VFS OFD creation/last-close or snapshot mutation.
An atomic load of one reference count does not serialize a whole operation:
a new open after its slot was scanned is still a TOCTOU possibility. Callers
must externally serialize/quiesce all FS operations exactly as documented
before. This patch does NOT establish concurrent-remount safety, SMP lock
correctness, fairness or a global root-pinning protocol.

Raw lookup pointers, in-progress unpinned kernel operations, shared scratch,
background writeback, every future async user and other hidden lifetimes are
not counted by these two scans. Ordinary reads/writes/sync remain unchanged.
Actual VFS vfs_refs counts owning OFDs; dup/fork share an OFD reference rather
than adding a vnode pin for every numeric descriptor. Existing final ofd_put
releases the vnode reference; no close hook or VFS ABI change is added.

No format change, migration, automatic repair, reclaim, root retirement or
committed-block reuse. Durability remains WEAK, M6 IN PROGRESS.

## Host evidence

`test_remount_admission` executes on both legacy and dual-v2 fixtures:

- Two modeled owning OFD refs, one remaining owner, and an unlinked inode
  after same-path recreation all refuse remount; old vnode still reads OLD.
- Directory pin and EACH of the 64 pool slots refuse, even with in_use false.
- Full 32-slot snapshot registry and its final slot on its own refuse. A
  snapshot still reads NEW after refusal; exact alias release consumes the
  final pin, stale aliases do not block a later quiescent mount.
- Valid and invalid target ports, format permission on and backend-read-fault
  flags do not bypass the busy check or trigger probing.
- Before/after fingerprints cover mount struct, entire vnode pool, snapshot
  registry, history, scratch buffers, verification state/cache and epoch/ID/
  history counters. Block-cache hit/miss counts and backend read/write-attempt,
  capacity-probe and FLUSH counts are all unchanged on every busy call.
- After explicit final release, sync + quiet reinit succeeds, epoch advances,
  persisted NEW survives and stale aliases fail. A separate quiet attempt
  with cache dropped and unreadable media fails normally, then can recover.

Historical tests that expected mount to revoke an active snapshot now first
assert EBUSY/preservation, explicitly release it, then test the genuine mount
and stale-token semantics. Existing failed-media mount coverage is retained,
not replaced by an admission error. M6p/M6q power-cut fixtures have no live
pins across their simulated restart and retain their prior 930-case coverage.

Two isolated negative controls use a main that invokes only the new host
admission test: (1) bypass the guard, failing the exact -EBUSY assertion;
(2) move it AFTER registry/history/epoch reset, failing the preservation
fingerprint despite returning EBUSY. Neither bypass/hook is delivered.

## Guest evidence design

The existing btrfs self-test gains a driver-seam lifecycle test: create/write
LIVE, hold a modeled vnode pin and require invalid-target reinit to refuse
without changing mounted/device/root/cursor/epoch/generation. Then hold only
a registered snapshot, require refusal again and read LIVE through the pin.
Cleanup releases its own pins; it does NOT actually reinit a guest filesystem
that could have other shell owners.

The registered btrfs integration gate requires the new PASS receipt twice.
During serial-log review, the first provisional 22/22 run exposed a preexisting
harness weakness: btrfsck is a destructive self-test and leaves test_btrfs.dat,
multi.bin and trunc.bin. Its second invocation failed create/EEXIST and printed
INCONSISTENT, while old grep assertions reused the first clean receipt. That
provisional green is NOT used as final clean-self-test evidence.

The harness now removes ONLY those owned test fixtures on its disposable
volume before the second invocation, requires exactly TWO clean receipts and
TWO lifecycle PASS receipts, and rejects any `[btrfs] FAIL:`/INCONSISTENT/kernel
exception. A separate final hardened rerun passes 22/22, both self-tests truly
execute. No production cleanup or deletion of arbitrary user files is added.
Historical green assertion counts are not retroactively proof that every
self-test invocation was clean.

This is
real kernel execution of the admission path with test pins, NOT an actual
userspace-triggered remount/open race. The separate real userspace FD program
continues to cover ordinary open/dup/fork/close behaviour as a regression,
not direct proof of this new remount API under actual OFDs.

## Validation and reproduction

Completed final validation:

- Full `make test-unit -j4` PASS, including the new legacy/v2 admission matrix
  and the existing M6p 418 + M6q 512 crash cases.
- Both actual-driver suites ASan/UBSan PASS, leaks off for historical cache
  retention; M5 host regression PASS.
- Both bypass/late-placement negative controls fail their intended assertions.
- ISO PASS, Rust 1.98.0 + clang/lld, no lint bypass.
- FINAL HARDENED btrfs guest gate 22/22 PASS, with exactly two clean and two
  lifecycle receipts and no hidden self-test FAIL/INCONSISTENT.
- Dual-v2 gate 19/19, actual userspace FD 12/12 and persistent data 9/9 PASS.
  The first includes the existing metadata-refusal/unchanged-image checks.
- QEMU 10.0.13 TCG; disposable raw AHCI images, test-specific CPU/SMP settings.
- Registry 249 cases all registered; width sweep casts 448/449, x64 includes
  69/69, cross-arch 0, asm files 27/27 PASS. Plan/diff checks PASS.
- Clean f419689 + incremental patch check/apply and changed-file byte/mode
  equality PASS; public GitHub HEAD rechecked before delivery.
- Optional TCC/libtcc1, -m32 ABI and cross-ISA execution skips remain explicit,
  not executed hardware/toolchain coverage.

No new registry case is needed; the existing btrfs gate is extended.

```sh
export PATH="$HOME/.cargo/bin:/usr/sbin:$PATH"
make build/test_aurafs_m6 build/test_aurafs_power build/test_fsformat
build/test_aurafs_m6 && build/test_aurafs_power && build/test_fsformat
make test-unit -j4
bash tests/btrfs/test_m5_host.sh
make iso -j6
bash tests/btrfs/test_btrfs.sh
bash tests/integration/cases/test_aurafs_dual.sh
bash tests/integration/cases/test_aurafs_fd.sh
bash tests/integration/cases/test_data_volume.sh
python3 tools/check_test_registry.py
python3 tools/check_width_sweep.py --check
python3 tools/check_plan_tables.py
git diff --check
```

Both actual-driver host suites additionally use ASan/UBSan with leak detection
off for historical cache retention. Work remains on operation serialization,
quiescence admission and root-retirement protocol. This receipt is not a reason
to enable reclaim or to declare the lifecycle/concurrency phase complete.
