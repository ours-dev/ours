# deadline-pi: implementation plan for dynamic PI propagation and DeadlineScheduler

**Date**: 2026-12-25
**Status**: Implemented

## Request

Implement the four empty dynamic priority-inheritance update lambdas in
`kernel/kernel/task/scheduler_pi.cpp` (`thread_base_profile_changed`,
`upstream_thread_base_profile_changed`, `join_node_to_pi_graph`, and
`split_node_from_pi_graph`) together with `Discipline::Deadline` profiles,
Zircon-style non-throttling CBS/EDF `DeadlineScheduler`, and multi-hop
`WaitQueueBase` / `OwnedWaitQueue` deadline propagation in an isolated worktree
(`feat/deadline-pi`), keeping `FairScheduler` (`fair.hpp` / `fair.cpp`)
untouched and submitting the full design for review before writing production
code.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Scope of dynamic PI enablement | 1. Include `Discipline::Deadline` + `DeadlineScheduler` + 4 PI ops; 2. `Normal`-only refactor | Option 1: full `Deadline` + dynamic PI | — | Option 1 (`1`, 2026-12-25) |
| Deadline budget exhaustion model | A. Linux-style throttled freeze + replenishment timer; B. Zircon-style non-throttling CBS period advance | Option B: Zircon-style non-throttling CBS/EDF | — | Option B (`B`, 2026-12-25) |
| `Fair` (`Discipline::Normal`) interaction under PI | 1. Keep `FairScheduler` EEVDF `Save`/`Restore` + `debt_aside` untouched; 2. Rewrite `Fair` PI callbacks | Option 1: keep `FairScheduler` untouched | Asked agent to evaluate | Option 1 (`yes`, 2026-12-25) |

## Steps

1. **Step 1 — Deadline fixed-point types, profile model, and CBS math helpers**
   - **What**: Add `Utilization` (`ffl::Fixed<i64, 30>`),
     `MAX_DEADLINE_UTILIZATION`, `DeadlineParams`, and CBS lag / period
     reconstruction helpers (`DeadlineDynamicState`, live lag evaluation, and
     $O(1)$ period rollover / reconstruction); extend `BaseProfile`,
     `InheritedProfile`, `EffectiveProfile`, and
     `Profile::recompute_effective_profile()` for `Normal`, `Deadline`, and
     mixed `Normal + Deadline` profiles without altering `Normal`-only weight
     behavior.
   - **Why first**: Separates pure fixed-point and CBS conservation algebra from
     locks and queues so every numeric invariant is proved deterministically on
     the host before kernel integration.
   - **Test-first specification**: Compile-time `static_assert`s and a new
     host-side unit test target exercising `DeadlineParams` precision,
     utilization capping, profile recomputation, rollover lag invariance, and
     exact lag conservation across simulated `join`, `split`, and base-profile
     overrides.
   - **Verification**: `./ours check` and `./ours test` (host tests + existing
     kernel smoke).
   - **Commit**: `feat(sched): add Utilization, DeadlineParams, and CBS profile math`

2. **Step 2 — Single- and multi-thread `DeadlineScheduler` (`ISchedule`)**
   - **What**: Add `SchedulerState::DeadlineState m_deadline`,
     `Scheduler::queue_clock() const`, `DeadlineRunQueue`, and
     `DeadlineScheduler final : public ISchedule` (`deadline.hpp`,
     `deadline.cpp`), register `m_deadline` in
     `Scheduler::m_schedules[Discipline::Deadline]`, and wire
     `Scheduler::init(cpunum)` and `SchedulerTestAccess` inspection helpers
     (with baseline single-CPU/idle-first `select_thread_cpu`).
   - **Why second**: Establishes standalone CBS/EDF queueing, preemption,
     non-throttling period rollover, CBS wakeup anti-amplification, bounded
     `yield_thread`, and tickless `next_event` timer arming before adding
     cross-thread PI graph mutations.
   - **Test-first specification**: Failing in-kernel `KTEST(DeadlineSched, ...)`
     suite (`kernel/tests/deadline_sched_test.cpp`) specifying EDF execution
     order, strict preemption over `Normal`, CBS wakeup rule (preserving spent
     budget across short sleep vs fresh period after virtual time), period
     rollover sharing between two `Deadline` threads, bounded `yield()`, and
     preemption timer deadlines.
   - **Verification**: `./ours commit` (`./ours check` + dual-image `dbg` and
     `rel` boots running `DeadlineSched.*`, `ISchedule.*`, `Fair*`, `Preempt.*`).
   - **Commit**: `feat(sched): implement non-throttling CBS/EDF DeadlineScheduler`

3. **Step 3 — Wait-queue deadline keys, `OwnedWaitQueue` propagation, and the 4 dynamic PI operations**
   - **What**: Rank `WaiterState::QueueKey` by `(Discipline, finish, seq)`;
     generalize `WaiterState` PI contribution to `InheritedProfile`; update
     `OwnedWaitQueue::begin_propagate`, `complete_propagate`,
     `disown_all_queues`, `ipv_is_the_waiters_sum`, and
     `inherited_is_the_owned_sum` to propagate `(inherited_weight,
     uncapped_utilization, min_deadline)` and invoke `Scheduler` PI hooks on
     both `OwnedWaitQueue` and `Thread` hops; implement all four dynamic CBS/EDF
     update lambdas in `kernel/kernel/task/scheduler_pi.cpp`.
   - **Why third**: Activates end-to-end static and dynamic PI across `Thread`
     and `OwnedWaitQueue` chains once both profile math (Step 1) and
     `DeadlineScheduler` (Step 2) are in place.
   - **Test-first specification**: Failing in-kernel `KTEST(DeadlinePi, ...)`
     suite (`kernel/tests/deadline_pi_test.cpp`) specifying all 4 PI entry
     points:
     - `thread_base_profile_changed`: `Normal <-> Deadline` and
       `Deadline <-> Deadline` live override conserving lag and updating armed
       preemption timers.
     - `join_node_to_pi_graph` & `split_node_from_pi_graph`: `Normal` mutex
       owner promoted to urgent `Deadline` waiter's deadline, deducting owner CPU
       time from waiter's remaining slice on release, and restoring owner's
       saved `Fair` EEVDF state cleanly.
     - Multi-waiter `min_deadline` tightening and loosening on wake/timeout.
     - Unowned `OwnedWaitQueue` lag accrual followed by `assign_owner`.
     - 3-hop `Thread -> OWQ -> Thread -> OWQ -> Thread` chain propagation with
       mid-chain timeout and mixed `Normal + Deadline` contributors.
     - `WaitQueue` and `RwLock` wake ordering with `Deadline` contenders.
   - **Verification**: `./ours commit` (`./ours check` + dual-image boots
     running `DeadlinePi.*`, `WaitKey.*`, `PiPropagate.*`, `PiChain*`, `Mutex*`,
     `RwLockPi.*`, `FairDebt.*`).
   - **Commit**: `feat(sched): implement dynamic CBS/EDF priority-inheritance propagation`

4. **Step 4 — SMP deadline placement & balancing, stress tests, LLDB support, and design graduation**
   - **What**: Complete SMP `DeadlineScheduler::select_thread_cpu` (utilization
     headroom + `llc_domain` / `sched_domain` locality), `on_thread_unpark` /
     `on_thread_affinity_changed` peer kicks, and outer-locked
     `DeadlineScheduler::balance(BalanceMode, Puller &)`; update
     `tools/ours/emu/lldb_ours.py` (`cpus` and `kthread` for `Deadline`); add
     multi-CPU balancing and PI stress tests; verify hot-path instruction count;
     and graduate the accepted design to `docs/design/` and close `RESULT.md`.
   - **Why fourth**: Completes multi-CPU load distribution and observability on
     top of verified single-queue EDF and PI semantics, then runs full
     pre-merge verification.
   - **Test-first specification**: Failing `KTEST(DeadlineBalance, ...)` and
     `KTEST(DeadlinePiStress, ...)` suites (`kernel/tests/deadline_balance_test.cpp`,
     `kernel/tests/deadline_pi_stress_test.cpp`) verifying idle/periodic pull of
     queued `Deadline` threads across CPUs/NUMA nodes and race-free concurrent
     PI overrides/handoffs across all online CPUs, plus LLDB `cpus`/`kthread`
     check.
   - **Verification**: 4-node NUMA boot, `./ours debug`, `./ours perf step-count`
     on `Thread::Current::yield()`, and
     `./ours commit --base baseline/20260824 --full`.
   - **Commit**: `feat(sched): add SMP deadline balancing, stress tests, and lldb support`

## Files

- `.agents/tasks/deadline-pi/DESIGN.md` — Created: full CBS/EDF and dynamic PI design.
- `.agents/tasks/deadline-pi/PLAN.md` — Created: 4-step TDD implementation plan.
- `.agents/tasks/deadline-pi/RESULT.md` — Created in Step 4: delivery and verification record.
- `docs/design/261225/deadline-pi.md` — Created in Step 4: graduated design document.
- `.agents/skills/kernel-design/references/task.md` — Updated in Step 4: record settled `DeadlineScheduler` and dynamic PI decisions.
- `kernel/include/ours/task/scheduler_types.hpp` — Updated in Step 1: add `Utilization`, `DeadlineParams` forward/types, and `DeadlineScheduler` forward declaration.
- `kernel/include/ours/task/scheduler_profiles.hpp` — Updated in Step 1: add `MAX_DEADLINE_UTILIZATION`, `DeadlineParams`, CBS dynamic math helpers, and deadline fields/recomputation on `BaseProfile`, `InheritedProfile`, `EffectiveProfile`, and `Profile`.
- `kernel/include/ours/task/scheduler_state.hpp` — Updated in Step 2: add `DeadlineState m_deadline` and `DeadlineScheduler` friendship/accessors.
- `kernel/include/ours/task/deadline.hpp` — Created in Step 2: `DeadlineRunQueue` and `DeadlineScheduler final : public ISchedule`.
- `kernel/kernel/task/deadline.cpp` — Created in Step 2 (extended in Step 4): CBS/EDF queue operations, preemption, period rollover, SMP placement, and outer-locked balancing.
- `kernel/include/ours/task/scheduler.hpp` — Updated in Step 2: embed `DeadlineScheduler m_deadline`, register `&m_deadline` in `m_schedules`, and expose `queue_clock() const`.
- `kernel/kernel/task/scheduler.cpp` — Updated in Step 2: initialize `m_deadline.init(cpunum)` in `Scheduler::init`.
- `kernel/kernel/task/BUILD.gn` — Updated in Step 2: add `deadline.cpp` to `source_set("scheduler")` and host profile math test target.
- `kernel/include/ours/task/wait_queue_base.hpp` — Updated in Step 3: add `Discipline` rank to `WaiterState::QueueKey` and `InheritedProfile m_pi_profile` to `WaiterState`.
- `kernel/kernel/task/wait_queue_base.cpp` — Updated in Step 3: compute `QueueKey` for both `Deadline` and `Normal` waiters.
- `kernel/include/ours/task/owned_wait_queue.hpp` — Updated in Step 3: add `DeadlineDynamicState m_dynamic_deadline` and full `effective_profile()` on `OwnedWaitQueue`.
- `kernel/kernel/task/owned_wait_queue.cpp` — Updated in Step 3: propagate `(inherited_weight, uncapped_utilization, min_deadline)`, handle `min_deadline` recomputation, and invoke `Scheduler` PI hooks on `OwnedWaitQueue` hops.
- `kernel/kernel/task/scheduler_pi.cpp` — Updated in Step 3: implement all four dynamic CBS/EDF PI lambdas and add `(OwnedWaitQueue, OwnedWaitQueue)` instantiations.
- `kernel/tests/scheduler_test_access.hpp` — Updated in Steps 2–3: add read-only `DeadlineScheduler` and `DeadlineState` test inspection helpers.
- `kernel/tests/owned_wait_queue_test_access.hpp` — Updated in Step 3: expose full `InheritedProfile` and dynamic deadline state on `OwnedWaitQueue` for tests.
- `kernel/tests/deadline_sched_test.cpp` — Created in Step 2: `DeadlineSched.*` kernel test suite.
- `kernel/tests/deadline_pi_test.cpp` — Created in Step 3: `DeadlinePi.*` kernel test suite.
- `kernel/tests/deadline_balance_test.cpp` — Created in Step 4: `DeadlineBalance.*` SMP/NUMA kernel test suite.
- `kernel/tests/deadline_pi_stress_test.cpp` — Created in Step 4: `DeadlinePiStress.*` concurrent stress suite.
- `kernel/tests/BUILD.gn` — Updated in Steps 2–4: register `deadline_sched`, `deadline_pi`, `deadline_balance`, and `deadline_pi_stress`.
- `tools/ours/emu/lldb_ours.py` — Updated in Step 4: include `m_deadline` in `cpus` queued count and report `Deadline` parameters without false zero-weight alarms in `kthread`.

## Test plan

- **Host tests (`./ours test`)**:
  - `DeadlineProfileTest.*` PASS (`0` failures under plain and sanitizer host builds).
- **Kernel functional & PI tests (`./ours test DeadlineSched DeadlinePi WaitKey PiPropagate`)**:
  - `DeadlineSched.*`, `DeadlinePi.*`, `WaitKey.*`, `PiPropagate.*`, `RwLockPi.*`, `FairDebt.*` PASS in both `dbg` and `rel` QEMU boots.
- **SMP, NUMA & stress tests (`./ours test --profile numa4 DeadlineBalance DeadlinePiStress SchedDomains Balancer Steal`)**:
  - All cases PASS (`0` skipped on 4-node NUMA).
- **Debugger & instruction check**:
  - `./ours debug` `cpus` and `kthread` PASS on active `Deadline` threads.
  - `./ours perf step-count` on `Thread::Current::yield()` shows no regression relative to `1698` median instructions on `baseline/20260824`.
- **Full pre-merge gate**:
  - `./ours commit --base baseline/20260824 --full` PASS across all changed files, `clang-tidy`, tool tests, host tests, `dbg` + `rel` full `ktest all`, and LLDB debugger check.
