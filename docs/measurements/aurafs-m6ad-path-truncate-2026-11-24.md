# AuraFS M6ad — VFS path-truncate lookup-to-stamp lifecycle admission

2026-11-24, Europe/Moscow. GitHub HEAD checked unchanged at
`9e09e6b52f791c7ef24ba8661a8931c1e65d443f`. Continue on M6u–M6ac.
No commit/push. SAME lifecycle phase, M6 IN PROGRESS, WEAK/reclaim OFF.

## Recovery and bounded change

Persisted m6ab directory had no .git or fs sources after workspace restore.
Clone new m6ad directory from unchanged upstream and apply the delivered M6ac
cumulative (SHA256 624d3a79b3144a2a4e97321508619c98a9473498ba1434f02201144afe4fed6f).
Save full prerequisite patch and index before new edits. Upstream GUI code,
plan and M6ab's disclosed residue metadata fix remain intact.

M6ac explicitly left VFS path truncate's lookup-to-call interval unguarded:
protecting only driver entry does not make an earlier borrowed vnode valid.
Now acquire the EXISTING bounded mount-set open guard BEFORE resolve_path.
Retain it through matched held-truncate dispatch and vfs_stamp_modified, or
all ordinary error returns. No new recursive owner state or bit-as-owner test.
Calling public AuraFS .truncate under this lease would self-EBUSY; reuse
existing admitted helper/optional truncate_open. No ops-layout change in ad.

Move the exact production vfs_truncate function into vfs_truncate_path.h,
included in vfs.c at original location AFTER its dependencies. This is an
implementation seam, not another implementation/model of this function.
All kernel object architecture variants depend on header for rebuild. Function
calls same resolver/error/timestamp functions as before; host test supplies
explicit MODELED resolver/time/error seams, actual driver/admission/cache/blkdev.
This is not host execution of complete VFS resolution/permissions/syscalls.

Preserve path no-public-truncate EINVAL (unlike O_TRUNC's no-hook no-op), missing
path ENOENT, old error normalization and timestamp only on ZERO return. Null
ops now EINVAL instead of dereference. Nonhook drivers still call public hook.
No new permission/access/type policy, syscall ABI, format or durability change.
Underlying inherited path-truncate policy is NOT certified as secure by this
lifecycle-only change. Guard still uses boot-stable/quiescent mount table; may
refuse unrelated paths if another hooked filesystem is busy. No fairness,
blocking, starvation bound, dynamic mount lifetime or caller authentication.

## Deterministic exact-function test

`make build/test_aurafs_path_truncate && build/test_aurafs_path_truncate`: PASS.
Reuse M6ac driver fixture without its main; no changes to inherited scenarios.
Run eight forced pauses: legacy/v2 each at:

1. Inside MODELED resolver before returning borrowed vnode (before truncate).
2. Actual forwarded cache queue after intermediate root already changed.
3. Actual first backend metadata-read error, before edits.
4. MODELED timestamp seam AFTER driver returned and updated vnode size.

No snapshot/OFD owners in these cases: exclusive operation state ALONE must
refuse init/remount, direct truncate and competing open/read/write/sync.
Competing exact path function returns EBUSY BEFORE resolver call; resolver
counter unchanged. Known fingerprint/cache counters and backend IO/probes/
FLUSH preserved across busy attempts, caller byte preserved. No claim of
zero IO by the ALREADY admitted first operation. Threads join; quiet retry,
sync and remount succeed, lookup fresh vnode, file reads empty. Early injected
error maps through original wrapper and does NOT stamp; arbitrary late-fault
rollback/error propagation is not claimed.

Initial fixture armed the post-driver stamp pause too early and stopped at
prior metadata IO, failing size-zero assertion. Final fixture arms this pause
ONLY in stamp seam. Corrected positive and sanitizer/control runs PASS. No
production/cache behavior changed to satisfy timing.

Fallback/error tests: generic -1 to EIO, ENOSPC retained, positive nonzero
returned without stamp, zero succeeds/stamps, missing path, no-hook/null ops,
held route selected instead of public callback, malformed pair after acquired
pair unwinds before lookup. Trusted guard semantics/limits remain those of ac.

Three negative controls exit 134 at intended assertions, NOT timeout:

- Bypass guard: exclusive-state assertion fails at resolver pause.
- Release before timestamp: exclusive-state assertion fails at stamp pause.
- Recursively route via public driver truncate: expected-success assertion
  fails (self-EBUSY).

Controls outside patch `/home/user/m6ad-negative-{bypass,early-drop,wrong-route}*`.
No broken controls shipped in production code. 30-second pause deadline.

## Real userspace lane

Extend actual aurafsfd using libc truncate -> SYS_TRUNCATE -> kernel VFS:
shrink AFTER to AF while descriptor stays open; missing-path ENOENT unwinds;
then truncate to empty and read EOF, close and cleanup. FD integration requires
three explicit new receipts plus existing program success/exit status/marker/
remount checks. Existing real O_TRUNC tests retained. Sequential actual kernel
dispatch, NOT forced kernel-SMP remount race.

### Inherited semantic defect discovered (NOT fixed)

Initial guest lane attempted grow-to-five after shrink-to-two and required
AF+three zeros. Dual-v2 guest FAILED this assertion (16/19 overall), program
returned1. No timeout or lifecycle deadlock: shell continued queued commands.
Retained `/home/user/m6ad-dual.log` failure. Root cause: partial shrink retains
an extent's old tail; growing file size makes those bytes visible again.
Reproducer compiled with SAVED M6ac driver (index before ad), not ad-edited
code, confirms BOTH legacy/v2 return AFTER. Log/source outside patch
`/home/user/m6ad-extension-repro*`. This is inherited, but real and potentially
sensitive; NOT certified away by green lifecycle tests. No zero-fill guarantee
for shrink/grow, no semantic-phase closure. Needs separate bounded repair with
snapshot/partial-extent/IO-fault coverage before filesystem correctness closure.

Do not fold unreviewed extent semantics/CoW allocation/error behavior into this
admission-only step. Explicitly removed initial zero-fill semantic assertion
from lifecycle guest gate and replaced with missing-path error/unwind check.
Rerun final ISO/guest suite, report separately; do NOT call initial run green.
This narrows delivered test claim, not a fix for old-byte resurfacing.

## Validation

Host ASan+UBSan (detect_leaks=0), eleven suites PASS: aurafs_m6, power,
open_gate, snapshot_gate, audit_gate, sync_gate, read_gate, write_gate,
open_exclusive, truncate_gate, path_truncate (aurafs_ prefix for all).
Includes inherited P418 + Q512 = 930 bounded crash cases, NO new path-truncate
crash model/atomicity cases. M5 host regression PASS. Admission stress measured
19954 writer successes in sanitized run; no fairness conclusion.

Full make test-unit PASS. Initial unit build ran supported host tests using
restored stable toolchain; ISO uses project-pinned1.98.0. Optional skips:
TCC/libtcc1 spike/SH5c, unbuilt w32a4_cxx, m32 ABI, actual RV64/AArch64 execution
(compile-only fallback). Plan-table negative selftest intentionally reports two
upstream stale GUI opener line numbers; overall checker/selftest PASS, no
upstream GUI documentation surgery. Residue checker42/selftest PASS.
Final pinned1.98 ISO PASS. Final QEMU lifecycle gates: btrfs30/30,
dual-v2 19/19 (also runs updated userspace FD program), FD18/18 (three new path
receipts), data9/9. All final processes exit0. Known shrink/grow semantic defect
above explicitly EXCLUDED from these success claims; initial failed run retained.
Logs: m6ad-unit.log, eleven m6ad-aurafs_*-sanitize.log, m6ad-m5.log,
m6ad-iso-lifecycle.log and m6ad-{btrfs,dual,fd,data}-final.log. Earlier failed
ISO m6ad-iso.log, initial semantic guest failure m6ad-dual.log.
Registry249, width448/449 +69/69 +0 +27/27, plan and diff checks PASS.

Environment recovery: tools absent after restore; installed clang/LLD/LLVM,
NASM, QEMU, xorriso/mtools and Rust. First rustup invocation failed due to lost
execute permission on persisted binary; corrected local tool mode. Initial
ISO with automatically selected stable Rust1.100.1 FAILED upstream GUI
x86_softfloat_sse ceiling. Upstream workflow explicitly pins1.98.0; switched
to that supported toolchain, no GUI/Makefile suppression/workaround change.
First failed ISO log retained, not counted as green.

## Limits / delivery

This closes ONLY path truncate's specifically disclosed borrowed-vnode interval
among operations participating in admission. Raw namespace/attributes/stat/
readdir and other unguarded lookup callers can still race unless externally
serialized. Full OFD/port/background/shared-scratch closure remains open.
Existing truncate publishes incremental roots, may consume append space and
has weak traversal/drop error propagation; unchanged, no atomic rollback/new
fail-closed mutation guarantee. No migration/repair/GC/reuse/EXACT/speed claim.

Cumulative patch for clean9e09e6b OR incremental ad over ported M6u–M6ac,
not both. Both clean apply/check and changed-file byte/mode equality verified.
Logs `/home/user/m6ad-*` outside patch. No commit/push.
