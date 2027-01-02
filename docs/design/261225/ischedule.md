# ischedule: stateful per-CPU discipline schedulers with outer locking and hierarchical domains

**Date**: 2026-12-25
**Status**: Superseded by `.agents/tasks/sched-discipline/DESIGN.md` (2027-01-02: `ISchedule` retired in favor of global stateless `ours::task::sched::Discipline` singletons operating on per-CPU `FairRunQueue` / `DeadlineRunQueue` data owned by `Scheduler`)

## Problem

Commit `6928ac36a` (`sched-tree`) replaced the static `Schedule` switch with `IScheduleOp` and `FairScheduler`, but stopped short of actual run-queue autonomy because `fair.hpp` and `fair.cpp` were left untouched:

1. `FairScheduler` still wraps a composite `RunQueue` (`queue<Discipline::Normal>()`) holding a backdoor `CpuSlot &` reference into `Scheduler`. `Fair` mutates root state out-of-band (`mark_preempt_pending()`, `nominate()`) and reads `current()` / `cpu()` around the interface.
2. Root `Scheduler` and `Scheduler::Balancer` still assume one homogeneous Fair-weighted queue: `Scheduler` sums `Weight` across all disciplines into `m_total_weight`, stores Fair's directed-yield nominee in `m_cpu.m_next_thread` ahead of higher-ranked disciplines (a priority-inversion hazard once `Deadline` exists), and hardcodes Fair's weighted-mean work stealing in `Scheduler::Balancer`.
3. `IScheduleOp` retains Normal-centric hooks from `Schedule`: `slice_left(Thread &)` cannot wake an idle CPU for a throttled `Deadline` replenishment, `evaluate_preempt` leaks `ustl::Option<Weight>`, and cross-discipline priority inheritance (`Normal` <-> `Deadline`) has no transition hooks.
4. `kernel/lib/sched_domain` mixes a flat two-bucket `[SameNode, OtherNode]` mask list (excluding the owner CPU) with 280 lines of work-stealing knobs (`Knob`) and `PullBudget` arithmetic, rather than providing a Linux-style hierarchical `SchedDomain` + `SchedGroup` topology.
5. `kernel/include/ours/task/idle_power_thread.hpp` remains an empty stub alongside `IdleThread` (`idle_thread.hpp`), which already owns both CPU idle halting and power-state transitions.

## Goals and non-goals

Goals:

- Replace `IScheduleOp` with `ISchedule` in `kernel/include/ours/task/schedule.hpp` (retiring `schedule_op.hpp`, `fair_scheduler.hpp`, `run_queue.hpp`, and `balancer.hpp`), aligned with Linux `struct sched_class` responsibilities while letting each per-CPU `ISchedule` instance own its own run queue directly.
- Keep 100% of spinlock acquisition/release (`m_rqlock`, two-lock cross-CPU moves) and IPI delivery (`reschedule_mask`) inside outer `Scheduler`; `ISchedule` implementations touch no locks and send no IPIs.
- Fold `Fair` (`fair.hpp` / `fair.cpp`) into `FairScheduler final : public ISchedule` without altering EEVDF virtual-time, lag, eligibility, or request math.
- Replace `slice_left` with a single `next_event(SchedTime now)` deadline query that unifies switch-in slice, kept-thread slice, and higher-ranked replenishment timers across busy and idle CPUs.
- Purge `Weight` from root `Scheduler` and `ISchedule`, adding `unpark_preempt`, `profile_changed`, and `switched_from` / `switched_to`, plus lifecycle hooks `on_thread_{init,unpark,migrated,dead}` and `on_cpu_{online,offline}`.
- Refactor `kernel/lib/sched_domain` into a pure hierarchical `SchedDomain` + shared circular `SchedGroup` ring topology (`DomainLevel::{Smt, Llc, Package, Numa}`, `DomainFlags`), moving `Knob`, `pull_amount`, and `PullBudget` to `ours::task` (`steal_policy.hpp`).
- Consolidate `IdleThread` / `ArchIdleThread` into `IdlePowerThread` / `ArchIdlePowerThread` (`idle_power_thread.hpp` / `idle_power_thread.cpp`).

Non-goals:

- Multi-level group or cgroup scheduling (`ISchedule` remains a fixed two-level tree: per-CPU `Scheduler` root -> per-`Discipline` `ISchedule` leaf scheduling `Thread`s).
- Implementing `DeadlineScheduler` itself in this task.
- Implementing x86 CPUID/ACPI SMT or cache topology parsing (`scheduler_domains.cpp` feeds `mm::CpuNodeMap` today while the `SchedDomain` builder accepts all four topology levels and tests them on the host).
- Changing EEVDF fairness, lag clamping, PI debt-aside, or slice math.

## Design

### 1. Requirements and callers

| Caller | Operation | What caller observes | Linux / Zircon counterpart |
|---|---|---|---|
| `Thread::spawn_etc` | `Scheduler::on_thread_init` | Affinity set, initial CPU chosen via `ISchedule::select_thread_cpu`, `ISchedule::on_thread_init` initializes discipline fields | Linux `sched_cgroup_fork` / `sched_class::task_fork` |
| `Thread::resume`, `WaitQueue::unpark*` | `Scheduler::unpark_thread` | `select_thread_cpu` picks target unlocked; under target `m_rqlock`, `enqueue_thread(WakeUp)`, `unpark_preempt`, `on_thread_unpark` (returning extra IPI mask); IPIs sent after unlock | Linux `try_to_wake_up`, `select_task_rq`, `wakeup_preempt`, `task_woken` |
| `Thread::Current::{park,preempt,reschedule,yield,yield_to}` | `Scheduler::reschedule_common` / `yield_to_thread` | Single charge via `update_runtime`, `pick_thread` by rank, `put_prev_thread` / `set_next_thread` when switching, `next_event` arms `TimerQueue` preemption deadline | Linux `__schedule`, `pick_task`, `put_prev_task`, `set_next_task`, `hrtick` |
| `TimerQueue::run_expired_timers` | `Scheduler::on_preemption_deadline` | Raises the CPU's `RescheduleRequest`; paid on interrupt exit, where `update_runtime` calls `update_thread` | Zircon `Scheduler::TimerTick`, Linux `task_tick` / `hrtick` |
| `OwnedWaitQueue` / `Thread::set_base_profile` | `Scheduler::Pi::common` | Under `pi_lock` -> `m_rqlock`: `dequeue_thread(Save)`, recompute `EffectiveProfile`, `enqueue_thread(Restore)`, then `profile_changed` (same discipline) or `switched_from` + `switched_to` (cross-discipline) | Linux `rt_mutex_setprio`, `check_class_changed` |
| `IdlePowerThread::loop`, `Scheduler::preempt` | `Scheduler::balance` | Unlocked entry (`BalanceMode::{Idle, Periodic}`); iterates `DISCIPLINES_BY_RANK` calling `ISchedule::balance(mode, puller)` | Linux `sched_balance_newidle`, `sched_class::balance` |
| `cpu_hotplug` | `Scheduler::{deactivate,reactivate}` | `on_cpu_offline()` / `on_cpu_online()` under `m_rqlock`; `deactivate()` drains movable waiting threads via `for_each_waiting` one at a time | Linux `sched_cpu_deactivate`, `rq_offline`, `rq_online` |
| `Thread` teardown | `Scheduler::on_thread_dead` | `ISchedule::on_thread_dead` releases any discipline-wide admission state once `!on_cpu()` and `OffQueue` | Linux `sched_class::task_dead` |
| `steal.policy` command & tests | `StealPolicy`, `Scheduler` balance stats, `SchedulerTestAccess` | Same boot options `kernel.sched.steal.*`, look/steal counters, and queue inspection | `ours` `StealPolicy` |

### 2. Objects and invariants

```text
Scheduler (per CPU: m_rqlock, clock, curr/prev/idle, m_num_runnable, sd / sd_llc, Puller)
|
+-- m_schedules[Discipline] -> ISchedule *
        +-- FairScheduler (Discipline::Normal)
                +-- FairRunQueue m_queue
                +-- Thread *m_nominated
                +-- atomic<Weight> m_load, atomic<usize> m_num_runnable
                +-- TimePoint<> m_next_balance
```

| Object | Owns | Keeps (invariants) | Never does |
|---|---|---|---|
| `Scheduler` | `m_rqlock`, `m_which_cpu`, `m_clock`, `m_curr_started_time`, `m_curr_thread`, `m_prev_thread`, `m_idle_thread`, `m_num_runnable`, `m_sched_domain` (`rq->sd`), `m_llc_domain` (`sd_llc`), `m_migrating_threads`, `ISchedule` children, balance stats | At most one CPU uses a thread's stack (`on_cpu`); `m_clock` monotonic and charged once per lock hold that changes the queue (`update_runtime`); never holds two `m_rqlock`s at once; disciplines asked in `DISCIPLINES_BY_RANK` order | Know `Weight`, hold a cross-discipline nomination slot, or inspect `FairRunQueue` |
| `Scheduler::Puller` | `CpuNum m_thief`, `CpuMask m_allowed_victims` | Acquires `victim.m_rqlock`, validates `Active`, `is_state_ready()`, `!on_cpu()`, and hard/soft affinity to `m_thief`, detaches batch, unlocks `victim`, locks `m_thief`, attaches (or `finish_migration` if `m_thief` deactivated), sends IPIs | Hold `victim` and `thief` locks together; expose `SpinLock` to `ISchedule` |
| `ISchedule` | Per-CPU discipline contract (`schedule.hpp`) | Every queue mutation runs under outer `Scheduler`'s `m_rqlock`; unlocked methods read only atomics and immutable topology | Acquire/release locks, send IPIs, mutate `Scheduler` fields out-of-band, mention `Weight` |
| `FairScheduler` | `CpuNum m_cpu`, `FairRunQueue m_queue`, `Thread *m_nominated`, `bool m_kept_current`, `atomic<Weight> m_load`, `atomic<usize> m_num_runnable`, `TimePoint<> m_next_balance` | `m_nominated` is either null or an active `Normal` thread queued on `m_cpu` (cleared on non-`Save` dequeue); `m_load` and `m_num_runnable` match `m_queue` + active `current_` under `m_rqlock` | Take a lock, invert priority above `Deadline`, or touch `TimerQueue` |
| `IdlePowerThread` | Per-CPU idle `Thread`, `ArchIdlePowerThread`, power transition `StateMachine` (`Booting`, `Running`, `Leaving`, `Offline`, `Suspend`) | Calls `scheduler.balance(BalanceMode::Idle)` when `!scheduler.num_runnable()` before halting with interrupts re-enabled atomically | Call `FairScheduler` directly |
| `SchedDomain` / `SchedGroup` | `DomainLevel`, `DomainFlags`, `CpuMask span` (includes owner), `parent`/`child` links, circular `SchedGroup` ring starting at `local_group` | `groups()` partitions `span` into non-empty disjoint masks; `local_group().span.test(owner)` is true; degenerate levels (`span.count() <= 1` or equal to child `span`) are collapsed with merged flags | Contain steal-policy knobs or `PullBudget` |
| `StealPolicy` / `PullBudget` | `Knob` metadata & atomic values (`kernel.sched.steal.*`), `pull_amount`, `PullBudget<Load>` (`steal_policy.hpp`) | Each knob is an independent relaxed atomic within validated bounds | Live inside `kernel/lib/sched_domain` |

### 3. `ISchedule` interface

```cpp
enum class BalanceMode : u8 {
    Idle,
    Periodic,
};

class ISchedule {
  public:
    /// Callback interface through which an unlocked `balance()` asks outer `Scheduler`
    /// to lock `victim`, select movable waiting threads of this discipline, and migrate them.
    class Puller {
      public:
        using SelectFn = ustl::function::Function<usize(
            ISchedule &victim_schedule,
            ustl::function::Function<bool(Thread const &)> const &is_movable,
            std::span<Thread *> out_batch)>;

        [[nodiscard]] auto thief_cpu() const -> CpuNum;
        [[nodiscard]] auto allowed_victims() const -> CpuMask const &;
        auto note_look() -> void;
        [[nodiscard]] auto pull_from(CpuNum victim, SelectFn const &select) -> ustl::Option<usize>;
    };

    virtual auto enqueue_thread(Thread &thread, EnqueueOptions options) -> void = 0;
    virtual auto dequeue_thread(Thread &thread, DequeueOptions options) -> bool = 0;

    virtual auto yield_thread([[maybe_unused]] Thread &curr) -> void {}
    [[nodiscard]]
    virtual auto yield_to_thread([[maybe_unused]] Thread &curr, [[maybe_unused]] Thread &next)
        -> bool {
        return false;
    }

    [[nodiscard]]
    virtual auto pick_thread(Thread &curr) -> Thread * = 0;
    virtual auto put_prev_thread(Thread &prev) -> void = 0;
    virtual auto set_next_thread(Thread &next) -> void = 0;

    [[nodiscard]]
    virtual auto update_thread(Thread &curr, SchedDuration elapsed) -> bool = 0;
    [[nodiscard]]
    virtual auto next_event([[maybe_unused]] SchedTime now) -> ustl::Option<SchedTime> {
        return ustl::none();
    }
    [[nodiscard]]
    virtual auto unpark_preempt(Thread &curr, Thread &thread) -> bool = 0;

    [[nodiscard]]
    virtual auto profile_changed(Thread &curr, Thread &target, EffectiveProfile const &old_ep)
        -> bool = 0;
    virtual auto switched_from([[maybe_unused]] Thread &target) -> void {}
    [[nodiscard]]
    virtual auto switched_to([[maybe_unused]] Thread &curr, [[maybe_unused]] Thread &target)
        -> bool {
        return false;
    }

    virtual auto on_thread_init([[maybe_unused]] Thread &thread) -> void {}
    [[nodiscard]]
    virtual auto on_thread_unpark([[maybe_unused]] Thread &curr, [[maybe_unused]] Thread &thread,
                                  [[maybe_unused]] bool preempted,
                                  [[maybe_unused]] CpuMask const &pending) -> CpuMask {
        return {};
    }
    virtual auto on_thread_migrated([[maybe_unused]] Thread &thread,
                                    [[maybe_unused]] CpuNum dest_cpu) -> void {}
    [[nodiscard]]
    virtual auto on_thread_affinity_changed([[maybe_unused]] Thread &thread) -> CpuMask {
        return {};
    }
    virtual auto on_thread_dead([[maybe_unused]] Thread &thread) -> void {}

    [[nodiscard]]
    virtual auto select_thread_cpu(Thread &thread, CpuNum prev_cpu, UnparkOptions options)
        -> CpuNum = 0;
    [[nodiscard]]
    virtual auto balance([[maybe_unused]] BalanceMode mode, [[maybe_unused]] Puller &puller)
        -> usize {
        return 0;
    }
    virtual auto on_cpu_online() -> void {}
    virtual auto on_cpu_offline() -> void {}
    virtual auto for_each_waiting(ustl::function::Function<bool(Thread &)> const &visit)
        -> void = 0;

  protected:
    ~ISchedule() = default;
};
```

Key protocol details:

- **`next_event(SchedTime now)`**: After `prepare_next_thread` commits `next`, `Scheduler::arm_preemption_deadline(next)` queries `next_event(m_clock)` on every implemented discipline down to `next->discipline()` (or across all implemented disciplines when `next == m_idle_thread`), taking the earliest `SchedTime` and calling `clear_preemption_deadline()` if all answer `none`. Inside `FairScheduler`, `m_had_cpu` is set to `false` when `set_next_thread(next)` installs a thread different from the outgoing `prev` (and `true` once `next_event` runs or when `curr` is kept/re-picked after `Yield`), reproducing `Fair`'s exact slice horizon without `runtime.current()`.
- **`m_nominated` inside `FairScheduler`**: `yield_to_thread(curr, next)` sets `m_nominated = &next`; `pick_thread(curr)` consumes `std::exchange(m_nominated, nullptr)` first; `dequeue_thread(thread, options)` clears `m_nominated` when `&thread == m_nominated && !(options & DequeueOptions::Save)`; `FairScheduler`'s `Puller` selection callback skips `m_nominated` so another CPU does not steal a thread about to be switched into.

### 4. States x operations

Rows combine `Placement::State` (`OffQueue`, `Queued`, `Running`, `Migrating`) with thread/queue sub-states that change behavior.

| State \ Operation | `on_thread_init` | `unpark_thread` | `pick_thread` + switch | `park_thread` (block) | `yield` / `yield_to(target)` | `balance` (`Puller`) | `Pi::common` (profile change) | `set_cpu_affinity` | `deactivate` (CPU offline) | `on_thread_dead` |
|---|---|---|---|---|---|---|---|---|---|---|
| `OffQueue` (`Initial`) | Sets affinity, `select_thread_cpu`, `ISchedule::on_thread_init`; stays `OffQueue` | `select_thread_cpu` -> `Queued` on target, `enqueue(WakeUp)`, `unpark_preempt`, `on_thread_unpark` | Cannot happen: not in any queue | Cannot happen: not running | As `yield_to` target: `BadState` (`!Queued`) | Cannot happen: not in any queue | Recomputes `EffectiveProfile` in place | Stores mask; placed on wake | Unaffected | Transitions to `Dead` if killed before start |
| `OffQueue` (`Parked` / `Suspended`) | Cannot happen: `init` runs once at spawn | Same as `Initial` -> `Queued`, `Ready` | Cannot happen: not in any queue | Cannot happen: not running | As `yield_to` target: `BadState` | Cannot happen: not in any queue | Recomputes profile; re-keys `WaitQueue` if parked | Stores mask; next wake obeys it | Unaffected | Cannot happen: must wake/exit before reap |
| `Queued` (`Ready`, plain) | Cannot happen: already spawned | Cannot happen: waker holds `pi_lock` and checks non-runnable state | Picked -> `set_next_thread`, `Placement::Running`, `on_cpu = true`, `next_event` armed | Cannot happen: only running `curr` calls `park_thread` | As `yield_to` target (same CPU & discipline, `!on_cpu` safe): `m_nominated = &target`, reschedules | If `!on_cpu` and affinity allows thief and budget accepts: `detach` -> `Migrating` -> `attach` on thief (`Queued`, `on_thread_migrated`) | `dequeue(Save)` -> recompute -> `enqueue(Restore)` -> `profile_changed` or `switched_from`/`to` | If misplaced: `wait_until_off_cpu`, `detach` -> `Migrating` -> `finish_migration` (`Queued`) | If affinity intersects active mask: `detach` -> `finish_migration`; else stays `Queued` pinned | Cannot happen: `Dead` threads are never `Ready` |
| `Queued` (`Ready`, `m_nominated` in `Fair`) | Cannot happen | Cannot happen | `FairScheduler::pick_thread` consumes `m_nominated` and returns it (after higher disciplines answer null) | Cannot happen | Overwritten if a newer `yield_to` runs | Skipped by `FairScheduler` steal selector (`!= m_nominated`) | `Save`/`Restore` preserves `m_nominated`; cross-discipline switch clears `m_nominated` | If misplaced: `detach` (`dequeue(None)`) clears `m_nominated` and migrates | `detach` (`dequeue(None)`) clears `m_nominated` and migrates | Cannot happen |
| `Queued` (delayed-dequeue sleeper, `is_active()`) | Cannot happen | Waits `off_cpu`; delayed node finalized before re-enqueue | Skipped (not eligible / finalized) | Cannot happen | As `yield_to` target: refused (`!is_state_ready()`) | Skipped by `Puller::is_movable` (`!is_state_ready()`) | `Save`/`Restore` updates active membership weight; no preempt (`!is_state_runnable()`) | Ignored by `enforce_affinity` (`!is_state_runnable()`) | Skipped (`!is_state_ready()`) | Cannot happen |
| `Running` (`curr` on CPU) | Cannot happen | Cannot happen: `is_state_running()` | Kept (`next == curr`): no `put_prev`/`set_next`, `next_event` refreshes timer; Switched out: `put_prev_thread` -> `Queued` (or `OffQueue` if blocked), `next` becomes `Running` | `dequeue_thread(Sleep)` -> `put_prev_thread` -> `OffQueue` (or `Queued` if delayed), switches out | `yield_thread`: advances request, `put_prev`+`set_next`; as `yield_to` target (`next == curr`): `BadState` | Never visited (`for_each_waiting` excludes running thread) | `dequeue(Save)` -> recompute -> `enqueue(Restore)` -> preempt check (`curr` may yield CPU if demoted) | Marks CPU pending resched; `reschedule_common` detaches to `m_migrating_threads` -> `drain_migrations` after `on_cpu = false` | Cannot happen: `deactivate()` runs on `IdlePowerThread` (`curr == m_idle_thread`) | `park_thread` with `Dead` -> `OffQueue`, `on_cpu = false`, then reaper calls `on_thread_dead` |
| `Migrating` (in flight between two locks) | Cannot happen | Cannot happen: runnable | Cannot happen: in neither CPU's queue | Cannot happen: off stack or draining | As `yield_to` target: `BadState` (`Placement != Queued`) | Cannot happen: in neither CPU's queue | `with_thread_rq` spins with lock dropped until `Placement != Migrating` | `with_thread_rq` spins until landed, then re-evaluates | Already off source queue; `with_target_rq` sees `Active == false` and routes elsewhere | Cannot happen |
| `OffQueue` (`Dead`) | Cannot happen | Cannot happen | Cannot happen | Already parked dead | `BadState` | Cannot happen | Recomputes harmlessly off queue | No-op (`!is_state_runnable()`) | Cannot happen | `ISchedule::on_thread_dead` runs once under `resource_lock` before `~Thread()` |

### 5. Concurrency and lock ordering

Lock order (strictly nested, never inverted):

```text
SPAWNED_THREADS_LOCK / resource_lock
  Thread::m_pi_lock (ChainLock, IrqSave)
    WaitQueue::m_lock (ChainLock)
      Scheduler::m_rqlock (SpinLock, IrqSave; at most ONE CPU's m_rqlock held at a time!)
        Scheduler::m_migrating_threads_lock (SpinLock, NoIrqSave)
```

Concurrency rules:

- **Single `m_rqlock` invariant**: No path ever holds two CPUs' `m_rqlock`s simultaneously. `Scheduler::Puller::pull_from`, `Scheduler::deactivate`, and `Scheduler::enforce_affinity` all detach under the source `m_rqlock` (marking `Placement::Migrating`), release the source `m_rqlock`, and acquire the destination `m_rqlock` via `with_target_rq`.
- **Two-phase stack safety (`on_cpu`)**: A running thread detached on affinity exclusion enters `m_migrating_threads` and is re-attached only in `complete_context_switch()` *after* `m_on_cpu.store(false, release)`. In `Puller`, `is_movable` rejects any `Queued` thread whose `on_cpu()` is still `true` (preempted thread mid-switch).
- **Bounded IRQ-off sections**: Under `victim.m_rqlock` (`IrqSave`), `FairScheduler`'s `Puller` callback scans at most `MAX_SCAN` (`32`) waiting entries and takes at most `MAX_BATCH` (`8`).
- **Lock-free hints**: `Scheduler::m_num_runnable`, `FairScheduler::m_load`, `FairScheduler::m_num_runnable`, `STATES[Active]`, and `STATES[Idling]` are `memory_order_relaxed` atomics. Every decision derived from them (`select_thread_cpu`, `balance` victim choice, `IdlePowerThread` halt gate) is either re-checked under `m_rqlock` (`with_target_rq` re-checks `is_state_active()`, `Puller` re-reads victim `m_load` / `m_num_runnable` under `victim.m_rqlock`) or ordered by `AutoInterruptDisabler` before `sti; hlt` / `mwait`.
- **Immutable topology**: `TopologyStorage` (`SchedDomain` and circular `SchedGroup` rings) is populated once at `gktl::InitLevel::Threading` before secondary CPUs start (`x86_bring_aps()`), and read-only thereafter.

### 6. Failure and undo

- **Target CPU goes offline during placement (`with_target_rq`)**: `select_thread_cpu` runs unlocked and may return a CPU that clears `State::Active` before `m_rqlock` is taken. `with_target_rq` checks `is_state_active()` under `m_rqlock`; if false and `hard_intersects(peek_active_mask())` is true, it drops the lock and re-runs `select_thread_cpu`, terminating because active CPUs are bounded. If no active CPU can run a hard-pinned thread, it queues on the pinned CPU (`Queued`), matching the `States x operations` table.
- **Thief CPU goes offline mid-`Puller::pull_from`**: Between releasing `victim.m_rqlock` (threads in `Placement::Migrating`) and acquiring `thief.m_rqlock`, `thief` could clear `State::Active`. Under `thief.m_rqlock`, `Puller` checks `thief.is_state_active()`; if false, it drops `thief.m_rqlock` and routes every detached thread through `finish_migration`, leaving all of them `Queued` on active CPUs and returning `Some(0)`.
- **`yield_to_thread` target invalid**: Checked under `self.m_rqlock`; if `next` is not `Queued` on `self`, not `Ready`, or of a different discipline (or `ISchedule::yield_to_thread` returns `false`), nothing is mutated and `Status::BadState` / `Status::NotSupported` is returned.

### 7. `SchedDomain` and `SchedGroup` structure (`kernel/lib/sched_domain`)

```text
Level 0 (Llc / intra-node, flags = ShareLlc | SharePkgResources):
  CPU 0 sd -> span {0,1}, groups ring: [ {0} ] -> [ {1} ] --+
  CPU 1 sd -> span {0,1}, groups ring:   ^------------------+ (points at [ {1} ] first)
       |
       v parent()
Level 1 (Numa, flags = Numa):
  CPU 0,1 sd -> span {0,1,2,3}, groups ring: [ {0,1} ] -> [ {2,3} ] --+
  CPU 2,3 sd -> span {0,1,2,3}, groups ring:   ^----------------------+
```

- `DomainLevel`: `Smt`, `Llc`, `Package`, `Numa`.
- `DomainFlags`: `None`, `ShareCpuCapacity`, `ShareLlc`, `SharePkgResources`, `Numa`.
- `SchedGroup`: `CpuMask span`, `SchedGroup const *next`. Iterating `SchedDomain::groups()` stops once `curr == start` after the first step, yielding `local_group()` first and `peer_groups()` after.
- `TopologyRelations`: four equivalence predicates (`same_smt`, `same_llc`, `same_package`, `same_node`), defaulting finer levels to `cpu_a == cpu_b` when hardware data only supplies `same_node` (`mm::CpuNodeMap`). Degenerate levels (`span.count() <= 1` or `span == child.span`) are folded automatically, merging child capability flags into the surviving level.

## Alternatives considered

- **Keep composite `RunQueue` (`queue<Discipline>()`) and stateless `Fair(RunQueue &)`**: Rejected. Every new discipline would enlarge a shared `RunQueue` type and inherit `CpuSlot` side-channel setters, defeating per-discipline queue encapsulation.
- **Pass lock state (`rq_flags`) into `ISchedule::balance` as Linux `sched_class::balance(rq, prev, rf)` does**: Rejected by user constraint ("锁这一块让外围Scheduler来处理"). Letting disciplines drop and retake `m_rqlock` spreads `on_cpu`, `Placement::Migrating`, and deadlock-avoidance invariants into every policy module; `Scheduler::Puller` keeps 100% of locking in `Scheduler`.
- **Keep `slice_left(Thread &)` alongside `next_event()`**: Rejected. `slice_left` is Normal-centric terminology, fails to arm a replenishment timer when a throttled `Deadline` queue leaves the CPU running `IdlePowerThread`, and required `Fair` to inspect `Scheduler::m_curr_thread` (`runtime.current()`) to tell a switch-in from a kept thread.
- **Expose `steal_work` and `idle_cpu_for` on `ISchedule`**: Rejected. Those are Fair's pull-stealing mechanics, not discipline-independent scheduling concepts; Linux-style `select_thread_cpu`, `on_thread_unpark`, and `balance` allow `Fair` to pull by weight mean and `Deadline` to push/pull by earliest deadline behind one interface.
- **Store a flat `std::array<SchedGroup, MAX_CPU>` inside every CPU's `SchedDomain`**: Rejected. `64 CPUs * 4 levels * 64 groups` wastes `O(N^2)` static memory; sharing a circular `SchedGroup` ring per level with per-CPU entry pointers uses `O(N)` (`<= MAX_LEVELS * MAX_CPU` group nodes machine-wide).

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Tree depth | Fixed two-level (`Scheduler` -> per-discipline child); recursive multi-level group tree | Fixed two-level | | Fixed two-level (2026-12-25) |
| Interface name and dispatch | `IScheduleOp` vs `ISchedule`; virtual base class | `ISchedule` virtual base class in `schedule.hpp` | | `ISchedule`, virtual (2026-12-25) |
| RunQueue & `fair.*` scope | Keep `RunQueue` shim around untouched `fair.*`; retire `RunQueue` and fold outer `Fair` shell into `FairScheduler` keeping EEVDF math | Retire `RunQueue`, fold into `FairScheduler` | | Retire composite `RunQueue`; each `ISchedule` manages its own queue (2026-12-25) |
| SMP boundary & locking | Root `Scheduler::Balancer` owns weight stealing; `ISchedule` owns `select_thread_cpu` / `balance` / `on_thread_unpark` while outer `Scheduler` owns all locks (`Puller`) | Linux `sched_class` boundary + outer `Scheduler` locking | | `ISchedule` follows Linux boundary; outer `Scheduler` handles all locks (2026-12-25) |
| Timer horizon & method naming | `pick_next_thread` + `slice_left` + `prio_changed`; `pick_thread` + unified `next_event` + `unpark_preempt` + `profile_changed` + `on_thread_{init,unpark,dead}` | `pick_thread`, `next_event`, `unpark_preempt`, `profile_changed`, `on_thread_*` | | Decided by user (2026-12-25) |
| Idle thread naming | `IdleThread`; `IdlePowerThread` | Consolidate into `IdlePowerThread` (`idle_power_thread.hpp`) | | `IdlePowerThread` (2026-12-25) |
| `SchedDomain` refactor depth | Flat tiers minus policy; Linux-style hierarchical `SchedDomain` + circular `SchedGroup` ring (fed by `CpuNodeMap` now) | Hierarchical `SchedDomain` + `SchedGroup`, strip steal policy to `ours::task` | | Depth 2 hierarchical `SchedDomain` + `SchedGroup` (2026-12-25) |

## Testing and verification

- **Host unit tests**:
  - `//kernel/lib/sched_domain:tests`: 1-CPU, single-node, symmetric/asymmetric multi-node, and full 4-level (`Smt -> Llc -> Package -> Numa`) topology builds; degenerate level collapsing; `span` inclusion of owner; circular `SchedGroup` ring starting at `local_group()` and partitioning `span`; `llc_domain` selection.
  - `StealPolicy` / `PullBudget` host unit tests: migrated intact so all 240+ host tests continue to run on every build.
- **Kernel tests (`dbg` + `rel` dual-image QEMU boots, including NUMA profile)**:
  - New `ISchedule` contract tests: `FairScheduler`-scoped `yield_to` nomination isolation (cleared on detach/block, preserved across `Save`/`Restore` reweight), `next_event(now)` horizon for switch-in vs kept vs idle states, and `profile_changed` / cross-discipline hook dispatch.
  - Existing suites: `SchedDomains`, `Balancer`, `Steal`, `StealPolicy`, `Charge`, `Fair`, `Pi`, `Placement`, `Hotplug`, `Idle`, `SchedStress`, and LLDB `debugger` (`cpus`, `kthread`) check.
- **Performance check**: `./ours perf step-count` (`yield()` guest instructions) and `switch.bench` / `preemptdeadline.bench` A/B check against `20ee9ac2a`.
- **Cannot be verified yet**: Multi-level hardware CPUID SMT/LLC populated from real firmware (tested via synthetic 4-level topologies on host until `phys/topology.cpp` is implemented), and live `DeadlineScheduler` preemption (exercised once `DeadlineScheduler` is built).

## Open questions

None
