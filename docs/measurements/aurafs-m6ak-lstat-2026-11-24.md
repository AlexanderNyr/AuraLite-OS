# AuraFS M6ak — filesystem lease for lstat

2026-11-24 Europe/Moscow. GitHub HEAD unchanged
`91d1b96e83d676d82b53965a80b69c40bad83219`. Clean clone + delivered af–aj
cumulative, staged prerequisite index saved. No GUI/MM/arch/proc/driver/status
or GUIMODERN-plan edits, no commit/push. SAME M6, WEAK/reclaim OFF.

## Deliberate narrow contract

lstat previously queries symlink registry outside mount-set guard; only its
non-link vfs_stat fallback is guarded. Acquire once BEFORE initial registry
query, retain through link callback/default result OR ordinary path resolver/
driver/result and normal error return. Filesystem admission/remount interval
only: raw registry create/unlink/free remain unguarded, so this is NOT symlink
registry lifetime/refcount/lock closure or concurrent-unlink pointer safety.

Split EXACT production path body into vfs_stat_in_guard + public vfs_stat
wrapper. New INTERNAL header declares body requiring caller-owned live guard,
no acquire/release. lstat calls this body on registry miss: no recursive EBUSY
and no release/reacquire gap. Public path wrapper still validates output,
acquires before resolver, calls same body, unwinds. No alternate stat algorithm.
Guard nonnull validation is not auth/epoch/forged/copied/stale context proof;
only internal trusted live callers may invoke it. Acquired-ops held dispatch
and hook pair validation inherited unchanged. Quiet empty guard valid if no
hooked mount. No changes to boot-stable/quiescent mount-table requirement.

Exact lstat/helper extracted into vfs_lstat_guard.h included at old symlink.c
entrypoint. Remove old helper from that file. All kernel-object architecture
variants depend on new headers. No new vfs_ops/disk/userspace ABI/format change
beyond prerequisites; rebuild all consumers. Existing fstat untouched.

## Behavior retained and intentional error ordering

Registered link never follows target/resolver: default vnode fields preserved,
including SYMLINK type, explicit0777 mode/size, nlink1 and zero blocks; NULL ops
still defaults. Stage result then copy under guard. Legacy/held link callback
negative ->EIO and nonnegative ->0, as original helper. Non-link path fallback
retains DIFFERENT path-stat errno/positive-return convention and NULL-ops
EINVAL. Held AuraFS callback avoids recursively entering public stat.

NULL output now EFAULT BEFORE registry probe (old code probed before eventual
EFAULT). Quiet return unchanged; no borrowed pointer needed for this error.
Busy/malformed-hook mount admission may precede missing path. Conservative
all-hooked-mount acquisition can BUSY unrelated/reentrant calls; no fairness,
latency or speed conclusion. Legacy callbacks may modify output on failure as
before, no universal rollback. memcpy is NOT atomic caller-visible publication
or permission for unsynchronized access before call returns.

## Host test

`make build/test_aurafs_lstat && build/test_aurafs_lstat`: PASS34 forced pauses.
Includes EXACT production lstat/path-body/public wrapper and real AuraFS stat/
cache/backend/copy. Registry/resolver/mount/error seams MODELED; no actual
symlink allocator/unlink or syscall marshalling in host fixture.

-legacy/v2 x pinned/no-owner x initial registry query, fallback resolver,
 actual first metadata IO success, same IO error, driver pre/post output:24.
-legacy/v2 x pre/post default copy on unrelated unhooked non-link target:4.
-legacy/v2 x initial registry query/pre-copy/post-copy on modeled registered
 SYMLINK vnode with NULL callbacks and mode0777:6; resolver count unchanged.

Every pause has actual AuraFS writer lease, zero vnode vfs_refs; no-owner lane
has no snapshot pin, guard ALONE excludes remount in both init prefer modes.
Competing lstat returns EBUSY BEFORE another registry query, output unchanged;
NULL output EFAULT/no query. Public driver stat/open/read/write/truncate/sync/
snapshot create/read/release refuse with known fingerprint/cache/backend IO/
capacity probes/tokens/output unchanged. Zero EXTRA busy IO, not zero IO for
admitted operation. Metadata failure leaves AuraFS output untouched. Join
success/error releases; quiet retry, snapshot release, sync/remount and fresh
lookup/stat work.

Fake-driver tests: held route vs public, callback ENOSPC and unwind, alias
dedup, missing/unpaired hooks before query and earlier-pair unwind, acquired
set NULL/empty/foreign/ended rejection, missing path, NULL ops, default and
explicit fields/times, legacy -1/17/0 on ordinary fallback. Extra registered
link held negative->EIO and public -ENOSPC->EIO/17->0, NULL-ops symlink fields;
resolver count unchanged on each. Internal NULL-guard rejects EINVAL before
resolver; NULL output priority EFAULT even NULL guard. No stale-context or
kernel concurrent-unlink safety assertion.

## Baseline and five controls

All6 fail intended assertion134, NOT timeout. Controls outside patch, 30s pause
condition deadline/60s process bound:

-aj original lstat/helper: initial registry pause writer-state failure.
-no guard: same.
-recursive public stat on miss: expected success fails (self-EBUSY).
-release immediately after acquisition: initial registry writer-state fails.
-drop before registered-link default copy: copy writer-state fails.
-skip release on error: post-join clean-state assertion fails.

Sources/logs `/home/user/m6ak-negative-*`, not shipped.

## Actual guest and regressions

New actual libc lstat missing-path ->regular-file retry exercises non-link
fallback, would self-EBUSY if public path wrapper recursively called. Create
registry symlink under /tmp to AuraFS regular file: lstat reports link size/type,
stat follows to regular file. Replace with dangling target: lstat still reports
link, stat ENOENT, unlink cleanup. FD shell adds3 receipts, expected30 assertions;
dual-v2 also runs same updated program. Guest is SEQUENTIAL, not forced SMP
registry unlink/remount race; host seams explicitly modeled.

Pinned Rust1.98 tools restored.18 FS suites each unsanitized and ASan+UBSan
PASS (detect_leaks=0): aurafs_m6,power,open_gate,snapshot_gate,audit_gate,
sync_gate,read_gate,write_gate,open_exclusive,truncate_gate,path_truncate,
truncate_tail,write_gap,read_extent,stat_gate,path_stat,fstat,lstat (aurafs_
prefix for each). Sanitized admission stress20000 writer successes; no fairness
claim. M5 host regression PASS. ISO PASS. QEMU btrfs31/31, dual-v2 19/19,
FD30/30, data9/9. All3 new lstat receipts appear in BOTH FD and dual-v2 actual
program logs. Final FS/sanitizer/M5/ISO/guest processes exit0.

Full make test-unit exits2 at3 upstream build failures below. Excluding ONLY
those3 from UNIT_TESTS executes remaining unit binaries/initial shell gates
successfully, then exits2 at inherited width ratchet; later shell gates NOT
run. Logs m6ak-unit.log and m6ak-unit-excluding-upstream3.log. No full unit
PASS claim. Known upstream regressions
reproduced afresh on clean91d1b96 archive:

-vma undefined paging_get_phys, page_cache undefined vfs_ofd_get/put, mprotect
 stale pointer/argument API; targeted make -k exit2, m6ak-unit-upstream.log.
-width-check direct x64 includes71/69, same clean upstream; do NOT raise ratchet
 or edit unrelated aspace/MM. m6ak-width{,-upstream}.log.
-residue GUIMODERN-plan baseline2/live4 drift, same clean upstream; selftest
 inconclusive tree already red. m6ak-residue{,-upstream,-selftest}.log.

Production vfs.c AND symlink.c separately compile freestanding under clang
for x86_64/i386(-malign-double)/RV64/AArch64:8/8, m6ak-production-width.log.
Compile only, not actual non-x64 execution. Registry249 PASS, plan
PASS/selftest8/8, diff whitespace PASS; GUI/MM/arch/proc/drivers/GUIMODERN-plan/
status diff ZERO vs upstream. Logs outside
patch `/home/user/m6ak-*`. Inherited P418+Q512=930 crash cases are not a new
lstat persistence/EXACT proof.

## Open work and delivery

Raw symlink registry unlink/free/create/readlink, namespace/attributes/readdir,
FD/OFD table concurrent close/reuse and full VFS/OFD/ports/background/shared-
scratch ownership remain open. Raw bypassing mutation needs external
serialization. No full stat-family/fsck/auth/EXACT/retirement/reuse/GC/speed/M6
phase closure. SAME phase, WEAK/reclaim OFF.

Main cumulative af–ak on clean91d1b96 OR ak-only over af–aj, not both. No need
older u–ae series already upstream. Both clean archive apply/check paths, all changed
bytes/modes and XZ roundtrip/hash verified before delivery. Remote HEAD
rechecked unchanged91d1b96 before final export.
