# AuraFS M6v — VFS open admission handoff

Date: 2026-11-24 (Europe/Moscow). Upstream checked before work and packaging:
`f41968996c03f87ab3acf3b359f1b93850981e68`. Local continuation on delivered
M6u; no assistant commit/push. M6 remains IN PROGRESS, WEAK, reclaim OFF.

## Contract and scope

Optional paired vfs_ops.open_enter/open_leave hooks are internal kernel ABI.
The single vfs_open wrapper acquires BEFORE its unchanged body runs, covering
parent permission checks, initial lookup, create, symlink resolution, truncate
and OFD publication, and releases AFTER any normal body return. Successful
ofd_new increments vfs_refs before admission is dropped. Failed admission does
not run the body. Reverse unwind releases only successfully acquired pairs;
deduplicate identical ops+fs_data. Hook success is zero, failure negative errno;
a positive erroneous hook result is converted to EIO. Missing half-pairs fail
EINVAL. vfs_ops producers and consumers must all rebuild (Makefile dependency).

Before looking at a path, lease EVERY hooked mount in the stable boot-time
mount table. This is intentionally conservative to cover cross-mount symlinks
without unsafe preliminary lookup: unrelated and FIFO opens can delay remount,
or return EBUSY while another mounted FS is reinitializing. The table remains
boot-only/quiescent; no runtime mount-table synchronization is implemented.

AuraFS shares one BSS atomic admission counter, never reset by ordinary init.
Readers acquire by CAS, drop with release CAS; init acquires exclusive from
zero, then performs M6u live-owner scan and the actual init, releasing on every
normal return. Writer conflict/reader-counter exhaustion refuses immediately;
CAS contention can retry, with NO fairness, wait-free or bounded-progress claim.
No spinlock is held across I/O and no new sleep/wakeup protocol is assumed.

If an open is paused after lookup but before vfs_refs publication, init cannot
acquire exclusive. If exclusive init is active, open cannot begin lookup.
After the ref is published and the lease drops, M6u's owner scan protects it.
Close/ref-scan races involving an already pinned object do not permit an open
handoff to slip through; this is NOT a complete arbitrary-operation proof.

## Tests and results

- `make build/test_aurafs_open_gate && build/test_aurafs_open_gate`: PASS.
  Actual legacy/v2 driver create/write/sync/lookup; POSIX condition variable
  pauses after lookup with zero vnode refs. Concurrent btrfs_init(0/-1) must
  return EBUSY with exact existing mount/scratch/pool/snapshot/cache fingerprints
  and zero device probe/read/write-attempt/FLUSH changes (M6u helper). Resume,
  publish a MODELED OFD ref; remount remains busy after open lease release.
  Read bytes, drop final modeled owner, actual init succeeds. Real read-failure
  init releases exclusive state and a corrected retry succeeds.
- Exact VFS guard helper tests: body-error release, failed-hook unwind, malformed
  pair refusal, duplicate pairs, distinct fs_data, exclusive-open EBUSY before
  body, reader saturation, reject underflow/wrong exclusive release: PASS.
  Host bodies model publication/errors; the actual kernel vfs_open/OFD body is
  NOT executed by this host test. The wrapper structure covers its returns;
  actual kernel FD behavior is checked separately below.
- Four reader threads + one exclusive writer, 20000 attempts each: PASS;
  assert no reader/writer overlap and final zero state. Writer-success counts
  are scheduling-dependent, not a fairness/performance result. This is host
  atomic stress, NOT kernel scheduler/SMP or TSan validation.
- Negative control bypassing btrfs_init exclusive admission: expected assertion
  failure in remount_must_be_busy (`btrfs_init(port) == -EBUSY`). Retained outside
  patch as `/home/user/m6v-negative-{driver,history,open}.c` and negative log.
- `make test-unit -j4`: first run stopped in the unrelated existing
  test_ahci_serialisation NEGATIVE control: unlocked corruption was not observed.
  Do NOT call this first run green. Unmodified full retry PASS, including gate,
  historical AuraFS suites and both crash matrices. Retry log retained.
- ASan+UBSan: aurafs_m6, aurafs_power, aurafs_open_gate PASS
  (`ASAN_OPTIONS=detect_leaks=0`); crash matrix P418 + Q512 = 930 modeled cases.
- Power test reboot model fix: longjmp can abandon an exclusive-init frame.
  Simulated power loss resets admission BSS, as real reboot does after killing
  all threads. Ordinary btrfs_init never clears held admission to force success.
- M5 host regression: PASS.
- ISO build: PASS. QEMU hardened btrfs: 23/23, requiring exactly TWO clean,
  TWO live-owner and TWO new bidirectional admission receipts; reject FAIL or
  INCONSISTENT. Only test-owned disposable fixtures cleaned between passes.
- QEMU opt-in dual v2: 19/19; real userspace FD: 12/12; /data persistence: 9/9.
  Guest admission receipt is a sequential driver seam, not concurrent userspace
  remount/open or a public remount syscall. FD gate tests actual VFS userspace
  behavior, not a forced concurrent remount interleaving.
- Registry 249, width sweep (448/449 casts, 69/69 x64-includes, cross-arch 0,
  asm-files 27/27), plan tables and git diff --check: PASS.
- Explicit optional skips in full unit run: host TCC/libtcc1 selfhost spike/SH5c,
  m32 ILP32 ABI, RV64/AArch64 cross-ISA execution and unbuilt w32a4_cxx.exe.
  These are NOT coverage. No claim of port open-path admission or TCC execution.

Logs outside patch: `/home/user/m6v-{open,unit,unit-retry,power,negative,iso,
btrfs,dual,fd,data,m5}.log` and three `m6v-aurafs_*-sanitize.log` files.

## Still open

Raw lookup/vfsm_lookup and architecture-specific open paths bypass this VFS
wrapper. Raw pointers, snapshot creation/release vs reinit, in-flight operations
without explicit owners, shared scratch, and background-operation lifetimes
still require external serialization and future admission/ownership work.
Shared-reader admission does NOT serialize concurrent opens with each other.
The mount table cannot change concurrently. No root retirement, free-space
reuse, reclaim, GC, migration, repair, EXACT durability, speedup or completed
lifecycle/concurrency phase is claimed.

## Final-header rerun and packaging

Added explicit stdatomic.h in the admission header for TCC macro declarations
(TCC execution remains skipped). Rebuilt ISO successfully; attempted ELF-hash
identity check differed, so identity was NOT assumed and all four guest gates
were rerun on the rebuilt ISO. Full unit and all three ASan/UBSan suites also
rerun with this final header and PASS. Final logs use `-final.log` suffix,
ISO rebuild log is `m6v-iso-final.log`. A later source-comment clarification
changes no code/line counts. No failed initial unit run is hidden.

Packaging offers two alternatives: cumulative M6u+M6v directly on f419689,
or incremental M6v on f419689 plus delivered M6u. Do not apply both. Both
patches must pass clean git-apply check/apply and produce the same changed-file
bytes/modes as this working tree. No commits or pushes are created.
