# AuraFS M6af — sparse WRITE over pre-fix hidden tails

2026-11-24 Europe/Moscow. GitHub HEAD now
`69e6cd4f1dbc1b9b8ca9dc8c3f1323e93dd50b76` (M6u–M6ae update), parent9e09e6b.
No commit/push. SAME lifecycle phase, M6 IN PROGRESS, WEAK/reclaim OFF.

## GitHub and restored workspace

Clone new m6af checkout. Old cumulative does NOT apply because all40 files
already imported upstream. Reconstruct delivered ae from compressed cumulative
on parent9e09e6b in scratch directory; compare all40 changed files against new
HEAD byte-for-byte: EXACT match, no speculative port or GUI merge edits. Work
directly on clean69e6cd4. Restore absent build tools and project-pinned1.98 Rust
with x64/RV/A64 targets. Old .patch.xz remains input evidence, not a prerequisite
users should apply to new HEAD. Environment log `/home/user/m6af-tools.log`.

## Remaining ae bug and scope

M6ae repaired truncate shrink/grow but explicitly left sparse WRITE over an
UNTOUCHED pre-fix file with stale data behind its smaller inode EOF. Copying an
old extent into a destination CoW block can expose stale gap bytes. Merely zeroing
the destination block is insufficient: a later-block write also makes an old
EOF block visible without touching it.

For nonzero write pos>old inode EOF:

1. Reuse ae's checked CoW truncate preparation at old EOF, on PRIVATE root.
   Zero partial old EOF tail via new data block, drop stale later extents.
   Includes boundary block even when not in write destination range. No inode
   size publication and no recursive admission entry in this helper.
2. Source subsequent destination extents from PREPARED PRIVATE root, not live
   original root (which intentionally still contains old bytes).
3. Existing write batches stage new data/extent records and final inode on
   private root. Publish live root and both sizes only on checked success.

Overwrite/append pos<=EOF skips normalization walk; ordinary source-preserving
CoW still applies. Zero-count/invalid/overflow/busy early paths preserved.
No new disk layout/extent format, syscall or ops-layout ABI. No mount-time
scan/migration/automatic volume repair. Compatibility normalization occurs
only for the file being sparsely written, under its existing driver lease.

## Writer lookup error must not become a hole

New writer-only extent_find_at distinguishes absent key AFTER successful
metadata descent from failed descent/read or invalid fixed-size extent record.
Missing key returns lba0 as a hole; failure returns error. Otherwise an extent
lookup read failure could zero a valid prefix while reporting a successful
write. Also validate extent record size/payload length/nonzero LBA and data
range within leaf checksum boundary. Existing tree descent trust assumptions
still apply: NOT a complete adversarial fsck, ordering/namespace/auth proof.

Read and snapshot extent_get still have historical error-as-hole behavior;
this step does NOT rewrite or certify those callers. That remains an explicit
next bounded correctness gap, not hidden by writer improvements.

## Resource/error/durability limits

Sparse writes now inherit checked traversal cost: all metadata scanned,
8 heap node frames (~33KiB),4194304 loop steps/depth limits, CoW append space.
Heap/limit/IO/space refusal is possible even for a sparse write that previously
only touched one destination block. No performance/speedup/fairness claim.
Existing covered-operation admission holds through preparation and final
publication; unguarded namespace/attrs/lookup/stat/readdir can still bypass it
unless caller serializes. Complete OFD/ports/background/scratch lifetime open.

Checked failure preserves live root and vnode sizes, not append cursor/cache/
stats/media. Private writes can become unreachable append-only garbage; no
cursor rollback/reuse/reclaim. Cache success is not backend persistence. This
is not transactional persistence, arbitrary power/device fault rollback or
EXACT durability. Mandatory v2 mount traversal/opt-in empty dual format and
legacy no-migration policies unchanged. M6 remains open, WEAK/reclaim OFF.

## Host exact-driver tests

`make build/test_aurafs_write_gap && build/test_aurafs_write_gap`: PASS.
Reuse ae actual driver/cache/blkdev fixture, exposing fixture-only main guard.
No changes to inherited ae scenarios.

14 shapes (seven each legacy/v2): seed inode-only shrink WITHOUT public fixed
truncate; stale extent payload remains intentionally nonzero. Test same-block
one-byte gap, untouched EOF block/later-block destination, stale full later
extents too, aligned EOF, zero EOF,33-extent write batches, and multi-block valid
prefix before sparse write. Verify ALL live gap bytes zero, input bytes exact,
old prefix intact, sync/remount/read exact using fresh vnode. Snapshot prefix
remains OLD; old boundary data LBA and its whole payload remain OLD in cache-backed reads
(CoW, no overwrite of hidden snapshot bytes; not backend-bypass durability). Compatibility source is modeled
pre-fix inode state on actual driver, not claimed to be a production old-image
fixture or actual userspace old-volume migration test.

88 checked failures:

-28 read +13 write positions at CACHE API seams for each format:82 cases.
  Shim returns error before actual cache API at chosen call, NOT claimed backend
  power faults. Covers normalization and later write/edit/inode work.
-Heap OOM + allocation ENOSPC for each format:4 cases.
-Targeted overwrite pos<=EOF extent-read failure after successful inode read,
  each format:2 cases. Verifies error-not-hole route even WITHOUT normalization.

Every checked failure: error, released admission, old live root/both sizes,
readable old prefix and snapshot prefix preserved; disable fault, sparse-write
retry produces zeros and correct payload. Cursor/cache changes permitted. The
new source read uses private root across batch flushes; cannot fall back to
live root after doing correct preparation.

### Baseline + four negative controls

All intended assertion exits134, not timeout:

-UNMODIFIED GitHub69e6cd4 driver: zero-gap assertion fails (direct baseline RED).
-Skip preparation: same-block zero-gap assertion fails.
-Prepare only if destination shares EOF block: later-block zero-gap assertion
 fails, proving untouched boundary block matters.
-Read source from original live root after preparation: zero-gap assertion
 fails (copies stale payload over sanitized private result).
-Restore old error-as-hole extent lookup: injected-fault expected error/root/
 size preservation assertion fails.

Sources/logs outside patch `/home/user/m6af-negative-*`. No broken control
production code shipped. This is not a proof against all malformed metadata.

## Actual guest lane

Extend aurafsfd: after inherited real SYS_TRUNCATE shrink/grow test, actual
lseek/write same block must produce AF+zeros+Z; then lseek8193/writeQ and read
EVERY intervening gap byte in bounded chunks, final Q exact. Two explicit FD
integration receipts added; existing program-exit, marker/remount, lifecycle,
O_TRUNC and shrink/grow tests retained. Guest uses normal current files; seeded
pre-fix hidden-tail compatibility is independently HOST-tested, not mislabeled
as a seeded guest race. No forced concurrent kernel-SMP remount test added.

## Regression results

Final full make test-unit PASS;13 ASan+UBSan suites PASS (detect_leaks=0):
aurafs_m6, power, open_gate, snapshot_gate, audit_gate, sync_gate, read_gate,
write_gate, open_exclusive, truncate_gate, path_truncate, truncate_tail,
write_gap (aurafs_ prefix for all). M5 host regression PASS. Sanitized admission
stress8029 writer successes, no fairness/speed/progress conclusion.

Pinned Rust1.98 ISO PASS. QEMU btrfs30/30, dual-v2 19/19 (also runs actual
updated FD test), FD21/21 (two new sparse-write receipts), data9/9. All final
processes exit0. Same-block and later-block receipts present in both FD and
recovered dual-v2 logs. Optional unit skips: TCC/libtcc1 spike/SH5c, unbuilt
w32a4_cxx, m32 ABI, actual RV64/AArch64 execution (compile-only fallback).
Plan selftest intentionally prints inherited stale GUI opener numbers; main
checker/selftest PASS. Residue checker42/doctored-tree selftest PASS.

Logs m6af-unit.log,13 m6af-aurafs_*-sanitize.log, m6af-m5.log, m6af-iso.log,
m6af-{btrfs,dual,fd,data}.log outside patch.
Registry249, width448/449 +69/69 +cross0 +asm27/27, plan/diff checks PASS.
Inherited P418+Q512=930 crash-model cases add NO new write-gap power-fail proof.
Logs outside patch `/home/user/m6af-*`.

## Delivery

Single standalone M6af patch against clean69e6cd4, NOT old9e09e6b. Upstream
already contains M6u–M6ae. Deliver compressed .patch.xz to avoid earlier missing
large raw-file issue; raw patch also available. Clean apply/check, all changed-file bytes/modes and compressed
roundtrip/hash verified. No commits/pushes.
Read/snapshot error propagation, raw namespace/metadata and full lifetime/
scratch closure still pending; no phase closure/GC/reuse/EXACT/speed claim.
