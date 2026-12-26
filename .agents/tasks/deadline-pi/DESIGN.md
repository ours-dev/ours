# deadline-pi: dynamic priority-inheritance propagation and CBS/EDF deadline scheduling

**Date**: 2026-12-25
**Status**: Implemented

## Problem

The four dynamic priority-inheritance (PI) entry points in
`kernel/kernel/task/scheduler_pi.cpp` (`Scheduler::thread_base_profile_changed`,
`Scheduler::upstream_thread_base_profile_changed`,
`Scheduler::join_node_to_pi_graph`, and `Scheduler::split_node_from_pi_graph`)
pass empty placeholder lambdas into `Scheduler::Pi::common`. As a consequence:

1. `Discipline::Deadline` is declared in `scheduler_profiles.hpp` and ranked
   above `Discipline::Normal` in `DISCIPLINES_BY_RANK`, yet `Scheduler` has no
   `ISchedule` implementation at `m_schedules[Discipline::Deadline]`, and
   `BaseProfile`, `InheritedProfile`, and `EffectiveProfile` carry only
   `Weight`.
2. `OwnedWaitQueue::complete_propagate` propagates only scalar `Weight`, skips
   calling `Scheduler` PI hooks on `OwnedWaitQueue` hops despite explicit
   template instantiations for `Target = OwnedWaitQueue` in `scheduler_pi.cpp`,
   and aborts early when `delta_weight == 0`.
3. `WaitQueueBase` computes waiter keys via `arrived + scheduling_period() /
   weight`, which saturates to `SchedTime::max()` when a pure `Deadline` thread
   has `weight == 0`, placing real-time waiters behind `LOWEST_PRIORITY`
   threads.
4. Without dynamic CBS/EDF parameter propagation across those four lambdas,
   deadline-driven threads cannot lend their absolute deadlines to lock owners
   on `join` (suffering unbounded priority inversion) and cannot deduct CPU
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
    `Utilization::epsilon() <= utilization <= MAX_DEADLINE_UTILIZATION`, with
    `capacity == std::max(deadline * utilization, SchedDuration{1})` when built
    from `(utilization, deadline)` and
    `utilization == std::max(Utilization::from_ratio(capacity.raw(), deadline.raw()), Utilization::epsilon())`
    when built from `(capacity, deadline)`). Thus `utilization > Utilization{0}`
    is the single exact predicate for deadline presence.

#### Static and dynamic profile types (`scheduler_profiles.hpp`, `scheduler_state.hpp`, `owned_wait_queue.hpp`)

- `BaseProfile`:
  - `BaseProfile(i32 priority, bool inheritable = true)`:
    `discipline = Discipline::Normal`, `weight = priority_to_weight(priority)`,
    `deadline = {}`, `inheritable`.
  - `explicit BaseProfile(DeadlineParams const &params, bool inheritable = true)`:
    `discipline = Discipline::Deadline`, `weight = Weight{0}`,
    `deadline = params`, `inheritable`.
- `InheritedProfile`:
  - Static fields:
    - `Weight inherited_weight{}` — linear sum of upstream `Normal` weights.
    - `Utilization uncapped_utilization{}` — linear sum of upstream uncapped
      deadline utilizations.
    - `SchedDuration min_deadline{SchedDuration::max()}` — minimum relative
      deadline across active upstream deadline contributors (`SchedDuration::max()`
      whenever `uncapped_utilization == Utilization{0}`).
- `EffectiveProfile`:
  - Fields: `Discipline discipline`, `Weight weight`, `DeadlineParams deadline`.
  - `Profile::recompute_effective_profile()`:
    1. `effective.weight = base.weight + inherited.inherited_weight;` (always
       maintained even while `effective.discipline == Discipline::Deadline`, so
       an intermediate `Normal` thread promoted to `Deadline` still forwards its
       own and its `Normal` waiters' weights downstream).
    2. If `base.discipline == Discipline::Deadline || inherited.uncapped_utilization > Utilization{0}`:
       - `effective.discipline = Discipline::Deadline`
       - `total_util = inherited.uncapped_utilization + (base.discipline == Discipline::Deadline ? base.deadline.utilization : Utilization{0})`
       - `min_dl = std::min(inherited.min_deadline, base.discipline == Discipline::Deadline ? base.deadline.deadline : SchedDuration::max())`
       - `capped_util = std::min(total_util, MAX_DEADLINE_UTILIZATION)`
       - `effective.deadline = DeadlineParams{capped_util, min_dl}`
    3. Else:
       - `effective.discipline = Discipline::Normal`
       - `effective.deadline = DeadlineParams{}`
- `SchedulerState::DeadlineState` (`m_deadline` on `SchedulerState`, and
  matching `DeadlineDynamicState m_dynamic_deadline` on `OwnedWaitQueue`):
  - `SchedTime start_time{}` — start of active CBS period (`finish_time - D`).
  - `SchedTime finish_time{}` — absolute EDF deadline of active CBS period.
  - `SchedDuration time_slice_ns{}` — remaining execution budget in active
    period.
  - Sink invariant: only **PI graph sinks** (a `Thread` not currently lending a
    PI edge to an `OwnedWaitQueue`, or an `OwnedWaitQueue` with
    `m_owner == nullptr`) hold live time-evolving CBS lag. Any node currently
    lending an active PI edge downstream has transferred 100% of its live lag to
    its chain's sink; `Thread::m_deadline.finish_time` on an intermediate parked
    thread is kept updated solely to key its position in its blocking queue's
    `m_waiters` tree.

#### `DeadlineRunQueue` and `DeadlineScheduler` (`deadline.hpp`, `deadline.cpp`)

- `DeadlineRunQueue` holds:
  - `Queue queue_` — intrusive red-black `MultiSet` over
    `SchedulerState::m_runqueue_hook` ordered by
    `(finish_time, start_time)` ascending.
  - `SchedulerState *current_ = nullptr` — active running `Deadline` entity on
    this CPU (kept off `queue_`, matching `FairRunQueue`).
  - `usize m_num_queued = 0` — count of waiting `Deadline` threads in `queue_`.
- `DeadlineScheduler final : public ISchedule` holds:
  - `DeadlineRunQueue m_queue`
  - `std::atomic<Utilization> m_utilization{}` — relaxed hint of total capped
    `effective.deadline.utilization` across active `Deadline` threads on this
    CPU (running + waiting).
  - `std::atomic<usize> m_num_runnable{}` — relaxed hint of active `Deadline`
    threads on this CPU (running + waiting).
  - `TimePoint<> m_next_balance{}` and `CpuNum m_cpu = 0`.
  - Registered in `Scheduler::m_schedules` at `Discipline::Deadline` and
    initialized in `Scheduler::init(cpunum)`.
- `Scheduler::queue_clock() const -> SchedTime`: asserts `m_rqlock.assert_held()`
  and returns `m_clock` so `DeadlineScheduler` reads the exact queue instant
  established by `RunQueueGuard`.

### 3. Dynamic CBS/EDF PI conservation equations

For any active CBS sink node $X$ with effective utilization $U > 0$, relative
deadline $D > 0$, capacity $C = \max(D \cdot U, 1\text{ ns})$, absolute deadline
$f$, and remaining slice $s$, its **CBS service lag** at monotonic instant $t$
is:

$$L(X, t) = s - (f - t) \cdot U$$

- At period start ($t = f - D, s = C$): $L = C - D \cdot U = 0$.
- Executing on a CPU for $\Delta t$ reduces $s$ by $\Delta t$ while advancing
  wall time by $\Delta t$, changing $L$ by $-(1 - U)\Delta t \le 0$.
- Waiting without CPU execution for $\Delta t$ leaves $s$ and $f$ constant while
  advancing $t$ by $\Delta t$, changing $L$ by $+U \Delta t > 0$ automatically
  without periodic background updates.
- **Period rollover invariance**: advancing $(f, s) \mapsto (f + k D, s + k C)$
  leaves $L(X, t)$ algebraically unchanged.

#### Reconstructing `(start_time, finish_time, time_slice_ns)` at a sink

Given `(now, params = (C', D', U'), candidate_f, lag)`:

1. Clamp `lag` to `[-2 * C', C']` to bound worst-case lag accumulation, just as
   `FairScheduler` bounds `owed` to `[-2 * slice, +2 * slice]`.
2. Compute `s = lag + (candidate_f - now) * U'`.
3. If `s <= 0` (the budget for `candidate_f` is already spent):
   - Advance by $k = \lfloor (-s) / C' \rfloor + 1$ periods in $O(1)$:
     `f = candidate_f + D' * k`
     `s = std::clamp(lag + (f - now) * U', SchedDuration{1}, C')`
4. Else if `s > C'` (positive lag exceeds what fits before `candidate_f`):
   - Pull `f` earlier so `s == C'` preserves `lag`:
     `f = now + D' - (lag / U')`
     `s = C'`
5. Write `start_time = f - D'`, `finish_time = f`, `time_slice_ns = s`.

For an unowned `OwnedWaitQueue` sink $Q$ with `uncapped_utilization` $U_Q > 0$
(which may exceed `1.0`) and `min_deadline` $D_Q$, the same formulas use $U_Q$
and $C_Q = \max(D_Q \cdot U_Q, 1\text{ ns})$ directly so multi-waiter queues
conserve uncapped lag without premature `1.0` clipping.

#### Evaluating live lag of a sink prior to mutation

When reading a sink's live lag `live_lag(X, now)` before a PI mutation:
- If $X$ is an active runnable `Thread` (`runqueue_state().is_active()`) or an
  unowned `OwnedWaitQueue` (`m_ipv.uncapped_utilization > 0 && m_owner == nullptr`):
  `lag = s - (f - now) * U`.
- If $X$ is an **off-queue `Thread`** (`!runqueue_state().is_active()`, e.g. a
  sleeping thread or a waking thread before placement): apply the CBS wakeup cap
  — if `s <= 0 || now >= f || s > (f - now) * U`, its prior sleeping period
  carries `lag = 0` and fresh deadline `now + D`; otherwise `lag = s - (f - now) * U <= 0`
  (preserving negative lag / spent budget so sleep-park-unpark cannot amplify
  bandwidth).

#### The four `Scheduler` PI operations (Zircon `Scheduler::Pi` counterparts)

1. `Scheduler::thread_base_profile_changed(Thread &thread)`
   (counterpart: Zircon `Scheduler::ThreadBaseProfileChanged`):
   - Runs under `thread`'s `RunQueueGuard` at `now = scheduler.queue_clock()`.
   - If `thread` is currently an intermediate PI node (parked in an
     `OwnedWaitQueue` with `has_pi_contribution()`), its lag is already lent
     downstream; if `new_ep.discipline == Deadline`, update
     `thread.m_deadline.finish_time` (`now + new_ep.deadline.deadline` when
     entering `Deadline`, or `start_time + new_ep.deadline.deadline` when
     staying `Deadline`) for waiter-tree ordering.
   - Otherwise (`thread` is a sink):
     - If `old_ep.discipline == Normal && new_ep.discipline == Normal`: no
       deadline action (`FairScheduler` handles `Save`/`Restore`).
     - If `old_ep.discipline == Normal && new_ep.discipline == Deadline`:
       initialize fresh period `[now, now + D']` with `time_slice_ns = C'`.
     - If `old_ep.discipline == Deadline && new_ep.discipline == Normal`:
       clear `thread.m_deadline = {}`.
     - If `old_ep.discipline == Deadline && new_ep.discipline == Deadline`:
       capture `L = live_lag(thread, old_ep, now)` and
       `candidate_f = thread.m_deadline.start_time + new_ep.deadline.deadline`,
       then `reconstruct_deadline(now, new_ep.deadline, candidate_f, L)`.

2. `Scheduler::join_node_to_pi_graph(Upstream const &upstream, Target &target)`
   (counterpart: Zircon `Scheduler::JoinNodeToPiGraph`):
   - `upstream` was a sink immediately prior to adding its outgoing edge.
   - If `target` is an intermediate node (an `OwnedWaitQueue` with
     `m_owner != nullptr`, or a `Thread` parked in an `OwnedWaitQueue` with
     `has_pi_contribution()`): if `target` is a `Deadline` `Thread`, tighten
     `target.m_deadline.finish_time` with `upstream`'s active `finish_time` for
     `WaitQueueBase` ordering; lag passes through untouched to the final sink.
   - If `target` is the **final sink** (`OwnedWaitQueue` with `m_owner == nullptr`,
     or unlinked/runnable/plain-queue `Thread`):
     - At `now` (`scheduler.queue_clock()` for `Thread`,
       `to_sched_time(SteadyClock::now())` for unowned `OwnedWaitQueue`), read
       `L_up = live_lag(upstream, now)` and `f_up = active_finish(upstream, now)`.
     - If `upstream` had no `Deadline` utilization (`U_up == 0`), `L_up = 0` and
       `f_up = SchedTime::max()`.
     - Combine with `target`'s pre-join sink lag `L_old` (0 if `target` was
       `Normal` or empty) and pre-join `f_old` (`now + D'` if `target` was
       `Normal` or empty):
       `L_new = L_old + L_up`
       `candidate_f = std::min(f_old, f_up)`
     - Reconstruct `target`'s dynamic CBS state from `(now, new_params, candidate_f, L_new)`.

3. `Scheduler::split_node_from_pi_graph(Upstream &upstream, Target &target)`
   (counterpart: Zircon `Scheduler::SplitNodeFromPiGraph`):
   - `upstream` is the origin node whose outgoing edge was just severed, so
     `upstream` becomes a new sink once the split completes, and its lock is
     held in the active `ChainLockTransaction` throughout `complete_propagate`.
   - If `target` is an intermediate node: update `target.m_deadline` if `target`
     demotes to `Normal` (`m_deadline = {}`), and continue to the final sink.
   - If `target` is the **final sink**:
     - If `upstream` carries `Deadline` utilization $U_{\text{up}} > 0$ (where
       `target`'s pre-split uncapped utilization was $U_{\text{old}} \ge U_{\text{up}}$):
       - Under `target`'s `RunQueueGuard` (so any running CPU execution on
         `target` is charged up to `now` first!), evaluate
         `L_total = live_lag(target, old_params, now)`.
       - Compute `upstream`'s exact proportional share using 128-bit arithmetic:
         $$\Delta L = \left\lfloor \frac{L_{\text{total}} \cdot U_{\text{up}}}{U_{\text{old}}} \right\rfloor \quad (\text{exact } \Delta L = L_{\text{total}} \text{ when } U_{\text{up}} == U_{\text{old}})$$
       - Remainder on `target`: $L_{\text{rem}} = L_{\text{total}} - \Delta L$
         (so $\Delta L + L_{\text{rem}} \equiv L_{\text{total}}$ with **zero**
         rounding drift).
       - Reconstruct `upstream` as a live sink at `now` with lag $\Delta L$
         (keeping `upstream`'s own stored `finish_time` if `upstream` is a
         `Thread`, or `std::min(upstream_f, target_f)` if `upstream` is an
         `OwnedWaitQueue` retaining waiters).
       - If `target` remains `Deadline`, reconstruct `target` at `now` with lag
         $L_{\text{rem}}$; if `target` demotes to `Normal`, clear
         `target.m_deadline = {}`.

4. `Scheduler::upstream_thread_base_profile_changed(Thread const &upstream, Target &target)`
   (counterpart: Zircon `Scheduler::UpstreamThreadBaseProfileChanged`):
   - `upstream` is already linked into the PI chain (`L_unlent(upstream) == 0`).
   - At intermediate `Thread` hops: keep `m_deadline` consistent with
     `new_ep.discipline` for waiter-tree re-keying.
   - At the **final sink** at `now`:
     - If `target` becomes `Normal` (`U_new == 0`): clear dynamic deadline state.
     - If `target` transitions `Normal -> Deadline`: initialize fresh period
       `[now, now + D']` with `L = 0` and `candidate_f = min(now + D', upstream_f)`.
     - If `target` stays `Deadline`: capture `L_old = live_lag(target, old_params, now)`;
       if `target`'s uncapped utilization decreased (`U_new_uncapped < U_old_uncapped`,
       e.g. `upstream` switched `Deadline -> Normal` while another `Deadline`
       waiter remained), scale `L_new = L_old * U_new_uncapped / U_old_uncapped`;
       otherwise keep `L_new = L_old` (piecewise-constant bandwidth integral has
       zero jump at `now`), update `candidate_f` (`min` with `upstream`'s
       deadline when tightened, or `start_time + D'`), and reconstruct `target`.

### 4. States × operations

Rows cover every distinct node state; columns cover every scheduling and PI
operation.

| State | `enqueue(WakeUp / Initial)` | `enqueue(Migrated)` | `enqueue(Restore)` | `dequeue(Sleep / None / Save)` | `update_thread(elapsed)` | `yield_thread()` | `thread_base_profile_changed` | `join_node_to_pi_graph` (as `target`) | `split_node_from_pi_graph` (as `target`) | `on_thread_dead` / `disown_all_queues` |
|---|---|---|---|---|---|---|---|---|---|---|
| **T1: Thread (`Normal`, OffQueue / Sleeping)** | Cannot reach `DeadlineScheduler` (dispatched to `FairScheduler`) | Cannot happen (`OffQueue` is not `Migrating`) | Cannot happen (`Save`/`Restore` only wraps active threads) | Cannot happen (`!is_active()`) | Cannot happen (not `m_curr_thread`) | Cannot happen (not `m_curr_thread`) | Updates `base`; if `new == Deadline`, inits fresh `[now, now + D]` (`T4`) | If `upstream` has `Deadline`, promotes to `T4` with conserved lag & `min` deadline; else stays `T1` | Cannot happen with `Deadline` split (`Normal` holds no `Deadline` edge); `Weight` split stays `T1` | `disown_all_queues` unlinks empty/owned queues; `FairScheduler::on_thread_dead` |
| **T2: Thread (`Normal`, Parked in `WaitQueue` / `OwnedWaitQueue`)** | Cannot happen while `Parked` (`try_unpark_thread` / `wake_threads` dequeues waiter first -> `T1`) | Cannot happen (`Parked` is `OffQueue`) | Cannot happen (`!is_active()`) | Cannot happen (`!is_active()`) | Cannot happen | Cannot happen | Updates `base`, re-keys in wait queue (`QueueKey`), propagates delta if linked; promotes to `T5` if `new == Deadline` | Promotes to `T5` if `upstream` has `Deadline` (absorbs lag if sink, re-keys in wait queue); else stays `T2` | Stays `T2` (`Weight` reduced, re-keyed in wait queue) | Cannot happen (`Dead` thread is not `Parked`) |
| **T3: Thread (`Normal`, Queued or Running)** | Cannot happen (`is_active()` asserts) | Enqueued in `FairScheduler` (`Queued`) | Restored in `FairScheduler` | `FairScheduler::dequeue_thread` (`OffQueue` or `Save`) | `FairScheduler::update_thread` | `FairScheduler::yield_thread` | `Fair` `Save` -> recompute; if `new == Deadline`, `Fair::switched_from`, fresh `[now, now+D]`, `Deadline::enqueue(Restore)` -> `T6`, resched check | If `upstream` has `Deadline`: `Fair` `Save` -> `Fair::switched_from` -> absorb lag/deadline -> `Deadline::enqueue(Restore)` -> `T6`, resched check | Stays `T3` (`Fair` `Save`/`Restore`, `profile_changed`) | Cannot happen (`on_thread_dead` requires `OffQueue` & `!on_cpu`) |
| **T4: Thread (`Deadline`, OffQueue / Sleeping)** | CBS wakeup check at `now`: resets `[now, now+D], C` if `now >= f` or `s > (f-now)*U`, else keeps `(f, s)` -> `T6` (`Queued`) | Cannot happen (`OffQueue` is not `Migrating`) | Cannot happen (`!is_active()`) | Cannot happen (`!is_active()`) | Cannot happen | Cannot happen | Conserves CBS lag into new `DeadlineParams` (`T4`), or clears `m_deadline` -> `T1` if `new == Normal` | Absorbs `upstream` lag & `min` deadline, reconstructs `(start, finish, slice)` (`T4`) | Deducts `upstream`'s proportional lag into `upstream`; stays `T4` or demotes to `T1` if `U == 0` | `disown_all_queues`; `DeadlineScheduler::on_thread_dead` (no-op) |
| **T5: Thread (`Deadline`, Parked in `WaitQueue` / `OwnedWaitQueue`)** | Dequeued from wait queue first (`T4`), then `enqueue(WakeUp)` -> `T6` | Cannot happen (`Parked` is `OffQueue`) | Cannot happen (`!is_active()`) | Cannot happen (`!is_active()`) | Cannot happen | Cannot happen | Updates `base`, updates CBS state (sink) or `finish_time` (intermediate), re-keys `QueueKey`, propagates delta -> `T5` or `T2` | Updates `InheritedProfile`, absorbs lag (if sink in plain queue) or tightens `finish_time` (if intermediate), re-keys `QueueKey` -> `T5` | Splits lag at final sink into `upstream`; re-keys `QueueKey` -> `T5` or `T2` (`U == 0`) | Cannot happen (`Dead` thread is not `Parked`) |
| **T6: Thread (`Deadline`, Queued or Running)** | Cannot happen (`is_active()` asserts) | Preserves `(start, finish, slice)`, inserts into destination `DeadlineRunQueue` (`Queued`) | Inserts into `m_queue` (`Queued`) or `current_` (`Running`) with PI-reconstructed `(start, finish, slice)` | Removes from `m_queue` (if `Queued`), clears `Active`, decrements `m_num_runnable` & `m_utilization` (`T4` or `Migrating`) | `slice -= elapsed`; if `slice <= 0`, rolls period forward by $k$ periods (`finish += k*D, slice += k*C`) and returns `true` | If `now >= start_time`, forfeits slice (`start = finish, finish += D, slice = C`); else no-op | `Deadline` `Save` -> conserve lag (or clear if `Normal`, `Deadline::switched_from`, `Fair::enqueue(Restore)` -> `T3`) -> `Restore`, resched/timer check | `Deadline` `Save` -> merge `upstream` lag & `min` deadline -> `Deadline::enqueue(Restore)` -> `T6`, resched/timer check | `Deadline` `Save` -> charge CPU, return proportional lag to `upstream`; `Restore` in `Deadline` (`T6`) or `Fair` (`T3` if `U == 0`), resched/timer check | Cannot happen (`on_thread_dead` requires `OffQueue` & `!on_cpu`) |
| **Q1: `OwnedWaitQueue` (No `Deadline` waiters)** | N/A | N/A | N/A | N/A | N/A | N/A | N/A | If `upstream` (`Thread`) is `Deadline`: updates `m_ipv`, becomes `Q2` (if unowned, storing sink lag/deadline) or `Q3` (if owned) | Stays `Q1` (`Weight` reduced) | `~OwnedWaitQueue` asserts `m_owner == nullptr` and empty |
| **Q2: `OwnedWaitQueue` (`Deadline` waiters, `m_owner == nullptr` — Sink)** | N/A | N/A | N/A | N/A | N/A | N/A | N/A | Merges `upstream` waiter's lag & `min` deadline into `Q2`'s live sink state | Evaluates `Q2` live lag at `now`, returns `upstream` waiter's proportional lag; stays `Q2` or becomes `Q1` (`U == 0`) | `~OwnedWaitQueue` after all waiters wake (`Q1`) |
| **Q3: `OwnedWaitQueue` (`Deadline` waiters, `m_owner != nullptr` — Non-sink)** | N/A | N/A | N/A | N/A | N/A | N/A | N/A | Updates `m_ipv` (`uncapped_utilization`, `min_deadline`); forwards lag merge to chain's final sink | Updates `m_ipv` (recomputing `min_deadline` across `m_waiters` if needed); final sink deposits proportional lag back into `upstream` | `disown_all_queues` / `assign_owner(nullptr)` removes `Q3 -> owner` edge (`Q3 -> Q2`) |

### 5. `WaitQueueBase` and `OwnedWaitQueue` extensions

1. **`WaiterState::QueueKey` (`wait_queue_base.hpp`, `wait_queue_base.cpp`)**:
   - Adds `Discipline discipline{Discipline::Normal}` before `SchedTime finish`
     and `u64 seq`.
   - `operator<` compares `outranks(discipline, other.discipline)` first, then
     `finish < other.finish`, then `seq < other.seq`.
   - Key calculation helper `key_of(SchedTime arrived, SchedulerState const &ctx, u64 seq)`:
     - When `ctx.discipline() == Discipline::Deadline`:
       `finish = ctx.m_deadline.finish_time > SchedTime{0} ? ctx.m_deadline.finish_time : arrived + ctx.m_profile.effective.deadline.deadline`.
     - When `ctx.discipline() == Discipline::Normal`:
       `finish = arrived + scheduling_period() / ctx.weight()` (identical to
       existing `finish_of`, preserving all `WaitKey.*` behaviors).
2. **`WaiterState` PI contribution record**:
   - Replaces scalar `Weight m_pi_contribution` with `InheritedProfile m_pi_profile{}`.
   - Keeps `pi_contribution() const noexcept -> Weight { return m_pi_profile.inherited_weight; }`
     for existing weight callers/tests, and adds `pi_profile() const noexcept -> InheritedProfile const &`
     plus `has_pi_contribution() const noexcept -> bool`
     (`m_pi_profile.inherited_weight != Weight{} || m_pi_profile.uncapped_utilization != Utilization{}`).
3. **`OwnedWaitQueue::begin_propagate` and `complete_propagate` (`owned_wait_queue.cpp`)**:
   - `begin_propagate(Thread -> OWQ)` snapshots the thread's full contribution:
     `inherited_weight = effective.weight`,
     `uncapped_utilization = base_deadline_util + inherited.uncapped_utilization`,
     and `min_deadline = effective.deadline.deadline` (when `uncapped_utilization > 0`,
     else `SchedDuration::max()`).
   - `complete_propagate` updates `inherited_weight` and `uncapped_utilization`
     by linear delta, updates `min_deadline` in $O(1)$ whenever the minimum is
     not loosened (and rescans `owq.m_waiters` or `target.m_owned_wait_queues`
     only when `uncapped_utilization > 0 && lost_min_deadline <= old_min_deadline`),
     and invokes `Scheduler::{join_node_to_pi_graph, split_node_from_pi_graph, upstream_thread_base_profile_changed}`
     on **both `OwnedWaitQueue` hops and `Thread` hops**.
   - Debug invariants `ipv_is_the_waiters_sum()` and
     `inherited_is_the_owned_sum()` verify all three fields
     (`inherited_weight`, `uncapped_utilization`, `min_deadline`).

### 6. Concurrency and lock ordering

```text
ChainLockTransaction (IRQs + preemption off)
  ├── Thread::m_pi_lock <──> WaitQueueBase::m_lock   (token / chain-walk order)
  │     └── Scheduler::m_rqlock                      (RunQueueGuard via with_thread_rq)
  │           └── TimerQueue::m_lock                 (set_preemption_deadline)
  └── ISchedule::Puller::pull_from (outside PI locks)
        ├── victim.m_rqlock  (detach -> Placement::Migrating, then release)
        └── thief.m_rqlock   (attach -> Placement::Queued, then release)
```

- Every cell in Section 4 executes with interrupts and preemption disabled.
- All work under `ChainSpinLock` and `m_rqlock` is bounded and allocation-free:
  intrusive RB-tree operations are $O(\log N)$, period rollover uses $O(1)$
  integer division rather than a `while` loop, and `min_deadline` rescan runs
  only when multiple deadline contributors share one node and the tightest one
  leaves.
- **Remote running target race**: When CPU A propagates PI onto `target` running
  on CPU B, `with_thread_rq` acquires CPU B's `RunQueueGuard`, which calls
  `scheduler.update_runtime()` before `dequeue_thread(Save)`. CPU B's elapsed
  execution up to `now` is therefore charged under `old_ep` before lag is read,
  and CPU A sends a reschedule IPI to CPU B after dropping `m_rqlock`.
- **Concurrent migration race**: `ISchedule::Puller::pull_from` never acquires
  `m_pi_lock`; if `target` is mid-migration (`Placement::State::Migrating`),
  `with_thread_rq` drops `m_rqlock` and spins on `arch::spin_hint()` until
  `attach_thread()` marks `target` `Queued` on its destination CPU.

### 7. Failure and undo

- **`park_thread_preamble_locked` early abort** (`Status::TimeOut` or pending
  kill/suspend signal): `enqueue_and_assign_owner_locked` does not call
  `begin_propagate(*curr, *this, ADD_SINGLE_EDGE_OP)`, leaving `curr` in state
  `T3`/`T6` with untouched `DeadlineState` and `m_pi_profile == {}`.
- **`ChainSpinLock` backoff or cycle refusal**: All chain locks are acquired
  prior to `Transaction::finalize()`. On `Backoff` or `RefuseCycle`,
  `unlock_pi_chain_common` releases locks without having touched any profile or
  CBS field, leaving every node in its exact initial row of the Section 4 table.
- **`disown_all_queues` on thread exit**: Notice `OwnedWaitQueue::disown_all_queues`
  currently calls `owq.reset_owner()` directly on an exiting thread (`Dead`
  threads own no locks in normal operation, and if one still owns an
  `OwnedWaitQueue`, `begin_propagate(*owq, *thread, REMOVE_SINGLE_EDGE_OP)`
  cleanly transitions `owq` from `Q3` to `Q2` so waiting threads retain their
  sink lag and `thread` clears `inherited`). We use `begin_propagate` with
  `StopAtCycle` chain locking or `reset_owner` when empty so `Q3 -> Q2` holds
  even if a thread exits while still listed as an owner.

## Alternatives considered

### Alternative A: Linux-style throttled CBS (`dl_throttled` + replenishment timer)

When `time_slice_ns` reaches zero, mark the thread throttled, dequeue it from
the active EDF tree, insert it into a per-CPU replenishment timer tree armed for
`finish_time`, and allow lower-ranked `Normal` threads to run in the meantime.

- **Rejected** (per user decision of 2026-12-25, Option B): Throttling adds a
  second per-CPU timer tree, splits runnable `Placement` into an extra
  throttled sub-state across migrations and PI boosts (a throttled mutex owner
  must either unthrottle on PI boost or stall urgent waiters until its
  replenishment timer fires), and complicates `dequeue_thread` / `num_runnable`
  accounting. Zircon-style non-throttling period rollover (`finish_time += D`,
  `time_slice_ns += C`) keeps every runnable `Deadline` thread in one EDF tree,
  yields naturally to earlier-deadline `Deadline` peers, and requires zero
  extra timer infrastructure.

### Alternative B: Hop-by-hop dynamic lag caching during forward `complete_propagate`

Store and mutate live CBS lag at every intermediate `OwnedWaitQueue` and parked
`Thread` as `complete_propagate` walks forward from `upstream` toward the chain
root.

- **Rejected**: `complete_propagate` walks **upstream-to-downstream** (`W0 ->
  Q0 -> T1 -> Q1 -> T2`). On a mid-chain removal (such as `W0` timing out on
  `Q0` while `T2` is actively executing on another CPU), the walk visits `Q0`
  and `T1` **before** acquiring `T2`'s `RunQueueGuard` and charging `T2`'s
  actual CPU execution. Any lag read from `Q0` before reaching `T2` would miss
  the CPU budget `T2` already burned, re-opening a multi-hop bandwidth
  amplification hole. Anchoring live CBS state at PI graph sinks and splitting
  directly between the charged final sink (`target`) and the locked origin
  (`upstream`) solves single-hop and arbitrary multi-hop chains with exact
  nanosecond conservation.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Scope of dynamic PI enablement | 1. Include `Discipline::Deadline` + `DeadlineScheduler` + 4 PI ops; 2. `Normal`-only refactor | Option 1: full `Deadline` + dynamic PI | — | Option 1 (`1`, 2026-12-25) |
| Deadline budget exhaustion model | A. Linux-style throttled freeze + replenishment timer; B. Zircon-style non-throttling CBS period advance | Option B: Zircon-style non-throttling CBS/EDF | — | Option B (`B`, 2026-12-25) |
| `Fair` (`Discipline::Normal`) interaction under PI | 1. Keep `FairScheduler` EEVDF `Save`/`Restore` + `debt_aside` untouched; 2. Rewrite `Fair` PI callbacks | Option 1: keep `FairScheduler` untouched | Asked agent to evaluate | Option 1 (`yes`, 2026-12-25) |

## Testing and verification

1. **Host unit tests (`./ours test`)**:
   - Fixed-point `Utilization` and `DeadlineParams` boundary arithmetic
     (sub-microsecond to multi-hour periods, `MAX_DEADLINE_UTILIZATION` capping,
     `Profile::recompute_effective_profile` across `Normal`, `Deadline`, and
     mixed `Normal + Deadline`, and CBS lag reconstruction algebraic
     identities: rollover invariance, join conservation, split conservation).
2. **In-kernel `ktest` suites (dual-image `dbg` + `rel` QEMU boots & 4-node NUMA)**:
   - `DeadlineSched.*`: EDF ordering among multiple periods, strict rank
     preemption over `Normal`, CBS wakeup rule (anti-amplification on rapid
     sleep/wake vs fresh period after virtual time), non-throttling period
     rollover, bounded `yield()`, and tickless `next_event()` preemption timer
     accuracy.
   - `DeadlinePi.*`: all 4 dynamic PI operations (`thread_base_profile_changed`,
     `upstream_thread_base_profile_changed`, `join_node_to_pi_graph`,
     `split_node_from_pi_graph`), `Normal` mutex owner inheriting `Deadline` and
     restoring `Fair` EEVDF state on release, bandwidth conservation across
     `Mutex` acquire/release (`owner_exec + waiter_remaining <= capacity + jitter`),
     multi-waiter `min_deadline` tightening and loosening, unowned queue lag
     accrual + `assign_owner`, 3-hop chain propagation with mid-chain timeout,
     `WaitQueue` `Deadline > Normal` and EDF wake ordering, and `RwLock` writer
     deadline inheritance.
   - `DeadlineBalance.*` & `DeadlinePiStress.*`: SMP utilization placement,
     idle/periodic `Puller` migration across 4-node NUMA domains, and concurrent
     multi-CPU `Mutex` / `override_base_profile` stress across mixed `Normal`
     and `Deadline` threads.
   - Existing suites (`Fair*`, `WaitKey.*`, `PiPropagate.*`, `PiChain*`,
     `Mutex*`, `RwLockPi.*`, `ISchedule.*`, `Balancer.*`, `Steal.*`) must all
     pass with zero regressions.
3. **Debugger & hot-path verification**:
   - `./ours debug` verifying `cpus` and `kthread` on a live `Deadline` thread.
   - `./ours perf step-count` on `Thread::Current::yield()` confirming no
     hot-path instruction regression on `Normal` scheduling.

## Open questions

None
