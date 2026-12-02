# AuraFS M6am — public readdir driver admission

2026-11-24 Europe/Moscow. Remote HEAD unchanged
`91d1b96e83d676d82b53965a80b69c40bad83219`; clean clone + delivered af–al
cumulative; prerequisite index saved. No GUI/MM/arch/proc/driver/status/
GUIMODERN-plan edit (filesystem btrfs.c changed), no commit/push.
SAME M6, WEAK/reclaim OFF.

## Specific driver interval

Public btrfs_ops.readdir now takes existing exclusive operation lease BEFORE
any vnode/fs_data read. Calls private btrfs_readdir_held, releases after body
returns count/error. Private body not registered as VFS held callback; VFS
still calls independently admitted public .readdir. No writer-bit ownership
shortcut or recursive ownership inference. No new ops/disk/userspace ABI or
format change, no allocation/publication protocol/GC change.

Busy readdir always EBUSY before arguments, metadata/cache/device IO or output
writes, including NULL vnode/output/negative max. Quiet valid-directory max<=0
retains historical0/no writes (including NULL output). Quiet NULL vnode and
NULL output at positive cap now always -1 (previously could return0 for
an empty directory or crash on a populated one). Cap<=0 now short-circuits
without metadata IO, same0 result. Invalid
fs_data/non-directory -1 retained. Count/order/entry name/type/inode/size/max
semantics and in-place publication preserved.

Only DRIVER interval: VFS resolve_path/permissions before callback and
append_mount_dirents after callback remain OUTSIDE lease. A borrowed vnode
already invalidated before driver entry is not made valid by admission.
Raw namespace mutations/attributes/registry and FD/OFD close/reuse do not
all participate, still require external serialization. No complete operation
mutex, authentication/epoch/per-thread-owner/fairness/speed guarantee.

## Important known enumeration debt, NOT concealed by admission

Current tree_visit_node returns0 when blk_read fails; directory traversal can
look successful, partial or empty. btrfs_readdir ignores traversal return.
Per-entry inode_get failure leaves size0. dir_emit writes directly into caller
memory: memset entry, copy name, fill inode/type, read inode size, increment
count. No atomic/transactional output or rollback. No new structural bounds/
cycle/depth traversal validation or dir-record validation/fsck claimed.

This milestone deliberately preserves those behaviors for valid callers and
TESTS the swallowed-read-error convention explicitly. Admission is not a
fail-closed metadata enumeration fix. Mandatory bounded v2 pre-mount traversal
unchanged, not permission to ignore later runtime IO failures. Error propagation
and enumeration integrity remain separate open debt, not phase closure.

## Host exact-body test

`make build/test_aurafs_readdir_gate && build/test_aurafs_readdir_gate`:
PASS24 pauses. Actual driver .readdir, private body, dir_emit, tree traversal,
cache and backend. Reuse ah real fixture; forwarding memcpy seam only watches
first actual dirent name-copy address. Additional forwarding release seam
pauses immediately before real end_exclusive; it does NOT replace admission
implementation. No modeled directory walk/VFS/permissions/proc scheduling.

legacy/v2 x pinned/no-owner x6:

-first root metadata IO success;
-same IO forced error (after actual backend read);
-pre name memcpy (entry already zeroed);
-post name memcpy (name visible, inode/type/size still0);
-final pre-release after successful complete body;
-final pre-release after injected root read failure.

At every pause actual writer gate held and both file/directory zero vfs_refs;
no-owner lane has no snapshot pin, gate ALONE refuses remount for both init
prefer modes. Competing readdir/invalid readdir return EBUSY and preserve full
output sentinels. Public stat/open/sync/read/write/truncate/snapshot create/
read/release/audit refuse, reports/tokens/buffers/known mount fingerprint/cache/
capacity probes/IO unchanged on BUSY attempts. Zero EXTRA busy IO, not zero
IO for admitted directory walk. Actual failed root read returns0 with unchanged
output per legacy contract; wrapper releases even on zero-count result.

Join success preserves known exact name=entry/typeFILE/size3/inode identity,
second untouched dirent and gate release. Quiet retry, snapshot release, sync,
remount and fresh lookup/readdir work. Normal empty directory leaves output
untouched; max1 fills only first; cap0/-1 no write; NULL args/data/file vnode
errors unwind; directly held open lease refuses readdir without recursion.

Output observations illustrate PARTIAL initialization, not staged publication:
at pre-copy entry is zeroed, at post-copy name only, at final pre-release full
fields. No unsynchronized caller access before return is authorized by test.
Host pause uses pthread synchronization, not kernel-SMP race proof.

## Baseline plus five controls

All6 fail intended assertion134, NOT timeout. Sources/logs `/home/user/m6am-negative-*`,
outside patch,30s pause condition deadline/60s process bound:

-al original driver body: metadata-pause writer-state fails.
-no gate: same.
-release before body: same.
-release before dir_emit clears/copies output: pre-copy writer-state fails.
-release after name before inode-size completion: partial result is caught
 at forwarded final-release seam (full entry expected).
-skip release on zero-count result: failed metadata read leaves gate held,
 join clean-state assertion fails. Empty/error success is still an exit.

Controls not shipped. These do not assert IO failure is propagated as errno;
that would be false under deliberately preserved legacy visitor behavior.

## Actual guest

Existing userspace FD program now creates directory+one regular file, then
actual opendir -> kernel VFS -> independently admitted .readdir. Checks name,
DT_REG and inode from fstat, exactly one entry; closes stream. Unlink file,
fresh opendir (NOT cached rewinddir) checks empty; closes/rmdir cleanup. Add2
FD shell receipts, expected36 assertions. Dual-v2 also runs updated program.
Actual sequential guest, not forced SMP lookup/remount or namespace race.
Existing regular stat/lstat/readlink/unlinked/hardlink/pressure/marker/remount
receipts retained.

## Validation

Pinned Rust1.98 tools restored.20 FS suites each unsanitized and ASan+UBSan
PASS (detect_leaks=0): aurafs_m6,power,open_gate,snapshot_gate,audit_gate,
sync_gate,read_gate,write_gate,open_exclusive,truncate_gate,path_truncate,
truncate_tail,write_gap,read_extent,stat_gate,path_stat,fstat,lstat,readlink,
readdir_gate (aurafs_ prefix for each). M5 host regression PASS, ISO PASS.
QEMU btrfs31/31, dual-v2 19/19, FD36/36, data9/9. Both new directory receipts
appear in FD and dual-v2 actual-program logs. Final FS/sanitizer/M5/ISO/guest
processes exit0. Sanitized admission stress20000 writer successes is
descriptive only, no fairness/progress claim.

Full make test-unit exits2 at3 upstream build failures below. Excluding ONLY
those3 from UNIT_TESTS executes remaining unit binaries/initial shell gates
successfully, then exits2 at inherited width ratchet; later shell gates NOT
run. Logs m6am-unit.log and m6am-unit-excluding-upstream3.log. No full-unit
PASS claim.
Known upstream blockers reproduced afresh on clean91d1b96 archive:

-vma undefined paging_get_phys, page_cache undefined vfs_ofd_get/put, mprotect
 stale pointer/argument API: targeted make -k exit2, m6am-unit-upstream.log.
-width71 direct x64 includes vs69 ratchet, same clean-upstream failure,
 m6am-width{,-upstream}.log. Do not raise ratchet/alter unrelated MM.
-residue GUIMODERN-plan baseline2/live4 drift, same clean-upstream; selftest
 inconclusive already-red tree, m6am-residue{,-upstream,-selftest}.log.

Production btrfs.c compiles freestanding x86_64/i386(-malign-double)/RV64/
AArch64 under clang:4/4, m6am-production-width.log; compile only, not
non-x64 execution proof. GUI/MM/arch/proc/drivers/GUIMODERN-plan/status diff
ZERO vs upstream. Registry249 PASS, plan PASS/selftest8/8, diff whitespace PASS. Logs
`/home/user/m6am-*`, outside patch. Inherited P418+Q512=930 crash cases not a
new enumeration persistence/EXACT proof.

## Open work and delivery

VFS readdir prelookup/permissions/mount-dirent append interval, runtime visitor
IO/error/record validation, raw namespace/attrs, registry/OFD concurrent
unlink/close/reuse and full VFS/OFD/ports/background/scratch ownership remain
open. No fsck/auth/EXACT/retirement/reuse/GC/speed/M6 phase closure.
WEAK/reclaim OFF.

Main af–am cumulative on clean91d1b96 OR am-only over af–al, not both. Older
u–ae already upstream. Both clean archive apply/check paths, all changed bytes/modes and XZ
roundtrip/hash verified before delivery. Remote HEAD rechecked unchanged
91d1b96 before final export.
