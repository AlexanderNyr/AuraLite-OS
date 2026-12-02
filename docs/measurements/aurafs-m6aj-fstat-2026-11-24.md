# AuraFS M6aj — filesystem lease across FD stat

2026-11-24 Europe/Moscow. Remote HEAD advanced to
`91d1b96e83d676d82b53965a80b69c40bad83219` (GUIMODERN merge PR27).
No af–ai FS import upstream. Apply delivered af–ai series with CHANGELOG-only
context reconciliation (retain upstream G1b section and all FS sections).
All FS code hunks apply unchanged. No GUI edits, commits or pushes. SAME M6
phase, WEAK/reclaim OFF. Pinned Rust1.98 toolchain restored.

## Scope and exact code

M6ai closed path-stat lookup-to-result interval, not FD stat. vfs_fstat lives
in symlink.c and previously obtains borrowed vnode before driver admission.
Now extract exact entrypoint to vfs_fstat_guard.h included at original site.
Acquire existing bounded all-hooked-mount guard BEFORE vfs_get_vnode; retain
through dispatch/default copy and all normal error exits. AuraFS uses ai
INTERNAL stat_held, requiring acquired ops-set membership, not public .stat
(which would self-EBUSY). Pair validation, dedup, boot-stable/quiescent mount
policy inherited unchanged. Header is rebuild dependency for all kernel object
architecture variants and host target. No new struct/disk/userspace ABI/format
change beyond af–ai prerequisite ops layout expansion; rebuild consumers.

This is filesystem operation lease, NOT FD/OFD table synchronization. Real
concurrent close/reuse may still invalidate the FD/OFD/vnode unless separately
serialized. Modeled host FD seam has no real process or OFD ref. Guard alone
excludes remount in no-owner test, NOT a proof of concurrent close safety.
Trusted internal held context not authentication/epoch/stale-pointer proof.

## Compatibility and intentional contention ordering

NULL output retains EFAULT priority before guard/FD lookup. Quiet missing FD
returns EBADF, releases guard before successful retry. New admission BUSY or
malformed registration errors may precede invalid-FD EBADF: inspecting vnode
first would reopen intended gap. Global conservative scan can BUSY unrelated
or reentrant fstat; no fairness/latency/speed claim.

Historical FD helper semantics preserved: EVERY negative stat callback ->EIO;
nonnegative callback ->0. This differs deliberately from path vfs_stat's errno
and positive-return convention. Admission errors before dispatch return as-is.
NULL vnode ops retains default fields (unlike path-stat's NULL-ops EINVAL).
Default stat fields/mode fallback unchanged, local result +copy under guard.
Legacy callback may alter output on failure as before; no output rollback
promise for every driver. memcpy NOT atomic publication or caller-buffer race
safety. lstat still uses old helper; no recursive guard added to its fallback.

## Host test and forced pauses

`make build/test_aurafs_fstat && build/test_aurafs_fstat`: PASS24 pauses.
Exact production header, modeled mount/FD lookup/error seams, real AuraFS
stat/cache/backend and actual copy, reuse ah fixture with main excluded.

-legacy/v2 x pinned/no-owner x modeled FD lookup, first metadata IO success,
 same IO failure, driver pre-copy/post-copy:20.
-legacy/v2 x default-copy pre/post on unrelated unhooked filesystem:4.

At every pause writer lease held, zero vfs_refs; no-owner lane has no snapshot
pin, guard alone refuses both remount preferences. Competing FD stat EBUSY
BEFORE another FD lookup and preserves sentinel output. NULL output EFAULT
without lookup even under contention. Direct stat/open/read/write/truncate/
sync/snapshot create/read/release refuse; known fingerprint/cache/backend IO/
capacity probes/output/tokens unchanged. Counted zero EXTRA busy IO, not zero
IO for admitted operation. Actual failed metadata read leaves output unchanged.
After join success/error releases guard, retry succeeds; pin release/sync/
remount/fresh lookup/stat succeeds.

Fake drivers cover exact held route vs public, held-error EIO unwind, alias
dedup, acquired set NULL/empty/foreign/ended context rejection, malformed hook
pairs both alone and after earlier acquisition (unwind before FD lookup),
NULL-output priority, invalid FD/error release, NULL ops default, historical
callback -1/-EBUSY/-ENOSPC ->EIO and17/0 ->0, explicit/default modes/uid/gid/
size/inode/nlink/blocks/timestamps. Initial fixture defaults checked bytewise.
Host FD model is a stable pointer; no actual kernel concurrent-close proof.

## Baseline + five controls

Each expected assertion134, NOT timeout (30s pause deadline,60s process bound):

-ai original exact fstat/helper behavior: lookup writer-state fails.
-no guard: lookup writer-state fails.
-public route: admitted success fails (self-EBUSY, mapped EIO).
-early release: lookup writer-state fails.
-default release before copy: output-copy exclusive-state fails.
-invalid-FD early return without release: final clean gate/remount fails.

Sources/logs `/home/user/m6aj-negative-*` outside patch. Controls not shipped.

## Actual guest

Existing userspace fstat on open/unlinked/recreated/dup/fork/hardlinked and
truncated files now uses held route; would self-EBUSY via public .stat. Add
invalid FD followed by real opened-file fstat retry, and root-filesystem open/
fstat/close receipt. FD shell case expects27 assertions. Dual-v2 case also runs
same updated program. Actual guest SEQUENTIAL; forced intervals only host
with modeled FD lookup. Not a guest SMP close/remount race proof.

## Validation

Full make test-unit BLOCKED at build of3 upstream tests: vma undefined
paging_get_phys, page_cache undefined vfs_ofd_get/put, mprotect stale pointer/
argument API. Reproduced same3 using targeted make -k on clean91d1b96 archive,
exit2; log `/home/user/m6aj-unit-upstream.log`. Do NOT label full unit PASS.

Rerun with ONLY these3 removed from UNIT_TESTS: all remaining unit binaries
and initial shell checks PASS, then stops at inherited width ratchet below
(exit2); later shell gates NOT run. Log m6aj-unit-excluding-upstream3.log.
Dedicated17 FS suites each unsanitized AND ASan+UBSan PASS (detect_leaks=0):
aurafs_m6,power,open_gate,snapshot_gate,audit_gate,sync_gate,read_gate,
write_gate,open_exclusive,truncate_gate,path_truncate,truncate_tail,write_gap,
read_extent,stat_gate,path_stat,fstat (aurafs_ prefix for each). Sanitized
admission stress20000 writer successes, no fairness/progress claim.
M5 host regression PASS. Pinned Rust1.98 ISO PASS. QEMU btrfs31/31,
dual-v2 19/19, FD27/27, data9/9. Both new actual FD-stat receipts appear in
FD and dual-v2 logs. Final FS/sanitizer/ISO/guest processes exit0.
Production symlink.c (including exact fstat header) separately compiles
freestanding x86_64/i386(-malign-double)/RV64/AArch64 with clang; compile only,
not actual non-x64 execution. Log m6aj-symlink-width.log.
Registry249 PASS; plan PASS. Width ratchet FAIL71/69 direct x64 includes:
SAME on clean91d1b96 archive (upstream kernel/mm/aspace.c adds smp.h and
 tlb_shootdown.h). Do not edit GUI/MM or raise ratchet to mask it. No new
architecture include introduced by FS series. Upstream reproduction log
`/home/user/m6aj-width-upstream.log`, outside patch.
Residue checker FAIL inherited GUIMODERN_PLAN baseline2/live4 drift, reproduced
on clean91d1b96 (`m6aj-residue-upstream.log`); selftest inconclusive because
tree already red. Do not amend unrelated ledger/GUI to hide this. Plan checker
PASS, plan selftest8/8, registry249 PASS, git diff --check PASS. GUI/MM/arch/
proc/drivers/GUIMODERN plan/status diff ZERO vs new upstream. Upstream HEAD
rechecked unchanged91d1b96 before export.
Logs `/home/user/m6aj-*`, outside patch. Inherited P418+Q512=930 crash cases
not new stat durability/EXACT evidence.

## Remaining work and artifacts

Initial symlink/lstat registry, raw namespace/attributes/readdir, full lookup/
VFS/OFD/ports/background/shared-scratch ownership still open. Raw bypassing
mutations can race absent external serialization. No full stat-family/fsck/
auth/EXACT/transactional persistence/safe retirement/reuse/GC/speed or M6 phase
closure. WEAK/reclaim OFF.

Deliver af–aj cumulative for clean91d1b96 OR aj-only for91d1b96 already carrying
reconciled af–ai, not both. Older69e6cd4 prerequisite patch has CHANGELOG context
conflict on new HEAD; do not claim byte-for-byte apply there. Both
clean archive apply/check paths and changed bytes/modes +XZ roundtrip/hash
verified before delivery.
