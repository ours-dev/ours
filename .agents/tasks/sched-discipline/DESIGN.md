# sched-discipline: `ours::task::sched`, global `sched::Discipline`, and thread-only CBS PI

**Date**: 2027-01-02
**Status**: Accepted

## Problem

Two structural bottlenecks couple `ours::task::Scheduler` and `OwnedWaitQueue`:

1. **Per-CPU policy objects cannot host cross-CPU or global policy.** `FairScheduler` and `DeadlineScheduler` live as per-CPU `ISchedule` instances, so 400 lines of Deadline CBS priority-inheritance math ended up inside root `Scheduler` (`kernel/kernel/task/scheduler_pi.cpp`, 537 lines), violating ADR-T1 ("root `Scheduler` knows no discipline's policy"). `DeadlineScheduler` also carries a static global `INSTANCES[MAX_CPU]` array inside a per-CPU class.
2. **Unowned-queue CBS lag storage creates a 2×2 type explosion.** `OwnedWaitQueue::m_dynamic_deadline` (24 bytes on every `OwnedWaitQueue`, `Mutex`, and `RwLock`) exists solely to store CBS lag while a queue has waiters and `m_owner == nullptr`. Supporting `(Thread | OwnedWaitQueue) × (Thread | OwnedWaitQueue)` forced 4 templates (10 instantiations) on `Scheduler`, 4 pass-through `OwnedWaitQueue` overloads that touch zero scheduler state, and `friend class Scheduler` on `OwnedWaitQueue`.
3. **No namespace boundary around scheduler internals**, and **no host unit tests** for CBS lag arithmetic (`deadline_profile_test.cpp` tests static profile math only).

## Goals and non-goals

Goals (final form across 3 independent tickets):
- Keep `ours::task` minimal; move scheduler internals into `ours::task::sched`.
- Separate global stateless policy (`sched::Discipline`, Linux `sched_class` counterpart) from per-CPU plain run-queue data (`sched::RunQueues`, retiring `ISchedule` in Stage 3 while preserving `*_thread` method names).
- **Option A (Thread-only CBS PI):** `OwnedWaitQueue` aggregates static `InheritedProfile` only (no `m_dynamic_deadline`); CBS dynamic state lives exclusively on `Thread`. Zero `PiNode`, zero templates on `Scheduler`, zero `OwnedWaitQueue` overloads on `Scheduler`, zero `WaitQueueBase` mutation inside `Scheduler`.
- Cover pure CBS lag conservation arithmetic with host unit tests in `//kernel/kernel/task/tests`.

Non-goals:
- No changes to EEVDF virtual-time/lag math, `ChainLockTransaction`, `on_cpu` switch handoff, or the global lock-order DAG.
- No throttled-freeze CBS or hierarchical group/cgroup scheduling.
- No CBS lag conservation across an **unowned** wait-queue gap (`m_owner == nullptr` while waiters wait for an unknown future owner); a late owner inherits `DisciplineKind::Deadline`, summed `Utilization`, `min_deadline`, and the front waiter's urgent `finish_time`, starting from `lag = 0`.

## Design

### Roadmap (3 independent tickets)

| Stage | Ticket | Scope |
|---|---|---|
| **1** | `T-0142` | Introduce `ours::task::sched::Discipline` (PI policy) and `sched::DeadlineDiscipline` backed by host-testable `sched/deadline_cbs.hpp`; rename enum `ours::task::Discipline` → `DisciplineKind`; delete `OwnedWaitQueue::m_dynamic_deadline`, `Scheduler::Pi`, `scheduler_pi.cpp`, and all `OwnedWaitQueue` PI overloads on `Scheduler`; reorder `park_and_assign_owner_locked` and `wake_threads_locked` for direct `Thread -> Thread` CBS transfer; move `requeue_waiter_locked` back to `OwnedWaitQueue`. |
| **2** | follow-up | Move scheduler internals (`ISchedule`, `FairScheduler`, `DeadlineScheduler`, enqueue/dequeue options, `BalanceMode`, steal policy, `Scheduler::Impl`/`Local`) into `ours::task::sched` (verifying monitor/lldb DWARF symbols). |
| **3** | follow-up | Retire `ISchedule`; converge the 15 `*_thread`-consistent methods onto `sched::Discipline` taking per-CPU `RunQueues &`; delete 5 dead virtual methods (`on_thread_{init,dead,migrated}`, `on_cpu_{online,offline}`) and 5 dead option flags; remove `DeadlineScheduler::INSTANCES`; supersede `ischedule.md`. |

### Ownership, boundaries, and dependency DAG

| Component | Owns | Invariants | Explicitly refuses to know |
|---|---|---|---|
| `OwnedWaitQueue` | `m_owner`, `m_waiters`, `m_ipv`, `ChainLock` chain walks | `m_ipv == sum(waiters)`; waiter `QueueKey` updated after profile change; owner stays attached across direct waiter add/remove | `m_rqlock`, run queues, IPIs, CBS math, `ours::task::sched` |
| `Scheduler` (per-CPU root) | `m_rqlock`, `m_clock`, `on_cpu`, context switch, `Puller`, per-CPU run queues | `EffectiveProfile` mutated only under `m_pi_lock -> m_rqlock`; `Save`/`Restore` net `num_runnable == 0`; at most one `m_rqlock` held at a time | `Weight`, CBS arithmetic, concrete discipline classes, `WaitQueueBase` mutation |
| `sched::Discipline` (global) | Stateless per-discipline policy (`Normal` default no-op, `Deadline` CBS) | Global `const` singletons; O(1), lock-free, allocation-free execution under caller's `m_rqlock` | Spinlocks, `ChainLock`, IPIs, `OwnedWaitQueue` |
| `sched/deadline_cbs.hpp` | Pure `constexpr` CBS lag math over `DeadlineDynamicState` + `EffectiveProfile` | Lag conservation, `[-2C, C]` clamping, `0 < slice <= C`, `finish - start == D` | `Thread`, `Scheduler`, `OwnedWaitQueue` (host-testable) |

```text
OwnedWaitQueue ──► Scheduler (4 Thread-only non-template PI methods; m_rqlock + Save/Restore + IPI)
                        │
                        ▼
               ours::task::sched::Discipline (global const policy; update_thread_pi)
                   ├── default Discipline (Normal)
                   └── DeadlineDiscipline ──► sched/deadline_cbs.hpp (host-testable pure math)
```

### Stage 1 interfaces

- **Public `Scheduler` (`kernel/include/ours/task/scheduler.hpp`)** — zero templates, zero `OwnedWaitQueue` overloads, zero `PiNode`:
  - `thread_base_profile_changed(Thread &target)`
  - `upstream_thread_base_profile_changed(Thread const &upstream, Thread &target)`
  - `pi_edge_joined(Thread &target, Thread const *upstream = nullptr, SchedTime hint_finish = SchedTime::max())`
  - `pi_edge_split(Thread &target, Thread *upstream = nullptr)`
- **Private `sched::Discipline` (`kernel/kernel/task/sched/discipline.hpp`)**:
  - `Discipline::of(DisciplineKind) -> Discipline const &`
  - `constexpr auto charges_before_lending() const noexcept -> bool`
  - `virtual auto update_thread_pi(Thread &target, PiUpdate const &update) const -> void {}`
  - `for_each_affected(DisciplineKind old_kind, DisciplineKind new_kind, auto &&fn)`

### Critical ordering invariants in `OwnedWaitQueue`

1. **`park_and_assign_owner_locked`:** Drop old owner, then attach `new_owner` (`begin_propagate(*this, *new_owner, ADD)` while keeping `new_owner`'s chain locked) *before* parking `curr` and running `begin_propagate(*curr, *this, ADD)`. Contended `Mutex::acquire()` therefore propagates directly `curr -> owq -> new_owner` (`Thread -> Thread`), transferring `curr`'s exact CBS lag without a queue reservoir. Unlock `m_owner`'s chain after `curr` propagates (including when `park_thread_preamble_locked` returns non-`Ok`).
2. **`wake_threads_locked`:** Dequeue each woken waiter and run `begin_propagate(*thread, *this, REMOVE)` while `old_owner` is **still `m_owner` and locked** so `old_owner` charges its CPU and splits each woken waiter's exact burned CBS lag directly back to `thread`. Under `WakeOption::AssignOwner && !is_empty()`, hold the woken `new_owner`'s PI lock until `old_owner` drops and unlocks, then assign `new_owner` (carrying remaining waiters' `m_ipv` + front waiter `finish_time`), wake `new_owner`, and release its PI lock.
3. **Claiming a non-empty unowned queue:** `OwnedWaitQueue::earliest_deadline_finish()` reads `m_waiters.front()` in O(1) (EDF-sorted) and passes its `finish_time` as `hint_finish` to `Scheduler::pi_edge_joined`.

### States × operations

| Target state | `thread_base_profile_changed` | `upstream_thread_base_profile_changed` | `pi_edge_joined` | `pi_edge_split` |
|---|---|---|---|---|
| Running / Ready (`is_active`) | `with_thread_rq`: charge, `Save`, recompute, `for_each_affected(update_thread_pi)`, `switched_from` if kind changed, `Restore`, preempt + IPI | Same; sink scales lag, intermediate clamps `finish_time` | Pre-charge local `Current` if remote sink & `charges_before_lending()`; merge `(lag, finish)` or `hint_finish` | Charge sink; return proportional `up_lag` to `upstream` (if non-null) and keep `rem_lag` |
| Migrating | `with_thread_rq` spins until landed, then as Running/Ready | Same | Same | Same |
| Parked in `OwnedWaitQueue` (intermediate) | Recompute + update `finish_time`; `OwnedWaitQueue` re-keys wait queue | Clamp `finish_time`; `OwnedWaitQueue` re-keys | Clamp `finish_time`; `OwnedWaitQueue` re-keys | Clear `m_deadline` if demoted; `OwnedWaitQueue` re-keys |
| Parked in plain `WaitQueue` / Suspended / Initial (sink) | Recompute + CBS lag update; `OwnedWaitQueue` re-keys if in plain queue | Same | Same | Same |
| Dying (`disown_all_queues`) | N/A | N/A | Cannot happen (`set_owner` rejects leaving) | As Running, no reschedule (`!is_state_runnable()`) |
| Dead | Cannot happen | Cannot happen | Cannot happen | Cannot happen |

### Locking and interface encoding

Global lock order is unchanged: `ChainLockTransaction (m_pi_lock <-> WaitQueueBase::m_lock) -> Scheduler::m_rqlock -> TimerQueue::m_lock`.

| Rule | Who could break it | Held by | If not the compiler, why not |
|---|---|---|---|
| `Scheduler` never touches `OwnedWaitQueue` or `WaitQueueBase` | Scheduler code | Compiler: `friend class Scheduler` deleted; no wait-queue headers in `scheduler.cpp` | — |
| `Scheduler` contains no Deadline CBS math | `scheduler.cpp` | Compiler: CBS math lives only in `sched/deadline_cbs.hpp` + `sched/deadline_discipline.cpp` | — |
| `target.get_pi_lock()` held on PI calls | Callers | `TA_REQUIRES(target.get_pi_lock())` on all 4 `Scheduler` PI methods | — |
| `update_thread_pi` runs O(1), no locks, no IPIs | Discipline implementers | `const` global singleton + `sched::Discipline` contract comment & review | C++ cannot enforce lock/IPI absence statically |
| `OwnedWaitQueue` never names `ours::task::sched` | Wait-queue code | Private header under `kernel/kernel/task/sched/` + review | `gn check` disabled tree-wide (T-0013) |

## Alternatives considered

- **Option B (Keep unowned-queue `m_dynamic_deadline`, hide adapter inside `sched/`):** Preserves lag across an unowned queue gap, but retains 24 bytes per `OwnedWaitQueue`/`Mutex`/`RwLock`, pass-through `OwnedWaitQueue` overloads on `Scheduler`, and a 2-endpoint adapter type inside `sched/`. Rejected by user in favor of Option A.
- **Option C (`OwnedWaitQueue` calls `sched::Discipline` directly for queue nodes):** Breaks encapsulation of `ours::task::sched`. Rejected.
- **Keep `Scheduler::Pi` or free CBS functions called by root `Scheduler`:** Violates ADR-T1. Rejected.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Global policy layer in `ours::task::sched::Discipline` and retire `ISchedule` in Stage 3 | yes / keep per-CPU `ISchedule` | yes (3 staged tickets) | — | yes, 2027-01-02 |
| Unowned-queue CBS lag reservoir | Option A (Thread-only CBS, delete `m_dynamic_deadline`) / Option B (keep reservoir, hide adapter) / Option C (OWQ calls `sched`) | Option A (if unowned-gap lag conservation not required) | — | Option A, 2027-01-02 |
| Preserve `*_thread` method naming across `sched::Discipline` | keep `*_thread` / drop suffix | keep `*_thread` | — | keep `*_thread`, 2027-01-02 |
| Rename `ours::task::Discipline` enum → `DisciplineKind` (incl. 2 lines in `fair.cpp` + 1 comment in `fair.hpp`) | yes / keep colliding name | yes | — | yes (approved design doc), 2027-01-02 |

## Testing and verification

- **Host unit tests (`//kernel/kernel/task/tests:deadline_profile`):** Add CBS lag conservation, clamping, demotion, intermediate finish clamping, join merge, and 128-bit split conservation tests against `kernel/kernel/task/sched/deadline_cbs.hpp`.
- **Tool tests (`tools/ours/tests/`):** Verify monitor DWARF `DisciplineKind` enum lookup and consistency tests.
- **Kernel verification (`./ours commit --base develop`):** `clang-format`, `clang-tidy`, API doc checks, host tests, dual-image (`dbg` + `rel`) QEMU boots, scoped `ktest` suites (`DeadlinePi`, `DeadlinePiStress`, `DeadlineSched`, `DeadlineBalance`, `PiChain`, `PiPropagate`, `OverrideStress`, `MutexPi`, `RwLockPi`, `FairProfile`, `FairDebt`), and LLDB debugger check.

## Open questions

- Stage 2: Verify whether moving `FairScheduler` / `DeadlineScheduler` into `ours::task::sched` affects monitor/lldb DWARF type lookups.
- Stage 3: Finalize `sched::RunQueues` layout and `FairScheduler` split with user sign-off.
