# AuraFS M6an — VFS readdir lookup through mount append

2026-11-24 Europe/Moscow. GitHub advanced to
`bb1a38ac58df4681ba2f13df56c24df069e03430` (G1b.3 merge PR28).
Clean clone + delivered af–am, only CHANGELOG context reconciliation: retain
upstream G1b entries and insert af–am before upstream ae. Other hunks apply
unchanged. Saved reconciled prerequisite index/patch. No GUI/MM/arch/proc/
drivers/buffer-cache/procfs/GUIMODERN-plan/status diff vs new upstream.
No commit/push. SAME M6, WEAK/reclaim OFF.

## Production interval and compatibility

M6am public driver lease began after VFS borrowed vnode. Extract exact VFS
entrypoint into vfs_readdir_path.h included at original vfs.c position after
resolver/permission/mount append helpers. Acquire existing bounded mount-set
guard BEFORE resolve_path, retain through permission check, driver output/count,
append_mount_dirents and normal error return. No release/reacquire gap.

Append optional INTERNAL vfs_ops.readdir_held; AuraFS registers am private
body. Public .readdir stays independently admitted. vfs_readdir_admitted checks
target ops is in acquired guard set before held call; no writer-bit ownership
shortcut. NULL/empty/foreign/ended context rejects. Context TRUSTED and LIVE
until wrapper end, not authentication/epoch/malicious forged/copied stale
context protection. Hook without both enter/leave fails scan/unwinds earlier
pairs before resolver, for all guard users (not just readdir). Exact pair alias
dedup unchanged. Boot-stable/quiescent registration assumed. Conservative scan
can BUSY unrelated/reentrant paths; no fairness/latency/speed claim.

NULL output EFAULT then max<=0 EINVAL priority retained BEFORE guard/lookup.
Quiet missing path ENOENT, permission error, non-directory ENOTDIR, absent hook
ENOSYS and callback wrapping (-1->EIO, errno retained, nonnegative count passed
to mount append) unchanged. NULL vnode ops now ENOSYS rather than crash.
Admission BUSY/malformed registration can now precede lookup errors. No universal
output rollback; callback/append remain in-place, memcpy not atomic publication
or concurrent caller-buffer safety. Kernel ops layout grows; rebuild consumers.
All kernel architecture object variants depend on new header/vfs.h. No disk/
userspace ABI/format/permission policy change.

## Exact-function host test

`make build/test_aurafs_path_readdir && build/test_aurafs_path_readdir`:
PASS32 pauses. Exact production VFS entrypoint +actual AuraFS private body,
tree/cache/backend/dir_emit copy. Resolver, permissions/current process and
mount append are MODELED seams. Modeled append adds one known mount entry;
it is NOT production append traversal validation. Actual guest tests below
exercise real sequential lookup/permissions/append behavior.

legacy/v2 x pinned/no-owner x8:

-resolver before return;
-permission seam;
-first backend root metadata success;
-same backend read forced error;
-dir_emit pre/post name-copy;
-mount-append pre/post entry publication.

Each pause actual writer held and directory/file zero vfs_refs; no-owner lane
has no pin, guard ALONE excludes remount for both init prefer modes. Competing
VFS readdir EBUSY BEFORE resolver/permission/append counters advance, buffer
sentinel unchanged. NULL/zero validation still wins. Direct public readdir,
stat/open/sync/read/write/truncate/snapshot create/read/release/audit refuse.
Known fingerprint/cache/backend IO/probes/tokens/buffers/reports preserved on
BUSY attempts. Zero EXTRA busy IO, not zero admitted metadata IO. Output at
name-copy phases is partially initialized (am contract), append pre/post sees
actual complete driver entry and modeled second mount entry. No atomic output
claim.

Join releases guard on success and swallowed-IO outcome; quiet direct driver
retry, pin release, sync/remount/fresh VFS lookup/listing work. Fake dispatch
covers held vs public, ENOSPC unwind, alias enter once, NULL/empty/foreign/ended
context rejection, malformed pair after prior acquired pair unwind/no lookup,
NULL/zero priority, missing path, permission denial, non-dir, NULL ops/missing
hook ENOSYS, legacy -1->EIO and EACCES retained, zero/full-count append.
Host does not execute full resolver/credentials/production mount append or
kernel SMP scheduling. No namespace/OFD concurrent unlink/close proof.

## Baseline and five controls

All6 fail intended assertion134, NOT timeout (30s pause deadline,60s process
bound), sources/logs `/home/user/m6an-negative-*` outside patch:

-am exact old VFS function: lookup writer-state assertion fails.
-no guard: same.
-public route instead of held: expected success count fails (self-EBUSY).
-early release: lookup writer-state assertion fails.
-drop before mount append: append-pause writer-state fails.
-accept unpaired held hook: malformed-pair expected prelookup error fails.

Controls not shipped. Reused am fixture excludes main only; existing24 driver
pause scenarios retained and rerun independently.

## Legacy enumeration debt remains

tree_visit_node swallows blk_read failure into0; readdir can report partial/
empty success, inode_get failure can size0. VFS now may append mount entries
even when driver silently returned0 after read error. Host deliberately checks
that known BAD old convention: injected root failure returns only modeled
mount entry. Admission does not convert it into fail-closed enumeration. No
runtime dir-record/depth/cycle structural validation/fsck or output rollback
claim. Mandatory v2 bounded pre-mount traversal unchanged; not a runtime IO
failure substitute.

## Actual guest

Existing opendir enumeration/empty retry receipts retained; if VFS recursively
called public AuraFS .readdir these would self-EBUSY. New actual aura_readdir
missing-path ->successful retry checks error unwind. Root opendir verifies
real appended data mount directory entry (unrelated initrd public driver).
Two new FD shell receipts, expected38 assertions. Dual-v2 also runs updated
FD program. Guest SEQUENTIAL, not forced SMP lookup/remount/namespace mutation.

## Validation

Pinned Rust1.98 tools restored.21 FS suites each unsanitized +ASan/UBSan
PASS (detect_leaks=0): aurafs_m6,power,open_gate,snapshot_gate,audit_gate,
sync_gate,read_gate,write_gate,open_exclusive,truncate_gate,path_truncate,
truncate_tail,write_gap,read_extent,stat_gate,path_stat,fstat,lstat,readlink,
readdir_gate,path_readdir (aurafs_ prefix each). Final path_readdir rerun
unsanitized/sanitized after extra acquired-guard missing/permission/non-dir
unwind assertions PASS. Sanitized admission stress20000 writer successes,
no fairness/progress claim. M5 host PASS, ISO PASS. QEMU btrfs31/31,
dual-v2 19/19, FD38/38, data9/9. Both new directory receipts appear in FD and
dual-v2 logs. Final FS/sanitizer/M5/ISO/guest processes exit0. Full unit exits2 at page_cache undefined vfs_ofd_get/put
and mprotect stale pointer/argument API. Reproduced on cleanbb1a38a archive
(targeted make -k, exit2, m6an-unit-upstream.log). Previous vma build failure
IS FIXED upstream and not excluded. Rerun excluding ONLY page_cache/mprotect
executes remaining unit binaries/initial shell checks, then exits2 at inherited
width ratchet; later shell gates NOT run. Log m6an-unit-excluding-upstream2.log.
No full-unit PASS claim.

Width ratchet now72/69 direct x64 includes, SAME on cleanbb1a38a; residue
GUIMODERN-plan baseline2/live4 drift SAME clean upstream, residue selftest
inconclusive already red. Do not raise limits/amend unrelated GUI/MM/ledger.
Plan PASS/selftest8/8, registry249 PASS, whitespace diff PASS. Production
vfs.c+btrfs.c freestanding clang compile8/8 x64/i386(-malign-double)/RV64/A64;
compile-only, not non-x64 runtime evidence. Log m6an-production-width.log.
Logs `/home/user/m6an-*` outside patch. Inherited P418+Q512=930 crash cases
not new readdir persistence/EXACT proof.

## Remaining and delivery

Only VFS readdir interval among covered operations closed. Raw namespace/
attrs/other lookups, registry/OFD concurrent unlink/close/reuse, complete
VFS/OFD/ports/background/shared-scratch ownership and runtime visitor error/
record validation remain open. Raw mutation needs external serialization.
No fsck/auth/EXACT/retirement/reuse/GC/speed/M6 phase closure. WEAK/reclaim OFF.

Main af–an cumulative on cleanbb1a38a OR an-only over reconciled af–am on same
HEAD, not both. Old91d1b96 cumulative has CHANGELOG conflict on new HEAD; do
not claim clean unchanged application. Both clean archives apply/check, all changed
bytes/modes and XZ roundtrip/hash verified before delivery. Remote HEAD
rechecked unchangedbb1a38a before final export.
