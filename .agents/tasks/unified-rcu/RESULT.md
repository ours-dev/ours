# unified-rcu: unified Per-CPU Epoch-Counter Rcu replacing IrqRcu

**Date**: 2027-01-01

## Delivered

Implemented on branch `refactor/T-0134` (ticket `T-0134`):
- Added `ours::sync::RcuReadGuard`, `ours::sync::RcuPointer<T>`, and `ours::sync::rcu_synchronize()` in `kernel/include/ours/sync/rcu.hpp` and `kernel/kernel/sync/rcu.cpp` using a per-CPU packed `{48-bit epoch | 16-bit depth}` atomic word (`CPU_LOCAL`), `RcuCoordinator` multi-writer coalescing over `task::WaitQueue`, and a `CPU_HOTPLUG_HOOK(Rcu)` offline invariant check.
- Migrated all IRQ directory callers (`kernel/include/ours/irq/domain.hpp`, `kernel/kernel/irq/*`, `kernel/tests/irq_registry_test.cpp`) and `benches/kernel/object/handle_lookup_bench.cpp` to `ours::sync::Rcu`.
- Decoupled x86 single-PT fast paths in `kernel/arch/x86/mm/page_table.cpp` into a private `PtWalkGuard` (`AutoPreemptDisabler` + `AutoInterruptDisabler` in non-inverted teardown order) paired explicitly with `ArchVmAspace::invalidate_and_reclaim()`'s TLB shootdown IPI.
- Removed `IrqRcu` (`irq_rcu.hpp`, `irq_rcu.cpp`, `irq_rcu_test.cpp`, `docs/api/kernel/include/ours/sync/irq_rcu.hpp.md`) and replaced `IrqRcu` tests/scopes with `Rcu` (`kernel/tests/rcu_test.cpp`, `build/test_scopes.json`).

## Verification

- **Formal model (`python3 .agents/tasks/unified-rcu/model.py --all-mutations`)**:
  - `reclaim`: PASS (874 states, 8 goal states) — reader thread, hard-IRQ reentrancy, stale-epoch CAS, 2 GP rounds, CPU hotplug.
  - `coordinator`: PASS (12,448 states, 968 goal states) — 4 concurrent writers coalescing over `WaitQueue`.
  - Mutations: 7/7 caught (`skip-epoch-check`, `no-fence`, `irq-overwrite-depth`, `skip-online-check`, `target-completed-plus-1`, `wake-one-only`, `check-outside-lock`) in 0.22s.
- **Static checks (`./ours check --base develop`)**:
  - `format-cpp`, `format-gn`, `lint-docs`, `api-docs`, `comments`: PASS.
  - `clang-tidy`: PASS (16 files, 0 diagnostics).
- **Build & QEMU verification (`./ours test`)**:
  - `dbg`: PASS (`shell finished at 6.2s`, 53 passed, 13 skipped, 0 failed, 0 error lines).
  - `rel`: PASS (`shell finished at 6.2s`, 59 passed, 8 skipped, 0 failed, 8/8 required, 0 error lines).
  - `host-tests`: PASS (265 passed, 0 failed).
  - `ktest`: PASS (247 passed, 0 failed, 17 skipped across 70 suites including `Rcu`, `IrqRegistry`, `IrqDomain`, `IrqRevoke`, `mm`, `sync`).
    - `Rcu.GuardPointerAndSynchronize`: OK (`no reader: 159 us, then 7 us`; 400 rounds across 3 readers = 2383 reads, 0 dead; 4-writer coalescing, reschedule delivery, IRQ-enabled barrier, CPU offline/online barrier all passed).
    - `IrqRegistry.DomainsHoldDisjointBlocksAndRemovalWaitsForReaders`: OK.
  - `debugger`: PASS (18 commands read 4 CPUs).

## Deviations from the design

- Also updated `benches/kernel/object/handle_lookup_bench.cpp` (discovered during build) to use `RcuReadGuard` and `rcu_synchronize()`.

## Found along the way

- `T-0126`'s `M2` finding (inverted `IrqRcuReadGuard` destructor order dropping pending local reschedules) is resolved by construction in both `RcuReadGuard` and `PageTable`'s `PtWalkGuard`.
- Pre-existing tool test failure on `develop`: `test_monitor_dwarf.py` (`dwarf_fallback` reports `DWARF layout incomplete` on built `vmours`); filed as `T-0135`.

## Not done

- Asynchronous `call_rcu()` callback queues remain deferred until a kernel caller requires non-blocking deferred reclamation.
- Task branch `refactor/T-0134` is ready to merge into `develop` upon user confirmation.
