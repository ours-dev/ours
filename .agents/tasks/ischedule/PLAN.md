# ischedule: four-step migration to ISchedule, IdlePowerThread, and hierarchical SchedDomain

**Date**: 2026-12-25
**Status**: Implemented

## Request

Redesign `IScheduleOp` as `ISchedule` (modeled on Linux `struct sched_class`, except each per-CPU `ISchedule` instance directly owns and manages its discipline's run queue so no composite `RunQueue` is needed), keep all spinlock and migration-locking mechanics in outer `Scheduler`, consolidate `IdleThread` into `IdlePowerThread`, and refactor `sched_domain` into a pure hierarchical `SchedDomain` + `SchedGroup` topology decoupled from work-stealing policy. Scope ends before implementing `DeadlineScheduler`, group scheduling, or x86 CPUID cache-topology parsing.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Tree depth & interface | Two-level `Scheduler` -> `ISchedule` (virtual) in `schedule.hpp` | Two-level virtual `ISchedule` | | Confirmed (2026-12-25) |
| Queue & lock ownership | Each `ISchedule` owns its queue & SMP policy; outer `Scheduler` handles all locks (`RunQueueGuard`, `Puller`) and IPIs | Outer locking + self-contained `FairScheduler` | | Confirmed (2026-12-25) |
| Method surface | `pick_thread`, `next_event` (no `slice_left`), `unpark_preempt`, `profile_changed`, `select_thread_cpu`, `on_thread_{init,unpark,migrated,dead}`, `on_cpu_{online,offline}`, `balance` | As listed in `DESIGN.md` | | Confirmed (2026-12-25) |
| `IdlePowerThread` | Consolidate `idle_thread.*` into `idle_power_thread.*` (`IdlePowerThread` / `ArchIdlePowerThread`) | Consolidate in Step 1 | | Confirmed (2026-12-25) |
| `SchedDomain` | Hierarchical `SchedDomain` + circular `SchedGroup` ring; move `Knob` / `PullBudget` to `ours::task` | Refactor in Step 2 before `FairScheduler` SMP migration | | Confirmed (2026-12-25) |

## Steps

1. **Consolidate `IdleThread` into `IdlePowerThread`**
   - **What**: Move `IdleThread` (`idle_thread.hpp` / `idle_thread.cpp`) into the existing stub `idle_power_thread.hpp` and `idle_power_thread.cpp` as `IdlePowerThread`, and rename `ArchIdleThread` (`arch/x86/kernel/include/ours/arch/idle_thread.hpp`, `arch/x86/kernel/task/idle_thread.cpp`) to `ArchIdlePowerThread` (`arch/idle_power_thread.hpp`, `task/idle_power_thread.cpp`). Update callers, `BUILD.gn`, `build/test_scopes.json`, and API docs.
   - **Why now**: Isolates the mechanical type/file consolidation from scheduler protocol and topology changes so later diffs focus purely on scheduling logic.
   - **Specifying test first**: Update `kernel/tests/idle_test.cpp`, `kernel/tests/hotplug_test.cpp`, and `kernel/tests/charge_test.cpp` to target `IdlePowerThread` / `ArchIdlePowerThread` first (red compile check), then complete the consolidation.
   - **Verification**: `./ours check`, dual-image boot, and `./ours test` on `Idle`, `Hotplug`, `Charge`, and `Steal` suites.
   - **Commit**: `refactor(task): consolidate IdleThread into IdlePowerThread`

2. **Refactor `sched_domain` into hierarchical `SchedDomain` + `SchedGroup` and strip steal policy**
   - **What**: Replace flat `TierKind` / `Domains` in `kernel/lib/sched_domain/include/sched_domain/sched_domain.hpp` with pure `DomainLevel`, `DomainFlags`, `SchedGroup` (circular ring per level), `SchedDomain` (bottom-up `parent`/`child` chain with `span` including owner and degenerate-level folding), and `TopologyStorage` / `build_topology()`. Move `Knob`, `KnobInfo`, `pull_amount`, and `PullBudget` into `kernel/include/ours/task/steal_policy.hpp` (with a pure sub-header testable on host). Attach `sched_domain()` and `llc_domain()` onto `Scheduler` via `scheduler_domains.cpp` and adapt existing callers.
   - **Why now**: Establishes the pure `rq->sd` and `sd_llc` topology API before `FairScheduler` adopts `SchedDomain` / `SchedGroup` for `select_thread_cpu` and `balance`.
   - **Specifying test first**: Rewrite `kernel/lib/sched_domain/test/sched_domain_test.cpp` first to assert multi-level (`Smt -> Llc -> Package -> Numa`) ring invariants, degenerate collapsing, owner-inclusive `span`, and `llc_domain` selection, while moving `Knob` / `PullBudget` host tests into their own host test suite.
   - **Verification**: Host unit tests (`./ours test //kernel/lib/sched_domain/test:sched_domain`), `./ours check`, and kernel `SchedDomains`, `StealPolicy`, `Balancer`, and `Steal` suites (including `--numa`).
   - **Commit**: `refactor(sched): replace flat tiers with hierarchical SchedDomain and SchedGroup`

3. **Introduce `ISchedule`, retire `RunQueue` and `CpuSlot`, and internalize `FairScheduler` single-CPU queue state**
   - **What**: Define `ISchedule` in `kernel/include/ours/task/schedule.hpp`, delete `schedule_op.hpp`, `fair_scheduler.hpp`, and `run_queue.hpp`, move CPU clock and current-thread fields directly onto `Scheduler`, and fold `Fair`'s outer methods into `FairScheduler final : public ISchedule` (`fair.hpp` / `fair.cpp`) owning `FairRunQueue` and `m_nominated` directly. Switch `update_thread` to return `bool`, replace `slice_left` with unified `next_event(SchedTime now)`, replace `evaluate_preempt` with `unpark_preempt` + `profile_changed` + `switched_{from,to}`, and wire `on_thread_{init,unpark,migrated,dead}` and `on_cpu_{online,offline}`.
   - **Why now**: Establishes the zero-backdoor single-CPU parent-child contract and eliminates `RunQueue` / `CpuSlot` while keeping SMP behavior observable before moving balancing.
   - **Specifying test first**: Add kernel tests verifying `FairScheduler`-scoped `yield_to` nomination lifecycle (cleared on non-`Save` dequeue, preserved across PI `Save`/`Restore`), `next_event(now)` deadlines across switch-in vs kept vs idle states, and `profile_changed` preemption without `Option<Weight>`.
   - **Verification**: `./ours check` (including `-Wthread-safety`), dual-image boot, and kernel `Fair`, `Charge`, `Pi`, `Placement`, `Hotplug`, and LLDB `debugger` checks.
   - **Commit**: `refactor(sched): replace IScheduleOp and RunQueue with stateful ISchedule`

4. **Move SMP placement and outer-locked balancing behind `ISchedule`, retiring `Scheduler::Balancer` and `Scheduler::m_total_weight`**
   - **What**: Implement `Scheduler::Puller` and `Scheduler::balance(BalanceMode, CpuMask)` in `Scheduler` (owning all two-lock `victim -> thief` acquisitions, `on_cpu` / `Placement::Migrating` transitions, and IPIs); implement `FairScheduler::select_thread_cpu` (using `llc_domain()` fast idle bitmask lookup + `SchedGroup` walk), `FairScheduler::on_thread_unpark` (idle-sibling kick mask), and `FairScheduler::balance` (owning atomic `m_load`, `m_num_runnable`, and `m_next_balance`). Delete `balancer.hpp`, `balancer.cpp`, and `Scheduler::m_total_weight`. Update `IdlePowerThread::loop()`, `commands/steal_policy.cpp`, `tools/ours/emu/lldb_ours.py`, `scheduler_test_access.hpp`, `balancer_test.cpp`, `steal_test.cpp`, `build/test_scopes.json`, `.agents/skills/kernel-design/references/task.md`, and `docs/changes/`.
   - **Why now**: Completes the Linux `sched_class` responsibility split so root `Scheduler` is completely free of `Weight` and discipline-specific balancing heuristics.
   - **Specifying test first**: Update `balancer_test.cpp`, `steal_test.cpp`, and `scheduler_test_access.hpp` first to assert per-discipline `FairScheduler` weight accounting, LLC idle placement, and `Scheduler::balance(BalanceMode, victims)` behavior with no `m_total_weight` on `Scheduler`.
   - **Verification**: `./ours commit --base baseline/20260824 --full` (all script, host, `dbg` + `rel` boot, NUMA, 282+ kernel tests, and LLDB `debugger` checks) plus `./ours perf step-count` / `switch.bench` measurement against `20ee9ac2a`.
   - **Commit**: `refactor(sched): move placement and outer-locked balancing into ISchedule`

## Files

- `kernel/include/ours/task/idle_power_thread.hpp` — populate `IdlePowerThread` (replaces empty stub and `idle_thread.hpp`)
- `kernel/kernel/task/idle_power_thread.cpp` — new: moved from `idle_thread.cpp`, calls `scheduler.balance(BalanceMode::Idle)`
- `kernel/include/ours/task/idle_thread.hpp` — delete
- `kernel/kernel/task/idle_thread.cpp` — delete
- `kernel/arch/x86/kernel/include/ours/arch/idle_power_thread.hpp` — new: `ArchIdlePowerThread` (replaces `arch/idle_thread.hpp`)
- `kernel/arch/x86/kernel/task/idle_power_thread.cpp` — new: moved from `arch/x86/kernel/task/idle_thread.cpp`
- `kernel/arch/x86/kernel/include/ours/arch/idle_thread.hpp` — delete
- `kernel/arch/x86/kernel/task/idle_thread.cpp` — delete
- `kernel/lib/sched_domain/include/sched_domain/sched_domain.hpp` — pure hierarchical `SchedDomain`, circular `SchedGroup`, `DomainLevel`, `DomainFlags`, `TopologyStorage`, `build_topology()`
- `kernel/lib/sched_domain/test/sched_domain_test.cpp` — host tests for multi-level `SchedDomain` / `SchedGroup` topology and degenerate folding
- `kernel/include/ours/task/steal_policy.hpp` — absorb `Knob`, `KnobInfo`, `pull_amount`, and `PullBudget` from `sched_domain`
- `kernel/include/ours/task/steal_budget.hpp` — pure header for `Knob` metadata, `pull_amount`, and `PullBudget` shared with host tests
- `kernel/kernel/task/scheduler_domains.cpp` — build `TopologyStorage` from `mm::CpuNodeMap` and wire `m_sched_domain` / `m_llc_domain` on `Scheduler`
- `kernel/include/ours/task/schedule.hpp` — define `ISchedule`, `ISchedule::Puller`, `BalanceMode`, `EnqueueOptions`, `DequeueOptions`
- `kernel/include/ours/task/schedule_op.hpp` — delete
- `kernel/include/ours/task/fair_scheduler.hpp` — delete (merged into `fair.hpp`)
- `kernel/include/ours/task/run_queue.hpp` — delete (`RunQueue` and `CpuSlot` retired)
- `kernel/include/ours/task/balancer.hpp` — delete (`Scheduler::Balancer` retired)
- `kernel/kernel/task/balancer.cpp` — delete (Fair balancing moved to `fair.cpp`, transport to `scheduler.cpp`)
- `kernel/include/ours/task/fair.hpp` — `FairRunQueue` and `FairScheduler final : public ISchedule`
- `kernel/kernel/task/fair.cpp` — `FairScheduler` implementation (EEVDF algorithm preserved; owns `m_nominated`, `m_load`, `select_thread_cpu`, `on_thread_unpark`, `balance`)
- `kernel/include/ours/task/scheduler.hpp` — root `Scheduler` owning `m_rqlock`, clock, `m_sched_domain`/`m_llc_domain`, `Puller`, `balance()`, and `ISchedule` table
- `kernel/kernel/task/scheduler.cpp` — dispatch via `ISchedule`, `arm_preemption_deadline` via `next_event`, `Puller` two-lock transport
- `kernel/kernel/task/scheduler_pi.cpp` — `profile_changed` and cross-discipline `switched_from` / `switched_to`
- `kernel/kernel/task/BUILD.gn` — update source list and host test targets
- `kernel/arch/x86/kernel/BUILD.gn` — update `idle_power_thread.cpp` source
- `kernel/commands/cpu.cpp`, `kernel/commands/idle.cpp`, `kernel/commands/steal_policy.cpp` — update `IdlePowerThread` and balance counter accessors
- `kernel/tests/scheduler_test_access.hpp`, `kernel/tests/sched_domain_test.cpp`, `kernel/tests/balancer_test.cpp`, `kernel/tests/steal_test.cpp`, `kernel/tests/idle_test.cpp`, `kernel/tests/hotplug_test.cpp`, `kernel/tests/charge_test.cpp` — update and add `ISchedule` / `SchedDomain` tests
- `tools/ours/emu/lldb_ours.py` — update LLDB `cpus` inspection for `Scheduler` and `FairScheduler` member layout
- `build/test_scopes.json` — update moved/deleted scheduler and idle file paths
- `docs/api/...`, `docs/changes/261225/kernel-task-sched.md`, `.agents/skills/kernel-design/references/task.md` — sync generated API docs, change log, and settled design notes

## Test plan

- `./ours check docs` on `.agents/tasks/ischedule/DESIGN.md` and `PLAN.md` -> `no violations`.
- Step 1: `./ours check` && `./ours test Idle Hotplug Charge Steal` -> `dbg` + `rel` boot clean, all cases PASS.
- Step 2: `./ours test //kernel/lib/sched_domain/test:sched_domain SchedDomains StealPolicy` and `--numa` -> host tests PASS, single-node and multi-node kernel topology tests PASS.
- Step 3: `./ours check` && `./ours test Fair Charge Pi Placement Hotplug` + `./ours debug` LLDB `cpus` probe -> all cases PASS, `-Wthread-safety` clean, offline CPU canary slots remain unconstructed.
- Step 4: `./ours commit --base baseline/20260824 --full` -> 555+ tool tests, 240+ host tests, `dbg` + `rel` boots, NUMA steal/balancer suites, all 282+ kernel tests PASS, `debugger PASS`, plus `./ours perf step-count` / `switch.bench` reported in `RESULT.md`.
