# unified-rcu: implementation plan for T-0134

**Date**: 2027-01-01
**Status**: Implemented

## Request

Replace `ours::sync::IrqRcu` with a unified non-IRQ-disabling `ours::sync::Rcu` (Per-CPU Epoch-Counter RCU with coalesced `rcu_synchronize()`), migrate `irq::DomainRegistry` and IRQ callers to `Rcu`, decouple `x86::PageTable` fast-path walks to an explicit IRQ-off guard, and remove `IrqRcu`. Ticket: `T-0134`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Phase 1 API scope | Sync `rcu_synchronize()` only vs adding `call_rcu()` | Sync `rcu_synchronize()` with multi-writer coalescing; defer `call_rcu()` | — | User approved 2027-01-01 |

## Steps

1. **Formal verification (`model.py`)**: Write and run `.agents/tasks/unified-rcu/model.py` checking per-CPU epoch reclamation (with IRQ nesting, stale epoch, hotplug, and SB fence) and `RcuCoordinator` multi-writer coalescing, including `--mutate` tests verifying every critical guard fails when removed.
2. **Implement `ours::sync::Rcu` & `Rcu` tests (TDD)**: Add `kernel/include/ours/sync/rcu.hpp`, `kernel/kernel/sync/rcu.cpp`, and `kernel/tests/rcu_test.cpp` (testing non-IRQ-disabling guards, reschedule delivery, multi-writer coalescing, cross-CPU barrier, stress, hotplug); update `kernel/kernel/sync/BUILD.gn`, `kernel/tests/BUILD.gn`, and `build/test_scopes.json`.
3. **Migrate IRQ callers & decouple x86 `PageTable`**: Switch `kernel/include/ours/irq/domain.hpp`, `kernel/kernel/irq/*`, `kernel/tests/irq_registry_test.cpp`, and `kernel/include/ours/cpu.hpp` comments to `Rcu`; replace `IrqRcuReadGuard` in `kernel/arch/x86/mm/page_table.cpp` with explicit `PtWalkGuard`; delete `irq_rcu.hpp`, `irq_rcu.cpp`, `irq_rcu_test.cpp`, and update `docs/api/`.
4. **Format, tidy, API docs, build, and QEMU verification**: Run `./ours check --fix`, `clang-tidy`, `./ours check api`, and `./ours test` across `Rcu`, `IrqRegistry`, and x86 paging tests plus full boot smoke; record results in `RESULT.md`.

## Files

- Create `.agents/tasks/unified-rcu/DESIGN.md`
- Create `.agents/tasks/unified-rcu/PLAN.md`
- Create `.agents/tasks/unified-rcu/model.py`
- Create `kernel/include/ours/sync/rcu.hpp`
- Create `kernel/kernel/sync/rcu.cpp`
- Create `kernel/tests/rcu_test.cpp`
- Delete `kernel/include/ours/sync/irq_rcu.hpp`
- Delete `kernel/kernel/sync/irq_rcu.cpp`
- Delete `kernel/tests/irq_rcu_test.cpp`
- Delete `docs/api/kernel/include/ours/sync/irq_rcu.hpp.md`
- Create/update `docs/api/kernel/include/ours/sync/rcu.hpp.md` and IRQ API docs
- Edit `kernel/kernel/sync/BUILD.gn`
- Edit `kernel/tests/BUILD.gn`
- Edit `build/test_scopes.json`
- Edit `kernel/include/ours/cpu.hpp`
- Edit `kernel/include/ours/irq/domain.hpp`
- Edit `kernel/kernel/irq/domain.hpp`
- Edit `kernel/kernel/irq/domain.cpp`
- Edit `kernel/kernel/irq/domain_registry.hpp`
- Edit `kernel/kernel/irq/domain_registry.cpp`
- Edit `kernel/kernel/irq/line_access.hpp`
- Edit `kernel/kernel/irq/mod.cpp`
- Edit `kernel/tests/irq_registry_test.cpp`
- Edit `kernel/arch/x86/kernel/include/ours/arch/x86/page_table.hpp`
- Edit `kernel/arch/x86/mm/page_table.cpp`
- Edit `kernel/arch/x86/mm/arch_vm_aspace.cpp`

## Test plan

- `python3 .agents/tasks/unified-rcu/model.py --all-mutations`: 0 safety/liveness violations on clean design; 100% of mutations fail.
- `./ours check --base develop`: clang-format, clang-tidy, API docs, and task docs all PASS.
- `./ours test --scope rcu` / full `./ours test` (dbg + rel QEMU boot + `Rcu`, `IrqRegistry`, paging ktests + host tests): 0 failures.
