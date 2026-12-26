# kernel-task-sched changes

## Stateful ISchedule queue autonomy, outer-locked Puller balancing, hierarchical SchedDomain, and IdlePowerThread (2026-12-25)

**Files**
- `idle_power_thread.hpp`, `idle_power_thread.cpp`, `arch/x86/.../idle_power_thread.{hpp,cpp}` — consolidate `IdleThread` / `ArchIdleThread` into `IdlePowerThread` / `ArchIdlePowerThread` (`idle_thread.*` deleted)
- `kernel/lib/sched_domain/include/sched_domain/sched_domain.hpp`, `sched_domain_test.cpp` — replace flat `[SameNode, OtherNode]` masks and policy knobs with hierarchical `SchedDomain` + shared circular `SchedGroup` rings (`DomainLevel::{Smt, Llc, Package, Numa}`, `DomainFlags`, degenerate level folding)
- `steal_budget.hpp`, `steal_policy.hpp`, `steal_budget_test.cpp`, `scheduler_domains.cpp` — move `Knob`, `pull_amount`, and `PullBudget` to `ours::task`; attach `sched_domain()` and `llc_domain()` onto `Scheduler`
- `schedule.hpp` — define `ISchedule`, `ISchedule::Puller`, and `BalanceMode` (`schedule_op.hpp`, `fair_scheduler.hpp`, `run_queue.hpp`, `balancer.hpp`, and `balancer.cpp` deleted)
- `fair.hpp`, `fair.cpp` — fold `Fair` into `FairScheduler final : public ISchedule` owning `FairRunQueue`, `m_nominated`, `m_load`, `m_num_runnable`, `m_next_balance`, `select_thread_cpu`, `on_thread_unpark`, `on_thread_affinity_changed`, and `balance`
- `scheduler.hpp`, `scheduler.cpp`, `scheduler_pi.cpp` — direct CPU clock/current fields on `Scheduler`, `arm_preemption_deadline` via `next_event`, `unpark_preempt` + `profile_changed` + `switched_{from,to}`, `Scheduler::balance` and two-lock `ISchedule::Puller::pull_from`, zero `Weight` on `Scheduler`
- `ischedule_test.cpp`, `sched_domain_test.cpp`, `balancer_test.cpp`, `steal_test.cpp`, `scheduler_test_access.hpp`, `tools/ours/emu/lldb_ours.py` — contract tests and updated LLDB `cpus` member layout

**Symptom**
`Fair` still mutated root `Scheduler` state out-of-band through `CpuSlot &` (`mark_preempt_pending()`, `nominate()`), root `Scheduler` summed `Weight` across all disciplines and placed Fair's `yield_to` nominee ahead of higher-ranked disciplines, `slice_left()` could not arm a replenishment deadline across disciplines or on an idle CPU, and `sched_domain` mixed flat peer masks with Fair's steal-policy knobs.

**Cause**
`sched-tree` introduced `IScheduleOp` as a thin wrapper around `RunQueue` and `CpuSlot` to avoid touching `fair.*` and `balancer.*`, leaving queue ownership, directed-yield nomination, timer horizons, and cross-CPU load balancing split across `Scheduler`, `RunQueue`, `Balancer`, and `sched_domain`.

**Change**
Replaced `IScheduleOp`, `RunQueue`, `CpuSlot`, and `Scheduler::Balancer` with stateful per-CPU `ISchedule` instances (`FairScheduler`) modeled on Linux `struct sched_class` boundaries, except each `ISchedule` instance directly owns its discipline run queue while outer `Scheduler` retains 100% of spinlock acquisitions (`RunQueueGuard`, two-lock `ISchedule::Puller`) and IPI delivery. Unified slice and replenishment deadlines behind `ISchedule::next_event(SchedTime)`, split preemption checks into `unpark_preempt`, `profile_changed`, and `switched_{from,to}`, refactored `sched_domain` into hierarchical `SchedDomain` + circular `SchedGroup` rings, and consolidated `IdleThread` into `IdlePowerThread`.

**Reference**
Linux `struct sched_class`, `struct sched_domain` / `struct sched_group` (`kernel/sched/sched.h`, `kernel/sched/topology.c`, `kernel/sched/fair.c`); Zircon `IdlePowerThread` (`zircon/kernel/kernel/idle_power_thread.cc`).

**Verification**
Host unit tests (241 passed, including 4-level `Smt -> Llc -> Package -> Numa` `sched_domain` ring/collapsing tests and `steal_budget` host tests), 555 tool tests, `dbg` + `rel` dual-image QEMU boots, 4-node NUMA boot (`SchedDomains.*`, `Balancer.*`, `Steal.*`, `ISchedule.*`: 14/14 passed, 0 skipped), full kernel test suite, and LLDB `debugger` check (`cpus` over 4 active + 12 unconstructed offline CPU slots). QEMU TCG (`SMP=2`, `dbg.1`, 30 intervals) guest instructions per `Thread::Current::yield()` (`switch.bench`): median `1698` (min `1697`), down 18 instructions from `1716` (min `1715`) at `20ee9ac2a`.

**Deliberately not done**
No `DeadlineScheduler` implementation, no multi-level group scheduling, and no x86 CPUID SMT/LLC hardware parser yet (`scheduler_domains.cpp` feeds `mm::CpuNodeMap` into `build_node_topology` until `phys` exports cache/SMT relations).

**How it was found**
Architectural review while preparing `ISchedule` for `DeadlineScheduler` and per-discipline queue autonomy.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does `ISchedule::balance()` move threads through `ISchedule::Puller` instead of locking peer run queues itself?
2. Why does storing `m_nominated` inside `FairScheduler` rather than root `Scheduler` prevent cross-discipline priority inversion, and what happens to `m_nominated` across PI `Save`/`Restore` vs migration?
3. Why does `Scheduler::arm_preemption_deadline()` query `next_event()` on higher-ranked disciplines even when a lower-ranked thread or `IdlePowerThread` is chosen to run?

## The scheduler is a root and one child per discipline behind IScheduleOp (2026-12-25)

**Files**
- `schedule_op.hpp` — new: `IScheduleOp`
- `fair_scheduler.hpp` — new: `FairScheduler`
- `run_queue.hpp` — `CpuSlot`; `RunQueue` is Fair's queue and a view of the CPU
- `schedule.hpp` — `class Schedule` removed
- `scheduler.hpp`, `scheduler.cpp`, `scheduler_pi.cpp` — the lock, `CpuSlot` and the children; dispatch through them
- `init.cpp` — a comment naming a moved field
- `scheduler_test_access.hpp`, `tools/ours/emu/lldb_ours.py` — read the moved members

**Symptom**
Latent, cannot be triggered today. A second discipline would have been handed the whole run queue, the other's queue and the lock included, and added a case to eleven switches.

**Cause**
One object held the lock, the CPU's facts and Fair's queue, so whatever was given its own queue was given everything.

**Change**
Before: `Schedule::enqueue_thread(discipline, run_queue, thread, options)`, a switch to a static function. After: `op_of(discipline).enqueue_thread(thread, options)`, a virtual call on a child that owns its queue. The lock moved from `RunQueue` to `Scheduler`. Rejected: a `concept` and `ustl::Dyn` (the user chose a base class); moving Fair's functions into `FairScheduler` (it rewrites `fair.*`).

**Reference**
Linux `struct sched_class` and `struct cfs_rq` under `kernel/sched/core.c`.

**Verification**
`./ours test --all --force` before and after: both boots, 240 host tests and 282 kernel tests passed, 18 skipped. `./ours check` passes. A probe that reaches `op_of()` or `m_ops` without the lock is refused by `-Wthread-safety`. Cost, QEMU TCG with 2 CPUs: guest instructions per `Thread::Current::yield()` (`switch.bench`, dbg.1, 30 intervals) median 1665 to 1716, minimum 1664 to 1715; `preemptdeadline.bench` hand-off under `-icount`, 4811 to 4907 ns a switch. `yield()`'s static closure has 13 indirect calls where it had none; its byte count no longer includes `Fair` and is not comparable. Not measured: hardware.

**Deliberately not done**
No `next_event()` on `IScheduleOp`: a child will need to say when it wants a pick while another's thread runs, once a Deadline discipline exists, and until then no implementation would answer and no test could reach the call. No `DeadlineScheduler`. `fair.*` is unchanged, so `RunQueue` remains as the view `Fair` takes.

**How it was found**
None

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is the run queue lock the root's and no child's?
2. What can `Fair` still ask of the CPU, and why is that not a call to `Scheduler`?
3. Why must a Deadline child be asked about the next pick while a Fair thread runs?
