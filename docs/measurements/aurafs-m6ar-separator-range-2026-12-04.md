# AuraFS M6ar — global separator ranges at mount and in the reachability audit

2026-12-04 Europe/Moscow. Base: GitHub `5069e16` (`M6aq update`), which carries
M6aq exactly, so M6ar ships as an incremental only. Production change of M6ar
itself: `kernel/fs/btrfs.c` only. SAME M6, WEAK/reclaim OFF. The same patch
carries four CI fixes (own commits; see "CI" below).

## The fail-open this closes

Routing in the tree is `root_child_for()`: a key goes to child *i* of an
interior node when `sep_i <= key < sep_{i+1}`; child 0 also takes every key
below `sep_1`, so `sep_0` is **not** a lower bound, and the last child inherits
its parent's upper bound. That is the invariant every lookup, insert and remove
relies on.

Both full-tree walkers — the mandatory v2 mount guard
(`aurafs_checkpoint_tree_guard_limited`) and the reachability audit — checked
only order **inside** each node (ascending leaf keys, ascending separators),
never that a child's keys lie in the interval its parent routes to it. M6aq's
"Remaining" list named it first: *global separator-range/fsck depth at mount*.

### Reproduction on `5069e16` (host, real driver)

`/home/user/m6ar/repro.c`: a 48-file dual volume (root with three leaf
children), one block edited and resealed (the SHA-256 trailer is unkeyed, so a
checksum-valid edit is the threat model, not a torn write):

| Edit | `5069e16` | M6ar |
|---|---|---|
| `sep_1` raised to its child's second key | mounts; `file05`'s inode record unreachable (name resolves, lookup fails) | mount refused |
| left leaf's last key moved across `sep_1` (leaf still sorted) | mounts; the key now exists where no lookup reaches it, `file04`'s data lost | mount refused |

## The change

`struct aurafs_audit_frame` carries `lo` (inclusive) and `hi` (exclusive) key
bounds, each with a `set` flag. The root frame has neither. Descending from
item *i* of an interior node, the child gets `lo = sep_i` when *i* > 0 (else the
parent's `lo`) and `hi = sep_{i+1}` when it exists (else the parent's `hi`)
— `aurafs_audit_child_bounds()`. After a node's own ordering checks pass,
`aurafs_audit_range()` compares only its first and last routing keys with the
bounds (leaf: first/last item; interior: `sep_1` and the last separator, since
`sep_0` does not route). Both walkers call it at first visit; a violation is
the same fail-closed path as any other guard failure: no publication, no
repair, no write. Cost: two key compares per node, no extra I/O.

## Evidence

### Unit test (`tests/unit/test_aurafs_separator_range.c`, in `UNIT_TESTS`)

Real driver, cache and backend over the M6 RAM disk. Each case edits one or
more blocks of a synced image, reseals them and remounts:

- depth 2, for each of the two routing separators: raised above its child's
  first key; lowered to (equal to) the left sibling's last key; the left
  leaf's last key moved across it; the right leaf's first key moved below it —
  **8 shapes refused, with no device write and the image byte-identical**;
- legal: unchanged tree, each separator lowered to the smallest key above the
  left sibling's last key, `sep_0` lowered to the minimum, `sep_0` raised above
  child 0's first key — **mount, all 48 files read back**;
- hand-built depth 3 (root → two interior nodes → the original leaves, written
  at the root's address and two superseded CoW blocks below the cursor): a
  legal split and a legal interior `sep_0` below its inherited bound mount; an
  interior separator at the parent's upper bound and a raised parent bound
  that strands the first key of a child-0 subtree (inheritance through the
  non-routing `sep_0`) are refused;
- the reachability audit, through the cache, passes a mounted tree and
  refuses it after a separator is raised.

Result: `10 out-of-range shapes refused with no write, 7 legal shapes mounted
(48 files each read back), 4 depth-3 shapes, 1 audit refusal(s)`. ASan/UBSan
build: clean.

**Negative control.** The same file built with `-DSEPRANGE_NEGATIVE_CONTROL`
against the unpatched `5069e16` tree: **all 11 out-of-range cases accepted**
(10 shapes mounted, the audit passed the raised separator).

### No false positives on trees the driver writes

Outside the patch (`/home/user/m6ar/`):

- `stress.c`: real driver, 200 seeds × 400 random create/write/truncate/
  unlink/rename/link/rmdir/sync/remount ops, dual and single. After every op
  an independent recursive separator checker (`sepcheck.h`) walks the tree;
  after every sync the production mount guard runs on the on-media super and
  the reachability audit on the mount: **80 000 full-tree checks, 7 813 guard
  passes, 7 804 audits, 0 violations** (the audit is skipped only when
  `aurafs_checkpoint_overflow` is set — >32 checkpoints per mount — where it
  refuses by contract; that refusal reproduces on `5069e16` too).
- `raw.c`: the M5 host harness style (tree code over a 512 MiB RAM disk),
  random `tree_insert`/`tree_remove`/`tree_insert_many` with clustered keys and
  item sizes up to 3.8 KiB, model-checked every 500 steps; production
  `aurafs_audit_range` + `aurafs_audit_child_bounds` must agree with the
  independent checker at every step: **10 seeds, 60 000 checks, depth 3, up
  to 7 interior nodes, 0 disagreements**.

## Cost (host, not a speed claim)

`/home/user/m6ar/gbench.c`: 60-file dual tree, 5 000 guard calls × 5 runs,
best three: `5069e16` 97–104 µs/guard, M6ar 81–95 µs/guard. Same within noise
(the machine was also running QEMU); the guard's time is the per-block
SHA-256, the added work is two key compares per node.

## CI

Every GitHub Actions run since 24 Nov was red. Reproduced locally on
`5069e16` and fixed in separate commits:

| CI step | Cause | Fix |
|---|---|---|
| integration-cases `fs` (test_fsformat_knob Lane 1) | `f419689` dropped the `[btrfs] … format disabled (FS_MOUNT_FORMAT=0)` line | restored (diagnostic only) |
| integration-cases `fsfull` (test_f2fs) | `7a2e33e` moved f2fs to blkdev 6; the harness attached 6 disks | 7th disk on `ahci1.0` |
| qemu-integration cpumax, i386-parity x86_64 lane, knob Lane 2 (`IL_SMP=1`) | `5ff22a3` made `wq_wait()` an IRQs-off yield-poll for irqsave callers; on 1 CPU the PIT never fired and boot hung in `r3d_demo` | `wq_wait()` blocks, bounded by one tick |
| qemu-integration cpumax (after the above) | `79914a5`: `SYS_GETPWENT`/`SYS_GETHOME` stored into user memory directly; under SMAP the #PF handler retried forever | bounce buffer + `copy_to_user()` |
| integration-cases `core` (test_fpu_smp, test_aspace_refs) | libc `pthread_join()` was a 10^6-iteration spin, so fpustress could read a worker's result before it was written; likelier once idle CPUs halt | `pthread_join()` waits on the `CLONE_CHILD_CLEARTID` futex the kernel already clears |

`test_dir_scale` is a pre-existing ratio flake (A/B under Validation); not
changed here. `wq_wait()` also restores the caller's IRQ state before it
retakes the caller's lock: `bc_work_lock` is taken by the PIT handler too,
so retaking it with interrupts on could let a tick on the same CPU spin on
it forever.

## Validation

All on the patched tree (`fsmodern-m6ar`, 6 commits on `5069e16`),
2026-12-04/06, 2-vCPU sandbox:

- `make -k -j1 test-unit` → exit 0 (includes the new test and every
  checker: plan tables, POSIX 2024 host, width/residue ratchets,
  `audit_user_pointers --check`).
- `test_aurafs_separator_range`: 10 refused / 7 legal / 4 depth-3 / 1 audit;
  ASan/UBSan clean; negative control on `5069e16`: 11/11 accepted.
- `stress 200`: 80 000 full-tree checks, 7 813 guard passes, 7 804 audits,
  0 violations. `raw`: 10 seeds, 60 000 checks, depth 3, up to 7 interior
  nodes, 0 disagreements.
- `btrfs.c` freestanding `-Werror`: x86_64, i386, RV64, A64 — 4/4.
  `git diff --check` clean.
- `make iso` from scratch → OK.
- QEMU: `x86_cpumax_smoke` PASS (FAIL on `5069e16`); `i386_user_smoke` PASS
  (x86_64 lane FAIL on `5069e16`); `test_fsformat_knob` PASS (both lanes);
  `test_f2fs` PASS; `test_btrfs`, `test_aurafs_fd`, `test_aurafs_dual`,
  `test_data_volume` PASS; `test_perf_smoke` PASS (idle busy 0.00 %);
  `test_bc_writeback`, `test_gui_lane_smoke`, `test_3d_render`,
  `test_smp_procstress`, `test_selfhost_pipe`, `test_e1000_irq`,
  `test_virtio_net`, `test_home`, `test_keymaps` PASS. Earlier on the same
  wait-queue code: `test_smp`, `test_smp_tss`, `test_smp_init_order`,
  `test_e1000_idle_drain`, `test_deadkeys`, `test_runtime_layout`,
  `test_shell_commands` PASS.
- `test_dir_scale` (ratio gate < 3.0×) is a pre-existing flake: A/B on one
  machine, three alternating boots each — this tree 2.92/3.84/2.84×, the same
  tree with `5069e16`'s `wq_wait` 3.42/3.16/2.69×. Absolute ops/s are not
  comparable across boots: fsbench calibrates TSC with a 20 ms sleep measured
  on the 100 Hz tick clock, and the old IRQs-off poll delays ticks.
- CI shards, run locally on the 2-vCPU TCG sandbox (no `/dev/kvm`), before
  the `pthread_join` commit:

  | Shard | Result | Failures and what they were |
  |---|---|---|
  | `core` | 34/41 | `test_shell_commands`, `test_syscalls`, `test_metal_null`: QEMU killed at the case's wall-clock timeout (20–45 s) while the guest was still booting or before the queued commands ran — PASS with `IL_TIMEOUT_SCALE=3`; an equivalent build passed the same cases at scale 1 before the sandbox slowed down, and the tree with `5069e16`'s `wq_wait` fails `test_syscalls` the same way. `test_smp_tss`, `test_smp_init_order`: `-smp 4` with a 15 s budget never left the bootloader — PASS at scale 3. `test_fpu_smp`, `test_aspace_refs`: the `pthread_join()` stub — PASS 3/3 and 1/1 after the fix. |
  | `fs` | 24/26 | `test_tmpfs`: timeout as above, PASS at scale 3. `test_dir_scale`: 3.44×, the ratio flake. |
  | `fsfull`, `net`, `gui` | not rerun in full | ~3–4 h more at this speed; their FS/net/GUI cases listed above PASS. |

  After the `pthread_join` commit: `test_fpu_smp` 3/3, `test_aspace_refs`
  PASS, `x86_cpumax_smoke`, `i386_user_smoke`, `test_perf_smoke` (idle 0.00 %) PASS.

## Remaining

Transactional (rolled-back) namespace edits, reclaim of a rename's replaced
inode, symlink/mount aliasing in the subtree check, the generic `-1` errno for
lookup I/O errors, `tree_stats()` best-effort reads, a tree guard for non-dual
mounts, name/inode/link-count fsck, range re-check of a node revisited within
one audited root, raw-bypass serialisation/admission for raw mutations,
registry/FD/OFD unlink-close-reuse and the complete VFS/OFD/ports/
background/shared-scratch lifetime stay open; no auth/EXACT/GC/speed claim.
