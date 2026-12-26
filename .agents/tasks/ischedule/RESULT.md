# ischedule: stateful per-CPU discipline schedulers, outer-locked balancing, hierarchical SchedDomain, and IdlePowerThread

**Date**: 2026-12-25

## Delivered
On branch `refactor/ischedule` (from `baseline/20260824` at `20ee9ac2a`), delivered in four commits:

1. `16d0aefe8` — `refactor(task): consolidate IdleThread into IdlePowerThread`
   Consolidated `IdleThread` / `ArchIdleThread` into `IdlePowerThread` / `ArchIdlePowerThread` (`idle_power_thread.{hpp,cpp}`) and removed `idle_thread.*`.
2. `8c0ab32b8` — `refactor(sched): replace flat tiers with hierarchical SchedDomain and SchedGroup`
   Replaced flat `[SameNode, OtherNode]` peer masks in `kernel/lib/sched_domain` with hierarchical `SchedDomain` chains and level-wide circular `SchedGroup` rings (`DomainLevel::{Smt, Llc, Package, Numa}`, `DomainFlags`, degenerate level folding), moved `Knob`, `pull_amount`, and `PullBudget` to `ours::task` (`steal_budget.hpp`, `steal_policy.hpp`), and attached `sched_domain()` and `llc_domain()` onto `Scheduler`.
3. `3d57c6641` — `refactor(sched): replace IScheduleOp and RunQueue with stateful ISchedule`
   Replaced `IScheduleOp`, `FairScheduler` wrapper, `RunQueue`, and `CpuSlot` with stateful `ISchedule` (`schedule.hpp`) and self-contained `FairScheduler` (`fair.hpp` / `fair.cpp`) owning `FairRunQueue` and `m_nominated`; unified slice and replenishment deadlines via `next_event(SchedTime)` and replaced `Option<Weight>` preemption checks with `unpark_preempt`, `profile_changed`, and `switched_{from,to}`.
4. Step 4 commit — `refactor(sched): move placement and outer-locked balancing into ISchedule`
   Implemented outer-locked `ISchedule::Puller` and `Scheduler::balance(BalanceMode, CpuMask)`, moved `m_load`, `m_num_runnable`, `m_next_balance`, `select_thread_cpu`, `on_thread_unpark`, `on_thread_affinity_changed`, and `balance` into `FairScheduler`, removed `Scheduler::m_total_weight`, and deleted `balancer.hpp` and `balancer.cpp`. Graduated design to `docs/design/261225/ischedule.md`.

## Verification
- `./ours check`: `format-cpp`, `format-gn`, `lint-docs`, `comments`, and `clang-tidy` (`-Wthread-safety` enabled) passed across all touched files.
- Tool unit tests: 555 passed (2 skipped).
- Host unit tests: 241 passed, 0 failed (including multi-level `Smt -> Llc -> Package -> Numa` `sched_domain` tests and `steal_budget` host tests).
- Dual-image QEMU boots (`dbg` + `rel`) and full kernel test suite (`./ours commit --base baseline/20260824 --full`): all `dbg` + `rel` self-checks, LLDB `debugger` (`cpus` across 4 online + 12 unconstructed offline CPU slots), and all kernel test suites passed.
- Four-node NUMA profile (`./ours test --profile numa 'SchedDomains.*' 'Balancer.*' 'Steal.*' 'ISchedule.*'`): 14 passed, 0 failed, 0 skipped.
- Performance measurement on QEMU TCG (`SMP=2`, `dbg.1`, 30 intervals via `./ours perf step-count`):

| Metric (QEMU TCG, SMP=2) | `20ee9ac2a` (`IScheduleOp`) | `refactor/ischedule` (`ISchedule`) |
|---|---|---|
| instructions per `Thread::Current::yield()`, median (min) | 1716 (1715) | 1698 (1697) |

Inlining `FairScheduler::evaluate_next_thread` into `pick_thread`, clearing `m_nominated` only when non-null, and deduplicating `Scheduler::arm_preemption_deadline` saved 57 instructions from the initial Step 4 build (1755 -> 1698) and 18 instructions relative to `20ee9ac2a`. Hardware latency was not measured.

## Deviations from the design
- Added `ISchedule::Puller::note_look()` so `SCHEDULE_STEAL_LOOKS` and `SCHEDULE_STEAL_NS` count only balance passes that clear policy and periodic rate-limit gates, and increment `SCHEDULE_STEAL_LOOKS` at the start of the domain scan as `Steal.IdleThreadPreemptedInItsLookLooksAgain` expects.
- Added `CpuMask const &pending` to `ISchedule::on_thread_unpark` so batch wakeups (`UnparkList`) do not kick the same idle peer CPU twice, and added `ISchedule::on_thread_affinity_changed` (corresponding to Linux `sched_class::set_cpus_allowed`) so widening a queued thread's affinity kicks an idle sibling without `Balancer::idle_cpu_for`.

## Found along the way
- Disassembly of `FairScheduler::pick_thread` and `Scheduler::prepare_next_thread` (`llvm-objdump -d -C`) revealed an unconditional `m_nominated = nullptr` cache-line store, an out-of-line call to `evaluate_next_thread`, and duplicate expansion of `arm_preemption_deadline`; all three were fixed in Step 4.
- `tools/ours/emu/lldb_ours.py` inspected `m_cpu`, `m_run_queue.m_normal_queue`, and `m_total_weight` by member name; updated in Steps 3 and 4 to read `m_curr_thread`, `m_which_cpu`, `m_fair.m_queue.m_num_queued`, and `m_fair.m_load`.

## Not done
- `DeadlineScheduler` implementation (`Discipline::Deadline`), deferred to its own task now that `ISchedule`, `next_event()`, and `switched_{from,to}` are in place.
- Multi-level group/cgroup scheduling (explicit non-goal; tree depth is fixed at two levels).
- Hardware x86 CPUID SMT/LLC cache-topology discovery (`scheduler_domains.cpp` currently builds from `mm::CpuNodeMap` via `build_node_topology()` while `build_topology()` supports all four `DomainLevel`s).
