# deadline-pi: dynamic priority-inheritance propagation and CBS/EDF deadline scheduling

**Date**: 2026-12-25
**Status**: Implemented (PI placement and unowned-queue lag reservoir superseded by `.agents/tasks/sched-discipline/DESIGN.md`, 2027-01-02: CBS PI rules moved into `ours::task::sched::DeadlineDiscipline` + host-tested `sched/deadline_cbs.hpp`, `OwnedWaitQueue::m_dynamic_deadline` and `scheduler_pi.cpp` removed)

## Problem

The four dynamic priority-inheritance (PI) entry points in
`kernel/kernel/task/scheduler_pi.cpp` (`Scheduler::thread_base_profile_changed`,
`Scheduler::upstream_thread_base_profile_changed`,
`Scheduler::join_node_to_pi_graph`, and `Scheduler::split_node_from_pi_graph`)
passed empty placeholder lambdas into `Scheduler::Pi::common`. As a consequence:

1. `Discipline::Deadline` was declared in `scheduler_profiles.hpp` and ranked
   above `Discipline::Normal` in `DISCIPLINES_BY_RANK`, yet `Scheduler` had no
   `ISchedule` implementation at `m_schedules[Discipline::Deadline]`, and
   `BaseProfile`, `InheritedProfile`, and `EffectiveProfile` carried only
   `Weight`.
2. `OwnedWaitQueue::complete_propagate` propagated only scalar `Weight`, skipped
   calling `Scheduler` PI hooks on `OwnedWaitQueue` hops despite explicit
   template instantiations for `Target = OwnedWaitQueue` in `scheduler_pi.cpp`,
   and aborted early when `delta_weight == 0`.
3. `WaitQueueBase` computed waiter keys via `arrived + scheduling_period() /
   weight`, which saturates to `SchedTime::max()` when a pure `Deadline` thread
   has `weight == 0`, placing real-time waiters behind `LOWEST_PRIORITY`
   threads.
4. Without dynamic CBS/EDF parameter propagation across those four lambdas,
   deadline-driven threads could not lend their absolute deadlines to lock owners
   on `join` (suffering unbounded priority inversion) and could not deduct CPU
   budget consumed by an owner on `split` (allowing trivial bandwidth
   amplification across lock handoffs).

## Goals and non-goals

### Goals

- Extend `ours::task` profiles with fixed-point `Utilization` and
  `DeadlineParams` (`capacity`, `deadline`, `utilization`) and recompute
  effective profiles across pure `Normal`, pure `Deadline`, and mixed
  `Normal + Deadline` inheritance.
- Implement per-CPU `DeadlineScheduler final : public ISchedule` using
  Zircon-style non-throttling Constant Bandwidth Server / Earliest Deadline
  First (CBS/EDF) scheduling under outer `Scheduler::m_rqlock`, including SMP
  utilization-aware CPU selection and outer-locked `ISchedule::Puller`
  balancing across `SchedDomain` tiers.
- Generalize `WaitQueueBase` waiter ordering and `OwnedWaitQueue` propagation to
  handle `Discipline::Deadline` alongside `Discipline::Normal` across arbitrary
  multi-hop `Thread <-> OwnedWaitQueue` chains (including unowned queues, owner
  handoff, mid-chain timeouts, and cyclic test graphs).
- Implement the four dynamic PI update operations in `scheduler_pi.cpp` so
  CBS service lag and urgent EDF deadlines are conserved across base-profile
  overrides, PI edge joins, and PI edge splits on both `Thread` and
  `OwnedWaitQueue` nodes.
- Leave `FairScheduler` (`kernel/include/ours/task/fair.hpp` and
  `kernel/kernel/task/fair.cpp`) completely untouched; pure `Normal <-> Normal`
  PI and `Normal -> Deadline -> Normal` save/restore transitions compose
  directly with `FairScheduler`'s existing `DequeueOptions::Save` /
  `EnqueueOptions::Restore` and `debt_aside` mechanics.

### Non-goals

- Userspace `ProfileDispatcher` syscalls or handle management (kernel APIs
  `Thread::spawn` and `Thread::override_base_profile` are the boundary).
- Throttled-freeze deadline states, asynchronous replenishment timer trees, or
  global hard admission rejection (Zircon-style non-throttling period rollover
  and utilization-guided placement are used instead).
- Multi-level group or hierarchical cgroup deadline scheduling.
- Any modification to `FairScheduler`'s EEVDF virtual-time or lag equations.

## Design

### 1. Requirements and callers

| Caller / observer | Operations invoked | Observed contract |
|---|---|---|
| Kernel subsystems & tests (`Thread::spawn`, `Thread::override_base_profile`) | Construct `BaseProfile(i32 priority)` or `BaseProfile(DeadlineParams)`, spawn or override threads | `Deadline` threads outrank all `Normal` threads, schedule by earliest absolute `finish_time`, and receive `capacity` per `deadline` period. |
| Synchronization primitives (`Mutex`, `RwLock`, `OwnedWaitQueue`, `WaitQueue`) | `park_and_assign_owner`, `wake_threads_locked`, `assign_owner`, `try_unpark_thread`, `override_thread_base_profile` | Waiters wake in `(Discipline, finish, seq)` order; owners inherit combined `Weight`, summed `uncapped_utilization` (capped at `1.0` in `EffectiveProfile`), earliest `min_deadline`, and conserved dynamic CBS deadline/slice. |
| Per-CPU root `Scheduler` (`scheduler.cpp`) | Dispatches `ISchedule` virtual hooks in `DISCIPLINES_BY_RANK` order (`Deadline`, then `Normal`) | `DeadlineScheduler` never takes spinlocks or sends IPIs; `arm_preemption_deadline` arms the CPU one-shot timer to `DeadlineScheduler::next_event(m_clock)`. |
| Debugger scripts (`tools/ours/emu/lldb_ours.py`) | `cpus`, `kthread` | Reports combined queued depth across `m_fair` and `m_deadline`, formats `Deadline` parameters on `Deadline` threads, and suppresses the zero-weight alarm when `effective.discipline == Discipline::Deadline`. |

### 2. Objects and invariants

#### Fixed-point `Utilization` and `DeadlineParams` (`scheduler_types.hpp`, `scheduler_profiles.hpp`)

- `using Utilization = ffl::Fixed<i64, 30>;`
  - 30 fractional bits provide `~0.93e-9` resolution (`< 1 ns` error on a 1 s
    period) and a signed 33-bit integer range (`> 8.5e9`), so summing
    `uncapped_utilization` across arbitrary chains cannot overflow and
    `SchedDuration * Utilization` / `SchedDuration / Utilization` widen to
    128-bit `ffl::Wider<i64>` without saturation up to centuries.
  - `inline constexpr Utilization MAX_DEADLINE_UTILIZATION{1};` caps a single
    thread's effective single-CPU bandwidth to `100%`.
- `DeadlineParams`:
  - Fields: `SchedDuration capacity`, `SchedDuration deadline`,
    `Utilization utilization`.
  - Invariant: either empty (`utilization == Utilization{0}`, representing no
    deadline contribution) or active (`0 < capacity <= deadline` and
    `Utilization::epsilon() <= utilization <= MAX_DEADLINE_UTILIZATION`). Thus
    `utilization > Utilization{0}` is the single exact predicate for deadline
    presence.

#### Static and dynamic profile types (`scheduler_profiles.hpp`, `scheduler_state.hpp`, `owned_wait_queue.hpp`)

- `BaseProfile`:
  - `BaseProfile(i32 priority, bool is_inheritable = true)`:
    `discipline = Discipline::Normal`, `weight = priority_to_weight(priority)`,
    `deadline = {}`, `inheritable = is_inheritable`.
  - `explicit BaseProfile(DeadlineParams const &params, bool is_inheritable = true)`:
    `discipline = Discipline::Deadline`, `weight = Weight{0}`,
    `deadline = params`, `inheritable = is_inheritable`.
- `InheritedProfile`:
  - `Weight inherited_weight{}` — linear sum of upstream `Normal` weights.
  - `Utilization uncapped_utilization{}` — linear sum of upstream uncapped
    deadline utilizations.
  - `SchedDuration min_deadline{SchedDuration::max()}` — minimum relative
    deadline across active upstream deadline contributors (`SchedDuration::max()`
    whenever `uncapped_utilization == Utilization{0}`).
- `EffectiveProfile`:
  - Fields: `Discipline discipline`, `Weight weight`, `DeadlineParams deadline`,
    `Utilization uncapped_utilization`.
  - `Profile::recompute_effective_profile()` maintains `effective.weight`
    unconditionally so an intermediate `Normal` thread promoted to `Deadline`
    still forwards its own and its `Normal` waiters' weights downstream, caps
    `effective.deadline.utilization` at `MAX_DEADLINE_UTILIZATION` while storing
    `effective.uncapped_utilization`, and selects the tightest relative deadline.
- `DeadlineDynamicState` (`m_deadline` on `SchedulerState`, and
  `m_dynamic_deadline` on `OwnedWaitQueue`):
  - `SchedTime start_time{}`, `SchedTime finish_time{}`,
    `SchedDuration time_slice_ns{}`.
  - Sink invariant: only **PI graph sinks** (a `Thread` without an active
    outgoing PI edge, or an `OwnedWaitQueue` with `m_owner == nullptr`) hold
    live time-evolving CBS lag. Intermediate parked threads update
    `m_deadline.finish_time` solely to key their position in their blocking
    queue's `m_waiters` tree.

#### `DeadlineScheduler` (`deadline.hpp`, `deadline.cpp`)

- `DeadlineScheduler final : public ISchedule` directly owns its intrusive
  red-black `MultiSet` `m_queue` over `SchedulerState::m_runqueue_hook` ordered
  by `(finish_time, start_time)` ascending, active running pointer `m_current`
  kept off the tree, exact tree depth `m_num_queued`, relaxed atomic
  `m_utilization` and `m_num_runnable` hints, and `m_next_balance`, registered
  in `Scheduler::m_schedules[Discipline::Deadline]`.
- `DeadlineDynamicState` stays a pure three-field value struct; CBS period
  wakeup, exhaustion rollover, and slice forfeiture live as local lambdas in
  `deadline.cpp`, while lag conservation and reconstruction live as local
  lambdas in `scheduler_pi.cpp` (leaving `Scheduler::Pi` with only its two
  `common` templates).

### 3. Dynamic CBS/EDF PI conservation equations

For any active CBS sink node $X$ with utilization $U > 0$, relative deadline
$D > 0$, capacity $C = \max(D \cdot U, 1\text{ ns})$, absolute deadline $f$,
and remaining slice $s$, its **CBS service lag** at monotonic instant $t$ is:

$$L(X, t) = s - (f - t) \cdot U$$

- Period rollover $(f, s) \mapsto (f + k D, s + k C)$ leaves $L(X, t)$
  algebraically invariant.
- `reconstruct_cbs` in `scheduler_pi.cpp` clamps lag to `[-2 * C', C']`, rolls
  forward in $O(1)$ whole periods when `s <= 0`, and pulls `f` earlier when
  `s > C'` so `0 < time_slice_ns <= C'` and `finish_time - start_time == D'`
  always hold.
- The four `Scheduler` PI operations (`thread_base_profile_changed`,
  `upstream_thread_base_profile_changed`, `join_node_to_pi_graph`,
  `split_node_from_pi_graph`) merge and split conserved CBS lag at PI graph
  sinks under the run queue lock:
  - `join_node_to_pi_graph` charges a local running `Deadline` contender on its
    own CPU before lending its remaining slice to a remote CPU or unowned wait
    queue, then merges `(L_up, f_up)` into the final sink.
  - `split_node_from_pi_graph` charges the final sink under its run queue lock and
    returns $\Delta L = \lfloor L_{\text{total}} \cdot U_{\text{lost}} / U_{\text{old}} \rfloor$
    in 128-bit arithmetic to `upstream`, leaving $L_{\text{total}} - \Delta L$
    on `target`.

### 4. States × operations

| State | `enqueue(WakeUp / Initial)` | `enqueue(Migrated)` | `enqueue(Restore)` | `dequeue(Sleep / None / Save)` | `update_thread(elapsed)` | `yield_thread()` | `thread_base_profile_changed` | `join_node_to_pi_graph` (as `target`) | `split_node_from_pi_graph` (as `target`) | `on_thread_dead` / `disown_all_queues` |
|---|---|---|---|---|---|---|---|---|---|---|
| **T1: Thread (`Normal`, OffQueue)** | Dispatched to `FairScheduler` | Cannot happen (`OffQueue`) | Cannot happen (`!is_active()`) | Cannot happen (`!is_active()`) | Cannot happen | Cannot happen | Updates `base`; if `new == Deadline`, inits fresh `[at, at + D]` (`T4`) | If `upstream` has `Deadline`, promotes to `T4` with conserved lag & `min` deadline; else stays `T1` | Stays `T1` | `disown_all_queues`; `FairScheduler::on_thread_dead` |
| **T2: Thread (`Normal`, Parked in wait queue)** | Dequeued from wait queue first (`T1`) | Cannot happen (`OffQueue`) | Cannot happen (`!is_active()`) | Cannot happen (`!is_active()`) | Cannot happen | Cannot happen | Updates `base`, re-keys `QueueKey`, propagates delta if linked; promotes to `T5` if `new == Deadline` | Promotes to `T5` if `upstream` has `Deadline`; else stays `T2` | Stays `T2` (`Weight` reduced, re-keyed) | Cannot happen (`Dead` is not `Parked`) |
| **T3: Thread (`Normal`, Queued or Running)** | Cannot happen (`is_active()`) | Enqueued in `FairScheduler` | Restored in `FairScheduler` | `FairScheduler::dequeue_thread` | `FairScheduler::update_thread` | `FairScheduler::yield_thread` | `Fair` `Save` -> recompute; if `new == Deadline`, `Fair::switched_from`, fresh `[at, at+D]`, `Deadline::enqueue(Restore)` -> `T6` | If `upstream` has `Deadline`: `Fair` `Save` -> `Fair::switched_from` -> absorb lag/deadline -> `Deadline::enqueue(Restore)` -> `T6` | Stays `T3` (`Fair` `Save`/`Restore`) | Cannot happen (`on_thread_dead` requires `OffQueue`) |
| **T4: Thread (`Deadline`, OffQueue)** | CBS wakeup check at `at` -> `T6` (`Queued`) | Cannot happen (`OffQueue`) | Cannot happen (`!is_active()`) | Cannot happen (`!is_active()`) | Cannot happen | Cannot happen | Conserves CBS lag into new `DeadlineParams` (`T4`), or clears `m_deadline` -> `T1` if `Normal` | Absorbs `upstream` lag & `min` deadline (`T4`) | Deducts `upstream` proportional lag; stays `T4` or demotes to `T1` | `disown_all_queues`; `DeadlineScheduler::on_thread_dead` |
| **T5: Thread (`Deadline`, Parked in wait queue)** | Dequeued first (`T4`), then `enqueue(WakeUp)` -> `T6` | Cannot happen (`OffQueue`) | Cannot happen (`!is_active()`) | Cannot happen (`!is_active()`) | Cannot happen | Cannot happen | Updates `base` & CBS/key, re-keys `QueueKey`, propagates delta -> `T5` or `T2` | Updates `InheritedProfile` & key, absorbs lag if plain-queue sink -> `T5` | Splits lag at final sink into `upstream`; re-keys -> `T5` or `T2` | Cannot happen (`Dead` is not `Parked`) |
| **T6: Thread (`Deadline`, Queued or Running)** | Cannot happen (`is_active()`) | Preserves `(start, finish, slice)`, inserts into destination `m_queue` | Inserts into `m_queue` or `m_current` with reconstructed CBS state | Removes from `m_queue` (if `Queued`), clears `Active`, updates atomic hints | `slice -= elapsed`; if `slice <= 0`, advances $k$ periods in $O(1)$ and returns `true` | If `at >= start_time`, forfeits slice into next period; else no-op | `Deadline` `Save` -> conserve lag (or demote via `Deadline::switched_from` + `Fair::enqueue(Restore)` -> `T3`), resched/timer check | `Deadline` `Save` -> merge `upstream` lag & `min` deadline -> `Deadline::enqueue(Restore)` -> `T6` | `Deadline` `Save` -> charge CPU, return proportional lag to `upstream`; `Restore` in `Deadline` (`T6`) or `Fair` (`T3`) | Cannot happen (`on_thread_dead` requires `OffQueue`) |
| **Q1: `OwnedWaitQueue` (No `Deadline` waiters)** | N/A | N/A | N/A | N/A | N/A | N/A | N/A | If `upstream` is `Deadline`: updates `m_ipv`, becomes `Q2` (unowned sink) or `Q3` (owned) | Stays `Q1` | `~OwnedWaitQueue` asserts unowned & empty |
| **Q2: `OwnedWaitQueue` (`Deadline` waiters, `m_owner == nullptr` — Sink)** | N/A | N/A | N/A | N/A | N/A | N/A | N/A | Merges `upstream` lag & `min` deadline into `m_dynamic_deadline` | Evaluates live lag at `at`, returns proportional lag to `upstream`; stays `Q2` or becomes `Q1` | `~OwnedWaitQueue` after waiters wake |
| **Q3: `OwnedWaitQueue` (`Deadline` waiters, `m_owner != nullptr` — Non-sink)** | N/A | N/A | N/A | N/A | N/A | N/A | N/A | Updates `m_ipv`; forwards lag merge to final sink | Updates `m_ipv` (rescanning `m_waiters` when `min_deadline` loosens); final sink deposits lag into `upstream` | `disown_all_queues` / `assign_owner(nullptr)` (`Q3 -> Q2`) |

### 5. Concurrency and lock ordering

```text
ChainLockTransaction (IRQs + preemption off)
  ├── Thread::m_pi_lock <──> WaitQueueBase::m_lock   (token / chain-walk order)
  │     └── Scheduler::m_rqlock                      (Guard, in with_thread_rq)
  │           └── TimerQueue::m_lock                 (set_preemption_deadline)
  └── ISchedule::Puller::pull_from (outside PI locks)
        ├── victim.m_rqlock  (detach -> Placement::Migrating, then release)
        └── thief.m_rqlock   (attach -> Placement::Queued, then release)
```

## Alternatives considered

### Alternative A: Linux-style throttled CBS (`dl_throttled` + replenishment timer)

Rejected per user decision (Option B, 2026-12-25): Zircon-style non-throttling
period rollover (`finish_time += D`, `time_slice_ns += C`) avoids a second timer
tree and throttled sub-states across migrations and PI boosts while yielding
naturally via EDF ordering.

### Alternative B: Hop-by-hop dynamic lag caching during forward `complete_propagate`

Rejected: `complete_propagate` walks upstream-to-downstream and visits
intermediate `OwnedWaitQueue`s before acquiring the final running owner's
run queue lock and charging its live CPU consumption. Sink-anchored lag
conservation charges the final sink first and returns exact proportional lag to
`upstream` across arbitrary chain depths.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Scope of dynamic PI enablement | 1. Include `Discipline::Deadline` + `DeadlineScheduler` + 4 PI ops; 2. `Normal`-only refactor | Option 1: full `Deadline` + dynamic PI | — | Option 1 (`1`, 2026-12-25) |
| Deadline budget exhaustion model | A. Linux-style throttled freeze + replenishment timer; B. Zircon-style non-throttling CBS period advance | Option B: Zircon-style non-throttling CBS/EDF | — | Option B (`B`, 2026-12-25) |
| `Fair` (`Discipline::Normal`) interaction under PI | 1. Keep `FairScheduler` EEVDF `Save`/`Restore` + `debt_aside` untouched; 2. Rewrite `Fair` PI callbacks | Option 1: keep `FairScheduler` untouched | Asked agent to evaluate | Option 1 (`yes`, 2026-12-25) |

## Testing and verification

- Host unit tests (`//kernel/kernel/task/tests:deadline_profile`): 13 cases
  covering fixed-point `Utilization`, `DeadlineParams`, `Profile` recomputation,
  and `DeadlineDynamicState` CBS lag conservation identities.
- In-kernel `ktest` suites (`DeadlineSched.*`, `DeadlinePi.*`,
  `DeadlineBalance.*`, `DeadlinePiStress.*`): 19 cases across dual-image boots
  and 4-node NUMA, plus all existing `sched` and `sync` suites.
- LLDB `cpus` and `kthread` inspection via `./ours debug`, and guest instruction
  count via `./ours perf step-count`.

## Open questions

None
