# AuraFS M6ab — exclusive open-to-OFD admission

Date: 2026-11-24 (Europe/Moscow). New GitHub HEAD:
`9e09e6b52f791c7ef24ba8661a8931c1e65d443f` (GUI modernization merge).
M6u–M6aa are NOT upstream. Port their delivered cumulative from f419689 onto
this HEAD before M6ab. No assistant commit/push. M6 IN PROGRESS, WEAK/reclaim OFF.

## New upstream / prerequisite port

Initial git-apply --check of old cumulative fails ONLY CHANGELOG. Apply all
other files cleanly with CHANGELOG excluded; reconstruct prior FSMODERN
sections from the delivered patch and insert before M6t, retaining upstream
GUI entry verbatim. Upstream Makefile change also retained. GUI paging,
syscall, SysV IPC, SHMEM/VMA, process and test_vma source plus GUIMODERN_PLAN
are byte-identical to new HEAD (git diff --quiet on those paths).

This is NOT an assistant revert of GUI changes or an assertion that M6u–M6aa
were committed upstream. Full validation below runs on NEW GUI HEAD plus
ported prerequisites/M6ab. Not a GUI performance or comprehensive IPC proof.
Historical prior evidence keeps its historical base/claims, not relabeled as
new-HEAD execution. New cumulative applies directly to clean 9e09e6b, NOT old
f419689; do not blindly reapply the old cumulative on new HEAD.

First full make test-unit run reaches the residue ratchet and FAILS: the new
GUI plan contributes two marker lines but upstream baseline has no plan entry.
Reproduced with unmodified checker on pristine git archive of 9e09e6b (exit 1,
`m6ab-upstream-residue.log`). Register GUIMODERN_PLAN.md 2 and an explicit
ledger note in the same patch: G4's weak-hardware criterion and G5's ownership
handoff/recovery remain pending GUI-plan items, not completed work. Existing
65 rows/class/status pins unchanged; no checker edits/waivers. Checker plus
mutation selftest PASS after registration. GUI source/plan/entry still exact.
Final full unit and all sanitizers rerun after this metadata-only fix. Do NOT
count the initial stopped full-unit run as green.

## Contract and compatibility

AuraFS open_enter/open_leave now acquire/release EXCLUSIVE lifecycle admission,
not shared readers. Existing VFS wrapper still holds admission from BEFORE
path/parent/symlink resolution through body error or OFD vnode-ref publication.
Second/concurrent/nested opens return EBUSY BEFORE their body, not wait.
This prevents two covered open bodies racing the same driver scratch/raw
lookup/create/truncate/settimes paths while keeping the lifetime handoff.

No new nested public .read/.write/.sync calls: current open body uses raw
callbacks where it already did, under its whole exclusive lease. Future raw-
hook admission MUST account for that held context, not recursively acquire
exclusive and break open. Direct raw callbacks OUTSIDE this VFS wrapper are
still unguarded, including truncate/namespace/attributes/lookup/stat/readdir.
Other port/background/OFD/pointer ownership and shared-scratch gaps remain.

Scope stays conservative: acquire ALL hooked mounts before any lookup. Even
an unrelated open can EBUSY against another unrelated open. This broadens
user-visible contention refusal; no queuing, fairness, blocking-POSIX-open,
scheduler progress or arbitrary callback/reentry proof. Boot mount table must
stay stable; mount-table runtime concurrency not introduced.

Exact (ops,fs_data) aliases deduplicate as before. AuraFS is a singleton and
ignores fs_data: distinct-data aliases share one exclusive gate, so acquisition
fails EBUSY and unwinds the first lease rather than nesting it. Multi-instance
AuraFS is NOT implemented. Same-data mounts remain deduplicated. Tests updated
to expect this fail-closed case rather than two reader counts.

Reader primitive retained for synthetic stress/other uses, but public AuraFS
open no longer uses it. Inherited suites that call open_enter as their former
"reader" holder now exercise an exclusive holder, NOT new shared-reader
coverage; historical evidence is not rewritten to imply otherwise. Update
M6v gate/handoff state assertions to WRITER and retain its error/dedup/counter
and generic reader/writer primitive tests. M6ab adds no vfs_ops fields; prior
M6v hook-layout change still requires whole-consumer rebuild (dependencies
retained). No new disk-format change.

## Deterministic host test

`make build/test_aurafs_open_exclusive && build/test_aurafs_open_exclusive`: PASS.
Actual VFS GUARD helper and actual btrfs create/truncate/settimes, but a MODELED
open body/OFD ref increment. Actual kernel VFS permissions/FD allocator/body
are NOT linked on host. For legacy/v2 and create/truncate lanes (4 pauses):

- Quiescent fixture; exact duplicate mount pair. Body performs actual lookup,
  create OR truncate-to-zero and settimes under the acquired lease. Pause
  before first modeled OFD ref. Driver size zero and ref count zero.
- Main thread attempts second open at same and unrelated paths: EBUSY before
  competitor body runs. This BEHAVIORAL assertion comes before gate-bit check,
  so a shared-lease regression is caught for admitting a second body, not just
  a different integer encoding.
- Observe exclusive gate, refuse direct open/init/read/write/sync/snapshot/
  audit. Preserve known mount/pool/registry/history/scratch fingerprints,
  sentinel token/report/read output, cache counters, and no EXTRA backend
  reads/probes/write attempts/FLUSH. First body's earlier raw mutations are
  NOT called side-effect-free.
- Resume; nested same-thread open also EBUSY before its body. Publish modeled
  vnode ref, then release guard. Remount remains busy on that ref. Drop final
  modeled owner: second open retry can run its body, sync and quiet init work,
  mount epoch advances; fresh lookup/read sees empty created/truncated file.

Wait for pause has a 30-second assertion deadline. Not kernel scheduler/SMP,
TSan, full real concurrent VFS/OFD, arbitrary-device, all-operation or progress
proof. New guest seam is sequential direct hook refusal/retry; existing FD
case checks real quiescent userspace behavior, not concurrent open EBUSY.

## Negative controls

- Restore shared open-enter/leave: intended second-open EBUSY/body-not-run
  assertion FAILS (before inspecting gate encoding).
- Acquire then immediately release open admission before body: same intended
  second-open behavioral assertion FAILS.

Both final controls terminate by assertion (134), NOT timeout. Sources/logs
outside patch: `/home/user/m6ab-negative-{shared,early-release}-{driver,history,test}.c`
and matching logs. No deliberately broken driver is shipped.

## Regression receipts on new HEAD

- Final full make test-unit PASS (includes upstream's modified VMA fixture/tests);
  initial upstream-ratchet failure and metadata repair disclosed above.
- ASan+UBSan aurafs_m6, aurafs_power, aurafs_open_gate,
  aurafs_snapshot_gate, aurafs_audit_gate, aurafs_sync_gate,
  aurafs_read_gate, aurafs_write_gate and aurafs_open_exclusive PASS;
  `ASAN_OPTIONS=detect_leaks=0`.
- The inherited generic reader/writer sanitizer stress logged writer successes=0
  in this run; it provides no fairness/writer-progress result. Deterministic
  exclusive-path tests separately run the acquired-writer cases.
- P418 + Q512 = 930 bounded modeled crash cases; M5 host regression PASS.
- ISO build PASS. Hardened QEMU btrfs 29/29, exactly two genuine clean and two
  each live-owner/open/snapshot/audit/sync/read/write/NEW second-open refusal
  receipts. Owned-fixture cleanup and FAIL/INCONSISTENT rejection retained.
- QEMU dual-v2 opt-in 19/19; real userspace FD 12/12; /data persistence 9/9.
- Registry 249, width (448/449 casts, 69/69 includes, cross-arch 0,
  asm-files 27/27), plan tables and git diff --check PASS.
- Optional full-unit skips: host TCC/libtcc1 spike/SH5c, m32 ABI,
  RV64/AArch64 execution and unbuilt w32a4_cxx.exe. Not execution coverage.

Logs outside patch: `/home/user/m6ab-{open,exclusive,unit,unit-final,upstream-residue,iso,btrfs,dual,fd,data,m5}.log`
and nine `m6ab-aurafs_*-sanitize.log` files. No throughput claim.

## Delivery / remaining phase

Main cumulative ports M6u–M6aa plus M6ab onto clean 9e09e6b, preserving GUI.
Alternative incremental M6ab assumes new HEAD plus ALREADY-PORTED M6u–M6aa
(the same prerequisite source state); it is not standalone. Clean apply/check
and changed-file bytes/modes equality required for both. No commits/pushes.

SAME lifecycle phase, no retirement/reuse/reclaim/GC, migration/repair, EXACT,
speedup or completed whole-driver concurrency claim. M6 remains open.
