# deadline-pi: dynamic CBS/EDF priority-inheritance propagation and DeadlineScheduler

**Date**: 2026-12-25

## Delivered

On branch `feat/deadline-pi` (from `baseline/20260824` at `d3dba23a4`), delivered
in four commits without touching `fair.hpp` or `fair.cpp`:

1. `65eea1e7b` — `feat(sched): add Utilization, DeadlineParams, and CBS profile math`
   Added `Utilization = ffl::Fixed<i64, 30>`, `MAX_DEADLINE_UTILIZATION`,
   `DeadlineParams`, and `DeadlineDynamicState` CBS lag/period conservation
   primitives; extended `BaseProfile`, `InheritedProfile`, `EffectiveProfile`,
   and `Profile::recompute_effective_profile()` + `inheritable_profile()` with
   13 host unit tests (`deadline_profile_test.cpp`).
2. `0a18335c9` — `feat(sched): implement non-throttling CBS/EDF DeadlineScheduler`
   Added `SchedulerState::m_deadline`, `Scheduler::queue_clock() const`,
   `DeadlineRunQueue`, and `DeadlineScheduler final : public ISchedule`
   (`deadline.hpp`, `deadline.cpp`) registered in
   `Scheduler::m_schedules[Discipline::Deadline]`, with 6 kernel tests
   (`deadline_sched_test.cpp`).
3. `e61589e46` — `feat(sched): implement dynamic CBS/EDF priority-inheritance propagation`
   Ranked `WaiterState::QueueKey` by `(Discipline, finish, seq)`; extended
   `WaiterState` and `OwnedWaitQueue` propagation across `(inherited_weight,
   uncapped_utilization, min_deadline)` and unowned queue dynamic sinks; and
   implemented the four dynamic PI update lambdas in `scheduler_pi.cpp`
   (`thread_base_profile_changed`, `upstream_thread_base_profile_changed`,
   `join_node_to_pi_graph`, `split_node_from_pi_graph`), verified by 8 kernel
   tests (`deadline_pi_test.cpp`).
4. Step 4 commit — `feat(sched): add SMP deadline balancing, stress tests, and lldb support`
   Implemented `DeadlineScheduler::on_thread_unpark`,
   `on_thread_affinity_changed`, and outer-locked
   `DeadlineScheduler::balance(BalanceMode, Puller &)` across `SchedDomain`s,
   updated `tools/ours/emu/lldb_ours.py` (`cpus` and `kthread` for `Deadline`),
   added `DeadlineBalance.*` and `DeadlinePiStress.*` suites, and graduated the
   design to `docs/design/261225/deadline-pi.md`.

5. Post-review cleanup — eliminated 60 helper/wrapper member methods across
   `Scheduler::Pi`, `Scheduler`, `SchedulerState`, `Thread`, `WaiterState`,
   `OwnedWaitQueue`, `DeadlineDynamicState`, `DeadlineParams`,
   `InheritedProfile`, `Profile`, and `DeadlineScheduler` (folding
   `DeadlineRunQueue` directly into `DeadlineScheduler`), expressing CBS and PI
   helpers as local lambdas inside their `.cpp` implementations.

## Verification

- `./ours check`: `format-cpp`, `format-gn`, `lint-docs`, `comments`, and
  `clang-tidy` (`-Wthread-safety` enabled) passed across all touched files.
- Tool unit tests: 555 passed (2 skipped).
- Host unit tests: 242 passed, 0 failed (including 13 `Deadline*Test.*` cases).
- Four-node NUMA boot (`./ours test --profile numa 'Deadline*' 'SchedDomains.*' 'Balancer.*' 'Steal.*'`):
  31/31 kernel tests passed, 0 failed, 0 skipped; 1/1 host test binary passed.
- LLDB live inspection (`./ours debug --break ours::task::DeadlineScheduler::update_thread`):
  `cpus` and `kthread 0..3` formatted active `Deadline` parameters
  (`util=0.3333 cap=4000000ns/12000000ns discipline=Deadline active=yes`) with
  zero `?` placeholders or false zero-weight alarms.
- Hot-path guest instructions (`SMP=2 ./ours perf step-count` on
  `ours::task::Thread::Current::yield()`, 30 intervals, `dbg.1`): `1726` median
  (`1725` min) vs `1698` (`1697` min) when `m_schedules[Discipline::Deadline]`
  was null (`+28` debug instructions from the two virtual `m_deadline` fast-path
  checks `pick_thread` and `next_event`, ~14 of which are `Canary::verify` in
  `dbg.1`). Hardware wall-clock latency was not measured.
- Full pre-merge gate (`./ours commit --base baseline/20260824 --full`): dual
  `dbg` + `rel` boots, all host tests, full `ktest all`, and LLDB `debugger`.

## Deviations from the design

- Added `EffectiveProfile::uncapped_utilization` and stored cached
  `OwnedWaitQueue::m_effective` (recomputed inside `Scheduler::Pi::common`) so
  `old_ep` and `new_ep` carry exact pre- and post-mutation uncapped utilization
  for both `Thread` and `OwnedWaitQueue` targets even when single-CPU effective
  utilization is capped at `1.0`.
- Added an explicit `bool m_has_pi_edge` flag on `WaiterState` instead of
  inferring edge presence from non-zero contribution, preserving multi-hop
  forwarding across `BaseProfile(..., /*is_inheritable=*/false)` threads that
  currently hold zero inherited weight/utilization while distinguishing
  test-only `park_without_edge` waiters.
- Charged a local running `Deadline` thread via `RunQueueGuard` in
  `Scheduler::join_node_to_pi_graph` before lending its slice to a remote CPU
  or unowned wait queue so CPU time consumed immediately before contending on a
  lock cannot be lent a second time.
- Extended `DeadlineScheduler::on_thread_unpark` to probe up to `MAX_BATCH`
  off-stack queued waiters when the newly woken thread itself is pinned to the
  crowded CPU, ensuring an idle peer is still woken to steal an already-queued
  movable `Deadline` waiter.

## Found along the way

- Live LLDB `cpus` inspection revealed that `FairRunQueue::m_num_queued` in
  `fair.cpp` drifts upward by `+1` whenever a `Normal` thread sleeps, because
  `enqueue_thread` increments `m_num_queued`, `set_next_thread` does not
  decrement it when moving the entity to `current_`, and `dequeue_thread(Sleep)`
  skips `dec_queued()` when `&ctx == m_queue.current()`. Per the `Fair`
  hands-off rule, `fair.*` was not edited; opened ticket **`T-0005`** and tied
  `DeadlineScheduler::m_num_queued` directly to `m_queue.insert` /
  `m_queue.erase` so `m_num_queued` never drifts.

## Not done

- Userspace `ProfileDispatcher` / profile syscalls (explicit non-goal for this
  kernel-mechanism task).
- Global hard admission rejection across hotplug/affinity mutations (placement
  uses soft `MAX_DEADLINE_UTILIZATION` headroom and lowest-utilization fallback,
  matching Zircon).
