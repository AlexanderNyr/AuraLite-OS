# GUIMODERN_PLAN.md

**Status (2026-12-07): G0 audit is established. G1a and G1b.1–G1b.4 are integrated. G1b.4 implementation was completed on 2026-12-03; final integration verification on the upstream-merged tree was completed on 2026-12-07. `./build/test_aspace` passes all 10 test groups. The final targeted QEMU results are: `posix2024_conf` 96/96 and `smp_procstress` 6/6; `mmap_shared` reports 7/8, with its only missing assertion being the post-test `MMAP_SHELL_ALIVE` marker (`shell still responsive afterwards`). The focused `fork_cow` test passed in an earlier run and was not repeated in the final batch. G1b.5 and G1b.6 remain pending.

This plan tracks the migration of AuraLite-OS GUI ownership from kernel space to userspace. It is intentionally incremental: preserve working rendering code and public client APIs where possible, move ownership boundaries first, and remove `kernel/gui/` only after the userspace replacement is demonstrably complete.

## 1. Target architecture

```text
User applications
   ├── RSBR-GUI       Rust/no_std client API
   └── libauragui     C client API
          │
          │ IPC control messages + shared surfaces
          ▼
       agfxd           userspace GUI server process
          │
          │ uses
          ▼
       libagfx         Rust GUI backend library
          ├── Window Manager / WindowStore
          ├── compositor and dirty-region tracking
          ├── desktop, wallpaper, cursor, theme
          ├── input routing and focus policy
          └── rendering backends

Kernel (mechanisms only)
   ├── address spaces, VMAs and shared-memory mappings
   ├── IPC transport and capability validation
   ├── input event delivery
   ├── display/GPU device interfaces and ownership
   ├── scheduler, timers, process lifecycle
   └── no desktop policy, window manager or GUI compositor
```

`libagfx` is a library, not a daemon. `agfxd` is the process that owns the display session and instantiates `libagfx`. `RSBR-GUI` and `libauragui` remain client-facing libraries; their public APIs should remain stable where practical while their implementation changes from privileged GUI syscalls to IPC and shared mappings.

## 2. Baseline and known source facts

- The current GUI has a C ownership/control layer in `kernel/gui/gui.c` and related syscall code, plus Rust rendering/composition/desktop code.
- The C side currently owns window lifecycle, focus, z-order, parenting, hit-testing, event queues, surface allocation and compositor orchestration.
- Rust already contains useful rendering work: compositor snapshots, dirty regions, drawing, desktop code and MSDF text. These are migration candidates, not automatic rewrite targets.
- Current C window surfaces are backed by kernel-managed physical frames/HHDM mappings. Userspace cannot safely inherit that implementation by changing pointer types; it needs kernel-managed shared objects and explicit mappings into both client and compositor address spaces.
- SysV SHM (`kernel/ipc/sysvipc.c`) and anonymous shared memory (`kernel/mm/shmem.c`) are separate systems. Do not turn SysV IPC into a GUI-specific API.
- Before G1b.1/G1b.2, VMA-list ownership and synchronization were TCB-local, which made CLONE_VM sharing unsafe.
- The G1b.1/G1b.2 changes move the VMA-list head, VMA lock and mmap allocator state (`mmap_next`) into `address_space_t`. The TCB no longer owns its own VMA list or mmap allocator fields. The dedicated host test verifies the shared-object metadata model and independent metadata between address spaces; source-wide call-site and runtime/SMP verification remain separate checks.
- G1b.3 removes the temporary non-owning `TCB::pml4_phys` mirror. `address_space_t` is the only owner/source of the user PML4. The x86_64 build and targeted QEMU process/SMP stress validation have since passed; broader lifecycle coverage remains tracked in G1b.3's remaining checks.
- G1b.4 now provides the coordinated fork snapshot across page tables, VMA metadata and the SHM state required by the fork path. Moving VMA metadata alone did not establish this atomicity; the snapshot transaction and its TLB completion barrier are recorded below.
- Full SysV SHM attachment ownership remains TCB-owned and is scheduled for G1b.5. G1b.4 includes only the SHM snapshot/inheritance work required to keep `fork()` consistent; it does not claim the full address-space-owned attachment lifecycle.
- GUI migration must remain portable at the ABI/protocol level across x86_64, RV64 and AArch64. Architecture-specific mapping and device operations stay behind kernel interfaces.

## 3. Decisions and invariants

1. **Userspace owns GUI policy.** Window management, focus, z-order, desktop composition and client protocol semantics belong in `agfxd`/`libagfx`.
2. **Kernel owns mechanisms.** The kernel maps pages, authenticates IPC senders, validates capabilities, delivers input and exposes display/GPU mechanisms. It does not decide window policy.
3. **Shared pixels do not travel through syscall copies.** Surface storage is a kernel-managed shared-memory object mapped into the client and `agfxd`; control messages carry metadata and synchronization, not full pixel buffers.
4. **Identity is kernel-authenticated.** Do not trust a caller-supplied PID. Derive the sender from the active task and validate object capabilities.
5. **Handles must resist reuse.** Window/surface capabilities need generation or equivalent stale-handle protection and revocation on process exit.
6. **Preserve ABI semantics.** Keep event numeric values, window flags and existing client API shape where possible; write compatibility adapters instead of forcing an immediate application rewrite.
7. **No premature removal.** Keep the existing GUI path until userspace owns the equivalent lifecycle, input, surface and display paths and passes the migration gate.

## 4. Phases

### G0 — Source and ownership audit

**Status: substantially complete; maintain as new code is inspected.**

Deliverables:
- Map every current GUI responsibility to its owner and call path.
- Inventory `kernel/gui`, GUI syscalls, GPU syscalls, input producers, framebuffer/display paths and client libraries.
- Identify shared-memory, address-space, IPC and capability primitives already present.

Exit gate:
- Every GUI responsibility has an explicit destination in `libagfx`, `agfxd`, client libraries or kernel mechanisms.
- Existing rendering components are classified as retain, adapt or replace.

### G1 — VM and shared-surface prerequisites

#### G1a — Backing-object lifetime and fork inheritance

**Status: implementation integrated; x86_64 kernel build and targeted G1a tests pass as of 2026-11-28. Broader test-suite execution is currently affected by unrelated FS-stage failures during parallel filesystem development.**

Deliverables:
- Refcount anonymous SHMEM objects independently of physical frame references.
- Give each VMA a backing-object reference; retain/release it on clone, split, unmap and free-all.
- Keep the SHMEM object alive across an in-flight page fault.
- Revalidate a VMA before installing a page so a concurrent unmap does not resurrect it.
- Make fault-path page installation conditional, preventing duplicate concurrent installs from leaking PMM references.
- Preserve `shmid` when cloning VMAs in `fork()`.
- Duplicate SysV SHM attachment records during `fork()` and increment each segment's `nattch`.
- Make `MAP_POPULATE` use the VMA fault path rather than bypassing shared backends with direct PMM allocation.

Verification:
- `fork()` of a process with `MAP_SHARED|MAP_ANONYMOUS`: parent and child see the same bytes after writes in either direction.
- `munmap()` in one process does not invalidate the other's mapping.
- After both VMAs disappear, the SHMEM object and cached frame references are released.
- Concurrent first-touch of the same VMA page does not leak a frame or overwrite a mapping.
- `MAP_POPULATE` on anonymous shared and file-shared mappings uses the same backing as ordinary faults.
- SysV `shmat()` followed by `fork()`: both parent and child can access the segment; `IPC_RMID` remains pending until the final inherited attachment detaches.
- Targeted G1a tests must be evaluated independently from unrelated filesystem test failures.
- Filesystem-stage failures caused by concurrent FS development are tracked separately and must not be treated as G1a regressions without evidence of a dependency.

#### G1b — Address-space metadata ownership and VM correctness

**Status (2026-12-07): G1b.1–G1b.4 are integrated. `./build/test_aspace` passes all 10 test groups. The x86_64 build and targeted post-merge QEMU checks pass: `posix2024_conf` 96/96 and `smp_procstress` 6/6. `mmap_shared` is 7/8 solely because the harness did not observe `MMAP_SHELL_ALIVE` after the test; the MAP_SHARED/MAP_PRIVATE checks themselves passed. G1b.5 and G1b.6 remain separate pending stages.

G1b is divided into six independently auditable implementation stages. The G1b.1/G1b.2 host tests validate the scoped object and metadata contracts; they are not proof that all address-space lifecycle and SMP invariants are already satisfied. G1b.3 removes the temporary TCB PML4 mirror. G1b.4 closes the coherent PTE/VMA/SHM fork-snapshot stage; full SysV SHM attachment ownership remains deferred to G1b.5, and broader exec/reaper edge cases remain in G1b.6.

##### G1b.1 — Address-space object, refcount and lifecycle

**Status: implementation integrated; its targeted host checks are included in the expanded `./build/test_aspace` suite (10 test groups total).**

Changes applied:
- Introduce/use `address_space_t` as the owner of a user PML4 root.
- Centralize address-space reference accounting in the address-space object instead of the legacy PML4-keyed reference table/API.
- Give each owning TCB an address-space reference; threads sharing an address space acquire their own reference to the same object.
- Route address-space creation, sharing and release through the address-space lifecycle API in the touched fork, execve, spawn/shell, thread-exit and reaper paths.
- Make final address-space release the owner of page-table teardown, VMA cleanup and address-space object destruction.
- At the G1b.1/G1b.2 integration point, `TCB::pml4_phys` remained as a temporary non-owning compatibility mirror; the G1b.3 implementation patch removes it.

Passed targeted host-test coverage:
- Initialize a valid caller-owned address-space object and verify its initial reference and metadata state.
- Reject NULL, zero-root and unaligned-root initialization/input cases.
- Acquire/drop multiple references and verify final-owner behavior.
- Verify `address_space_put_snapshot()` returns the post-drop reference count and diagnostics track live, shared, last-put and duplicate-put counters.
- Verify independent address-space objects maintain independent metadata.

Remaining verification:
- Audit every address-space creation, acquire, transfer and release path, including all failure and rollback branches.
- Verify fork, `CLONE_VM`, execve, spawn, shell startup, thread exit and zombie reaping against the one-reference-per-owning-TCB rule.
- Verify that the runtime final `address_space_release()` destroys the address space exactly once and that no path performs a second teardown. The current host test uses caller-owned storage and `address_space_put()`; it does not run the allocator/paging-dependent destructor.
- Verify failed thread creation, incomplete fork and failed exec release or transfer references correctly.
- Verify page-table teardown and SMP TLB invalidation prevent stale translations from referencing reclaimed frames.
- Run kernel/QEMU lifecycle tests as those paths become available.

##### G1b.2 — Move VMA metadata and mmap allocator into address_space

**Status: implementation integrated; its targeted metadata-ownership checks are included in the expanded `./build/test_aspace` suite (10 test groups total).**

Changes applied:
- Move the VMA-list head from TCB into `address_space_t`.
- Move VMA-list synchronization (`vma_lock`) into the address-space object.
- Move `mmap_next` and address-space-wide VA allocation state into the object.
- Remove the TCB-owned VMA-list, VMA-lock and mmap allocator fields.
- Update the touched VMA and mmap paths to access the list, lock and allocator through the owning address space.
- Make `CLONE_VM` threads share one VMA-list head, lock and allocator state by sharing the same address-space object.
- Preserve VMA backing-object reference handling in the existing clone/split/destruction paths; audit all rollback paths before considering this fully verified.

Passed targeted host-test coverage:
- Verify VMA-list, lock and mmap cursor fields are initialized in the address-space object.
- Verify two simulated `CLONE_VM` owners pointing to the same object observe the same VMA-list head, lock state and mmap cursor.
- Verify distinct address-space objects maintain independent VMA-list heads, locks and mmap cursors, modeling the metadata separation required for fork-created spaces.
- Verify metadata changes made through one address-space reference are visible through another reference to the same object and do not alter a distinct object.

Remaining verification:
- Audit every VMA-list, VMA-lock and mmap allocator access across page fault, ELF, mmap, munmap, mprotect and related code; no TCB-local or stale compatibility access should remain.
- Verify that every reader and writer uses the same address-space lock and that lock ordering does not introduce deadlocks.
- Verify fork creates an independent VMA list with correct backing references, while `CLONE_VM` threads use the same list and allocator state.
- Verify VMA clone rollback releases every partially created entry and backing reference.
- Exercise the real VMA insertion/removal, range-allocation and mmap syscall paths in kernel tests.
- Test concurrent VMA operations on SMP, including map/unmap/fault interactions.
- Verify address-space destruction drains the VMA list exactly once after the final reference is released.

##### G1b.3 — Migrate scheduler, paging, ELF and syscall consumers

**Status: integrated.** The x86_64 build and host tests pass; the post-merge `smp_procstress` QEMU test passes 6/6. This is targeted process/SMP coverage, not closure of the entire `/proc`, `CLONE_VM`, spawn and exec lifecycle matrix.

Changes applied:
- Migrated scheduler address-space switching to use `TCB::aspace->pml4_phys` as the authoritative source of the active user page-table root.
- Migrated remaining kernel consumers from the temporary `TCB::pml4_phys` mirror to `address_space_t` and removed the TCB mirror field.
- Added temporary TCB references for registry lookups and enumeration, with explicit release APIs, so callers cannot use a TCB after it has been reclaimed.
- Updated zombie reaping to remove TCBs from registry visibility and defer destruction while outstanding lookup references remain.
- Ensured new TCBs become visible to registry readers only after their initialization is complete.
- Added `thread_aspace_acquire()` and `thread_aspace_replace()` to protect address-space acquisition and replacement during concurrent access and lifecycle transitions.
- Updated procfs address-space inspection to retain the address-space object while reading its PML4 and walking page-table diagnostics.
- Made the global address-space reference lock IRQ-safe in freestanding kernel builds while retaining the hosted implementation for unit tests.
- Removed the obsolete `TCB_PML4` assembly-offset export after removing the TCB mirror.

Passed verification:
- Expanded `test_aspace.c`: all 10 test groups pass, including reference state transitions, invalid and saturated references, VMA metadata ownership, deterministic stress and pthread contention.
- Host tests report no remaining live address-space objects after completion.
- Post-merge `smp_procstress` passes 6/6 and exercises fork/waitpid churn on SMP.
- Targeted GCC and Clang syntax checks passed during integration.
- Full x86_64 kernel build passed after the final assembly-offset cleanup.
- The complete `make test-unit` run passed after the final integration.
- The user confirmed successful build and test execution after applying the final changes.

Remaining verification:
- Extend QEMU process-lifecycle coverage for `/proc` enumeration/status reads during exit and reaping, `CLONE_VM`, spawn and exec. `smp_procstress` covers fork/waitpid churn but does not replace this full matrix.
- Extend SMP stress beyond the current `smp_procstress` 6/6 gate to concurrent registry lookup, reaping and address-space reference transitions.
- Inspect for TCB lookup-pin leaks, address-space reference leaks and invalid access during teardown.
- Verify that all user address-space switches use the `address_space_t` ownership model under runtime load.

Exit gate:
- No runtime subsystem depends on TCB-owned PML4 state.
- No stale `TCB_PML4` assembly-offset consumer remains.
- Full x86_64 build and host unit tests pass.
- The targeted QEMU fork/waitpid process-stress gate passes; the broader `/proc`, `CLONE_VM`, spawn, exec and teardown lifecycle matrix remains open.
- The targeted SMP process-stress gate passes; broader TCB lifetime and address-space reference stress still require expanded coverage.

G1b.3 does not include the coherent PTE/VMA/SHM fork snapshot, SysV SHM attachment ownership migration or complete exec/reaper edge-case closure. G1b.4 now implements the fork snapshot; full attachment ownership migration and exec/reaper edge-case closure remain assigned to G1b.5 and G1b.6.

##### G1b.4 — Consistent fork snapshot: PTE, VMA and SHM

**Status: implementation integrated; implementation completed 2026-12-03, with final post-upstream integration verification on 2026-12-07.**

Changes applied:
- Define one fork snapshot transaction across PTEs, VMA metadata and the SHM state required by fork; coordinate page-table cloning through `paging_clone_user_space_locked()`.
- Serialize the snapshot against address-space/VMA and shared-memory mutations using the documented lock order: `sh_brk_group_lock -> sysv_lock -> vma_lock -> optional sh_brk->lock -> vm_lock -> pmm lock`.
- Preserve COW write intent with `PAGE_FLAG_COW_WRITABLE`, including private read-only mappings; integrate `mprotect` without accidentally converting COW mappings into shared writable pages.
- Preserve `PROT_NONE` mappings as present leaves while clearing `PAGE_FLAG_USER`; ensure fork and address-space teardown account for supervisor-only leaves.
- Add a synchronous TLB shootdown acknowledgement barrier (`tlb_shootdown_range_sync`) with per-CPU acknowledgement sequencing and serialized mailbox payloads. Sequence gaps take the conservative fallback, including PCID `NOFLUSH` generation revocation; the barrier is issued after releasing snapshot locks.
- Include the minimal SHM attachment/snapshot handling required for fork consistency. The complete migration of SysV SHM attachment ownership into `address_space_t` remains G1b.5.
- Ensure failed snapshot construction rolls back partially cloned page tables, VMAs and references.

Verification:
- `test_fork_cow`: passed in a focused earlier run; it was not repeated in the final post-merge batch.
- `test_mmap_shared`: **7/8** outer assertions. The MAP_SHARED visibility check and MAP_PRIVATE isolation control passed; the only missing assertion is `shell still responsive afterwards`, because `MMAP_SHELL_ALIVE` was not observed after the test. This is recorded as an outstanding shell/serial-harness marker check, not as a demonstrated MAP_SHARED or COW failure.
- `posix2024_conf`: **96/96**.
- `smp_procstress`: **6/6**, including fork/waitpid churn on the merged tree.

Exit gate:
- Fork snapshot keeps PTE, VMA and SHM state mutually consistent.
- COW and `mprotect` preserve mapping permissions, including `PROT_NONE`.
- The synchronous TLB barrier confirms remote invalidation before the fork snapshot path proceeds beyond its completion point.
- Targeted post-merge conformance and SMP process-stress checks pass. The `mmap_shared` shell-aliveness marker remains the sole outstanding assertion in that test script.

##### G1b.5 — Bind SysV SHM attachments to address_space

**Status: pending. G1b.4 now includes the minimum SHM snapshot/inheritance handling needed by fork, but the full attachment-lifetime migration remains in this stage.**

Deliverables:
- Move SysV SHM attachment bookkeeping from TCB to `address_space_t`.
- Make attachment ownership follow the address-space lifecycle.
- Preserve correct fork inheritance and segment attachment counts.
- Ensure `CLONE_VM` threads do not create duplicate process-level attachments.
- Make detach, exec and final address-space destruction release attachments correctly.
- Preserve IPC_RMID deferred destruction semantics.

Exit gate:
- SHM attachment lifetime follows the owning address space.
- Fork, `CLONE_VM`, exec and process exit preserve correct `nattch` accounting.
- IPC_RMID releases a segment only after its final attachment disappears.

##### G1b.6 — Exec, reaper and VM edge-case closure

**Status: pending; some lifecycle call sites were touched by G1b.1, but this stage's complete audit and edge-case closure have not been performed.**

Deliverables:
- Complete execve address-space replacement semantics.
- Audit zombie reaping and final TCB reference release.
- Ensure old and new address spaces cannot be confused during exec.
- Verify VMA cleanup and backing-object release on every exit path.
- Audit mixed-range MAP_FIXED, partial munmap, mprotect, MADV_DONTNEED, page-cache writeback and SysV SHM unmap rules.
- Remove obsolete lifecycle compatibility code.

Exit gate:
- No address-space, PML4, VMA or backing-object leaks across process lifecycle operations.
- Exec, exit, reaping and VM edge-case regression tests pass.
- SMP and memory-pressure tests pass.

#### G1b overall exit gate

G1b is complete only when all six implementation stages are implemented and verified. G1b.1–G1b.4 are integrated; G1b.5–G1b.6 remain open. Passing the current G1b.4 test set does not satisfy the overall G1b gate.

Required final checks:
- Clean x86_64 kernel build after the complete G1b patch series.
- Dedicated address-space refcount and lifecycle tests, including runtime final-release behavior.
- Fork and `CLONE_VM` regression tests.
- mmap, munmap and mprotect regression tests.
- SHM fork, detach and IPC_RMID tests.
- Exec and zombie-reaper lifecycle tests.
- SMP testing, including concurrent VMA operations and address-space teardown/TLB invalidation.
- No unresolved old TCB-owned VMA metadata or PML4 ownership paths; G1b.3 removes the temporary TCB mirror. The remaining source-wide lifecycle audit is tracked in G1b.3/G1b.6.
- The unrelated FS-stage test failure must remain tracked separately and must not be used as evidence for or against G1b without a demonstrated dependency.

#### G1c — Kernel-managed shared surface object

**Status: pending.**

Deliverables:
- Define generic shared-memory object creation, mapping, rights and destruction independent of SysV SHM.
- Support mapping the same object into a client address space and the `agfxd` address space.
- Ensure mapping teardown, process exit and capability revocation are ordered safely.
- Add page-aligned surface layouts, stride/format metadata and synchronization primitives.

Exit gate:
- Two unprivileged processes can share a writable surface with no pixel-copy syscall.
- Destroying or revoking the object prevents new mappings while existing mappings are torn down safely.

### G2 — Kernel IPC and capability boundary

**Status: pending.**

Deliverables:
- Choose or extend a generic IPC transport; retain existing SysV IPC semantics separately.
- Define authenticated sender identity and capability transfer/validation.
- Add owner-bound window/surface capabilities with generation-safe handles.
- Define event/message size limits, queue backpressure, blocking and cancellation semantics.

Exit gate:
- A client cannot address another client's windows or surfaces by guessing IDs.
- Process exit revokes its capabilities and releases associated objects without leaking mappings.

### G3 — `agfxd` protocol and lifecycle

**Status: pending.**

Deliverables:
- Specify create/destroy/update/show/hide/focus/resize/commit operations.
- Specify input and window-event messages while preserving existing event numeric values where possible.
- Implement the server-side window registry and lifecycle in userspace.
- Keep the protocol independent of x86_64 syscall numbers.

Exit gate:
- A test client can create, update, resize and destroy a window through IPC only.
- Server restart/failure has a defined surface and client-notification policy.

### G4 — `libagfx` compositor and desktop migration

**Status: pending.**

Deliverables:
- Move WindowStore/Window Manager and compositor orchestration to `libagfx`.
- Reuse current Rust drawing, dirty-rect, MSDF and desktop code where the ownership model permits.
- Move wallpaper, cursor, taskbar and desktop policy to userspace.
- Add deterministic tests for z-order, clipping, damage tracking, focus and resize.

Exit gate:
- `agfxd` composes the desktop without invoking `kernel/gui` policy code.
- Existing visual features remain functional and measured performance is acceptable on target weak hardware.

### G5 — Input and display ownership

**Status: pending.**

Deliverables:
- Route keyboard, pointer and future HID events to `agfxd` through a bounded kernel event mechanism.
- Define display-session ownership and safe handoff/recovery.
- Replace privileged PID checks such as legacy GUI render/cursor ownership with capabilities.
- Keep GPU submission/resource validation in the kernel/device boundary, not in desktop policy.

Exit gate:
- Input is delivered to the correct session and focused window.
- Non-owner processes cannot change the active display or cursor state.

### G6 — Client library migration

**Status: pending.**

Deliverables:
- Keep RSBR-GUI's public Rust API while switching its internals to IPC/shared surfaces.
- Keep libauragui's public C API while switching its internals to the same protocol.
- Add compatibility coverage for existing application behavior.

Exit gate:
- Existing RSBR-GUI and libauragui applications work with `agfxd` and no kernel GUI syscalls.

### G7 — Remove kernel GUI

**Status: pending; last phase only.**

Deliverables:
- Remove old GUI syscalls and their dispatch arms after all users migrate.
- Delete `kernel/gui/` and its build integration.
- Remove obsolete C/Rust bridge functions and kernel-owned GUI state.
- Update architecture docs, syscall ABI docs, test harnesses and boot configuration.

Exit gate:
- Clean build contains no `kernel/gui` objects or unresolved GUI syscall paths.
- GUI smoke tests pass on x86_64, RV64 and AArch64 targets where display support exists.

## 5. Dependency graph

```text
G0 audit
  └── G1a backing lifetime + fork
        └── G1b address-space metadata + VM correctness
              └── G1c generic shared surfaces
                    ├── G2 IPC + capabilities
                    │     └── G3 agfxd protocol/lifecycle
                    │           ├── G4 compositor/desktop
                    │           ├── G5 input/display ownership
                    │           └── G6 client libraries
                    └───────────────────────────────┘
                                  G7 kernel/gui removal
```

G4 and G5 may be developed in parallel after the protocol and ownership contracts are stable. G6 can begin once the protocol's create/map/commit/event semantics are frozen.

## 6. Risks and deliberate non-goals

Risks:
- A stale VMA or SHMEM ID can turn a normal page fault into a use-after-free unless backing references are held across the entire fault operation.
- G1b.2 moves the VMA-list head and lock into `address_space_t` for `CLONE_VM` sharing. The targeted host test verifies the metadata aliasing model, but source-wide lock coverage, lock ordering and SMP interactions still require kernel-level validation.
- SysV SHM has its own attachment accounting and must not be conflated with anonymous SHMEM.
- Holding spinlocks across allocation, VFS I/O, PMM operations or other potentially blocking work can deadlock or cause excessive interrupt latency; new code should keep expensive work outside object/list locks.
- Shared-surface revocation and client exit must account for both server and client mappings.

Deliberate non-goals for G1a:
- Full `CLONE_VM`/address-space metadata redesign (G1b).
- New generic userspace IPC transport or GUI capability ABI (G2).
- Rewriting the current Rust renderer or desktop.
- Removing `kernel/gui/` before the userspace replacement passes the end-to-end gate.
- Claiming SMP correctness from a successful single-CPU boot or host-side metadata test alone.

## 7. Overall completion criteria

The migration is complete only when:
- Window Manager, compositor, desktop policy, focus, z-order and window lifecycle run in userspace.
- `agfxd` owns the display session through explicit capabilities.
- Clients render into shared surfaces without per-frame pixel copies through syscalls.
- Input and window events flow through the documented IPC protocol.
- RSBR-GUI and libauragui retain working client APIs.
- Kernel mechanisms are generic and contain no desktop/window policy.
- `kernel/gui/` and obsolete GUI syscalls are removed from the clean build.
- Cross-architecture and SMP regression gates pass.
