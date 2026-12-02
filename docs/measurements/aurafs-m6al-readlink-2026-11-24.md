# AuraFS M6al — readlink filesystem lease

2026-11-24 Europe/Moscow. GitHub HEAD unchanged
`91d1b96e83d676d82b53965a80b69c40bad83219`; clean clone + delivered af–ak
cumulative, saved staged prerequisite index. No GUI/MM/arch/proc/driver/status/
GUIMODERN-plan edit, no commit/push. SAME M6, WEAK/reclaim OFF.

## Exact code and narrow scope

Move readlink body to vfs_readlink_guard.h, include at original symlink.c site.
Body byte-identical to ak except `static`/private name; comparison checked.
Public wrapper repeats old NULL path/output EFAULT and zero-size EINVAL BEFORE
admission, acquires existing bounded hooked-mount set, invokes body, releases
on every normal success/error return. Lease starts before registry pointer OR
vfs_fd_path borrowing; retains through output copy and registry access stamp.
No new nested guard or driver callback. No allocation/device IO added by body;
guard bounded by existing mount-table bound. Header rebuild dependency across
all kernel object architecture variants, plus host target.

This is FILESYSTEM operation/remount lease, NOT symlink registry lock/refcount
or FD/OFD path ownership. Raw registry create/unlink/free and FD close/reuse do
not generally acquire this lease and can still invalidate borrowed pointers.
No concurrent unlink/close/reuse or whole VFS lifetime closure claimed. Guard
requires boot-stable/quiescent mount table, trusted live context, not auth/
per-thread owner/epoch protection. Conservative all-hooked scan may EBUSY
unrelated/reentrant readlink, no fairness/latency/speed claim. No new ops/disk/
userspace ABI/format change beyond prerequisites; rebuild kernel consumers.

## Compatibility and admission precedence

Old EFAULT NULL path/buffer before EINVAL zero length, even malformed mounts
or contended gate. Admission errors can now precede missing/invalid registry
path or FD EINVAL (intentional fail-closed: do not borrow first). Preserve:

-registry missing EINVAL and nofollow: returns target even dangling;
-copy min(target length,bufsiz), returned byte count, NO appended NUL;
-access stamp only successful registry branch, after copy;
-/proc/self/fd/N reads original OFD path, no access stamp or registry fallback
 when syntactically valid but absent/anonymous; NULL/empty path EINVAL;
-parser leading zeros accepted, nonnumeric/negative/out-of-range/empty tail
 uses original registry fallback behavior. Existing VFS_MAX_FDS bound retained.

No new special callback errors. Wrapper returns body count/errno unchanged.
No output rollback/atomic memcpy or concurrent caller-buffer permission claim.

## Host exact-function test

`make build/test_aurafs_readlink && build/test_aurafs_readlink`: PASS32 pauses.
Includes EXACT production body/wrapper and actual result copy, real AuraFS
admission/cache/device/fingerprint from ah fixture. Registry/find, FD-path,
mount table and clock/timestamp helper are MODELED seams. Clock seam performs
atime assignment between pre/post hooks; actual kernel clock NOT executed.
No actual registry allocation/unlink, process table or syscall marshaling.

-legacy/v2 x pinned/no-owner x registry query, pre-copy, post-copy, pre-stamp,
 post-stamp:20.
-legacy/v2 x pinned/no-owner x proc-FD path lookup, pre-copy, post-copy:12.
-Pinned lanes use4-byte short output, no-owner lanes full output; known target
 byte count and untouched tail/no terminator checked at copy and after return.

Each pause has AuraFS writer lease and zero file vfs_refs; no-owner means no
snapshot pin, guard ALONE refuses remount with both init prefer modes. Registry
and FD query counts/clock state reflect exact phase. Competing readlink on BOTH
branches returns EBUSY BEFORE another query, buffer unchanged; NULL/zero
validation still EFAULT/EINVAL before query. Direct stat/open/read/write/
truncate/sync/snapshot create/read/release refuse. Tokens/buffers/known mount
fingerprint/cache/IO/capacity probes unchanged on busy attempts. Original
readlink itself performs ZERO device reads/writes/probes/flushes (checked from
before worker), not merely zero EXTRA busy IO. Registry atime modeled vnode
is not part of AuraFS disk fingerprint. No IO-error injection claimed because
this body has no device IO/error path.

Join releases gate, exact byte count and untouched tail verified, registry
stamp exactly once/proc-FD never; quiet retry, snapshot release/sync/remount,
fresh lookup/driver stat work.

Fake-hook tests: alias dedup exact enter/leave counts, missing registry EINVAL
and untouched buffer/no stamp; malformed enter-only registration after earlier
pair unwinds before query; no-hook route works. NULL/zero priority even malformed
mount. Proc invalid strings (empty tail,-1,7x,64,long numeric) never call FD
lookup, still query registry per original behavior; absent8, NULL/empty7 path
EINVAL/unwind; leading0007 accepted and1-byte copy. Exact-size registry copy
has NO terminator/overwrite; stamp only registry path. No real FD-close or raw
registry mutation race tested.

## Baseline and five controls

All6 fail intended assertion134, NOT timeout. All sources/logs `/home/user/m6al-negative-*`
outside patch,30s pause condition deadline/60s process bound:

-ak original exact readlink: lookup writer-state assertion fails.
-no guard: same.
-immediate release before body: same.
-release immediately before copy (both branches): pre-copy writer-state fails.
-release after copy but before timestamp: pre-stamp writer-state fails.
-return negative body error without release: fake-hook error-unwind counter
 assertion fails (not a hang).

Controls not shipped.

## Actual guest and regressions

Add4 real libc/readlink receipts to existing FD program: missing registry
path EINVAL ->successful retry; short3-byte copy leaves fourth sentinel/no NUL;
open AuraFS regular file +dup, `/proc/self/fd/N` returns same recorded OFD path;
dangling symlink returns raw target and cleans up without following. Existing
stat/lstat/FD/hardlink/pressure/format/remount lanes retained. FD shell expected
34 assertions, dual-v2 runs same updated program. Guest SEQUENTIAL, no forced
SMP unlink/close/remount schedule; forced intervals are explicit host models.

Pinned Rust1.98 tools restored.19 FS suites each unsanitized and ASan+UBSan
PASS (detect_leaks=0): aurafs_m6,power,open_gate,snapshot_gate,audit_gate,
sync_gate,read_gate,write_gate,open_exclusive,truncate_gate,path_truncate,
truncate_tail,write_gap,read_extent,stat_gate,path_stat,fstat,lstat,readlink
(aurafs_ prefix for each). Sanitized admission stress20000 writer successes,
no fairness claim. M5 host regression PASS; ISO PASS. QEMU btrfs31/31,
dual-v2 19/19, FD34/34, data9/9. All4 new readlink receipts appear in BOTH FD
and dual-v2 actual-program logs. Final FS/sanitizer/M5/ISO/guest processes exit0.

Full make test-unit exits2 at3 upstream build failures below. Excluding ONLY
those3 from UNIT_TESTS executes remaining unit binaries/initial shell gates
successfully, then exits2 at inherited width ratchet; later shell gates NOT
run. Logs m6al-unit.log and m6al-unit-excluding-upstream3.log. No full-unit
PASS claim. Known upstream blockers
reproduced afresh on clean91d1b96 archive:

-vma undefined paging_get_phys, page_cache undefined vfs_ofd_get/put, mprotect
 stale pointer/argument API: targeted make -k exit2, m6al-unit-upstream.log.
-width direct x64 includes71/69, same clean upstream, m6al-width{,-upstream}.log.
 Do not raise ratchet or modify unrelated MM/aspace includes.
-residue GUIMODERN plan baseline2/live4 drift, same clean upstream;
 selftest inconclusive tree already red, m6al-residue{,-upstream,-selftest}.log.

Production vfs.c+symlink.c each separately compile freestanding x86_64,
i386(-malign-double), RV64, AArch64 under clang:8/8, log
m6al-production-width.log. Compile-only, not non-x64 runtime proof.
Registry249 PASS, plan PASS/selftest8/8, diff whitespace PASS. GUI/MM/arch/proc/
drivers/GUIMODERN-plan/status diff ZERO vs upstream. Logs
`/home/user/m6al-*`, outside patch. Inherited P418+Q512=930 crash cases not a new
readlink persistence/EXACT proof.

## Open work and delivery

Raw symlink create/unlink/free, namespace/attrs/lookup/readdir and complete
VFS/OFD/ports/background/shared-scratch lifetime still open. Raw mutation needs
external serialization; filesystem lease does NOT close registry/OFD ownership.
No full stat-family/fsck/auth/EXACT/retirement/reuse/GC/speed/M6 closure.
WEAK/reclaim OFF.

Main af–al cumulative on clean91d1b96 OR al-only over af–ak, not both. Older
u–ae already upstream. Both clean archive apply/check paths, all changed bytes/modes
and XZ roundtrip/hash verified before delivery. Remote HEAD rechecked unchanged
91d1b96 before final export.
