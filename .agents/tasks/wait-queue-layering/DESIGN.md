# wait-queue-layering: decouple WaitQueueCore, OwnedWaitQueue, and PiGraph

**Date**: 2027-01-02
**Status**: Implemented

## Problem

Auditing `WaitQueueBase <- {WaitQueue, OwnedWaitQueue}` and `WaiterState` with `codebase-design` and `kernel-design` exposes five structural issues:

1. **Downward dependency inversion (`WaitQueueBase -> OwnedWaitQueue`):** `wait_queue.cpp` directly `#include <ours/task/owned_wait_queue.hpp>`, downcasts through `Type` + `as_owned()`, and calls `OwnedWaitQueue::lock_pi_chain_common` / `begin_propagate` / `unlock_pi_chain_common` even for plain `WaitQueue`s.
2. **Overloaded `OwnedWaitQueue`:** one class owns both a single queue's instance state (`m_owner`, `m_ipv`, `m_effective`, `m_dynamic_deadline`) and the whole-graph PI chain engine (`lock_pi_chain_common`, `begin_propagate`, `override_thread_base_profile`, `disown_all_queues`), creating a dense mutual `friend` web across `Thread`, `WaitQueueBase`, `OwnedWaitQueue`, and `Scheduler`.
3. **Shallow `OwnedWaitQueue` seam for `Mutex` and `RwLock`:** unlike `WaitQueue` (where `Event`/`Semaphore` pass `ParkCheck`/`NotifyStep` and never see transactions), `Mutex` and `RwLock` each duplicate `ChainLockTransaction::until_done` / `OwnedWaitQueue::park`, `PI -> queue` lock acquisition order, manual `queue_lock.release()` on every early return (because `park_and_assign_owner_locked()` implicitly releases caller-held `queue_lock`), manual `Transaction::finalize()`, and internal `Thread::UnparkList` template arguments. `Mutex::take_free_locked()` also drops and re-acquires `curr`'s PI lock unnecessarily.
4. **Conflated `WaiterState`:** mixes three layers (timer-only `sleep_etc`, generic queue node, `OwnedWaitQueue`/`RwLock` `WaitMode`) and overloads `unsleep()` for both sleep wakes and queue wakes.
5. **Friend-test backdoors:** `OwnedWaitQueueTestAccess` reaches into `OwnedWaitQueue`'s private graph helpers because the graph seam is not a first-class internal module.

## Goals and non-goals

Goals:
- Enforce strict downward layering: `WaitQueueBase` (core storage/tree/lock) -> `{WaitQueue, OwnedWaitQueue}` -> `PiGraph` (cross-node chain locking, propagation, unpark, profile override, disown). Zero `#include <ours/task/owned_wait_queue.hpp>` in `wait_queue.cpp`.
- Deepen `OwnedWaitQueue` with `park_with()` and `wake_with()` so `Mutex` and `RwLock` never touch `ChainLockTransaction`, `ChainGuard`, `Transaction::finalize()`, or `Thread::UnparkList`.
- Make `WaiterState` state transitions explicit (`WaitKind`), split `wake_from_sleep()` vs `wake_from_queue()`, and replace `RwLock`-specific `WaitMode` in `task` with an opaque `u8` tag while preserving `WaiterState::m_waitqueue` for DWARF monitor/lldb compatibility.
- Keep ADR-T2 lock order (`PI -> queue -> downstream`, `Waiting::Never` for old-owner replacement), IRQ safety, zero heap allocation, and `~Mutex()` / `~RwLock()` teardown safety intact.

Non-goals:
- No changes to `FairScheduler` (`fair.cpp`/`fair.hpp`, Hands Off) or `DeadlineScheduler` math.
- No changes to `ChainLock` / `ChainLockTransaction` primitives or `on_cpu` switch hand-off.
- Keep `INotifyRequeueHook` scaffolding (`on_notify`, `on_requeue`) intact for future requeue support.

## Design

### Layering and ownership

- **`WaiterState`** (`ours/task/wait_queue.hpp`): owns `WaitKind` (`Idle`, `Sleeping`, `QueuedPlain`, `QueuedOwned`), `m_waitqueue` (preserved exact name for `tools/ours/monitor/runtime.py` and `lldb_ours.py`), `m_queue_key`, `m_managed_hook`, `m_blocked_status`, `m_interruptible`, `m_has_pi_edge`, `m_pi_profile`, and opaque `u8 m_tag`. Provides `prepare_sleep()` / `wake_from_sleep()` and `wake_from_queue()`.
- **`WaitQueueBase`** (`ours/task/wait_queue.hpp`, `wait_queue.cpp`): owns `m_canary`, `Type const m_type`, `m_waiters`, `m_lock` (`ChainLock`), `m_next_seq`. Provides ordered tree operations, `requeue_waiter_locked()`, `park()`, `park_queued()`, and `park_thread_preamble_locked()`. Never includes or names `OwnedWaitQueue`.
- **`WaitQueue`** (`ours/task/wait_queue.hpp`, `wait_queue.cpp`): plain queue (`Type::Plain`) for `Event`, `Semaphore`, `RcuCoordinator`. Deep `park_thread(..., ParkCheck)` and `notify_*_with(..., NotifyStep)` interface unchanged.
- **`OwnedWaitQueue`** (`ours/task/owned_wait_queue.hpp`, `owned_wait_queue.cpp`): owned queue (`Type::Owned`) holding `m_owner`, `m_ipv`, `m_effective`, `m_dynamic_deadline`, `m_managed_hook`. Exposes deep transaction operations:
  - `park_with(Thread *curr, Deadline, Interruptible, DecideFn, OnBackoffFn)` with `ParkDecision::{Done, ClaimEmptyQueue, Park}` — owns `ChainGuard`s for `curr->get_pi_lock()` and `m_lock`, runs `Transaction::finalize()` internally, handles `ClaimEmptyQueue` without dropping+reacquiring `curr`'s PI lock, and commits via RAII.
  - `wake_with(PlanFn, CommitFn, OnBackoffFn)` — owns `ChainLockTransaction` and `ChainGuard` on `m_lock`, locks owner+waiters internally without exposing `Thread::UnparkList`, runs `Transaction::finalize()`, invokes `CommitFn(WakeBatchView)` to publish caller atomic state and choose `WakeOption`, wakes threads, drops `m_lock` last (preserving `~Mutex()` / `~RwLock()` UAF safety), and returns `WakeResult{count, woken_onto_cpu}`.
  - Standalone `assign_owner()`, `park_and_assign_owner()`, and `wake_threads()` compose directly over the same core.
- **`PiGraph`** (`ours/task/pi_graph.hpp`, `owned_wait_queue.cpp` / `pi_graph.cpp`): Layer 3 engine depending downward on `Thread`, `WaitQueueBase`, and `OwnedWaitQueue`. Owns `lock_chain()`, `unlock_chain()`, `propagate_edge_add()`, `propagate_edge_remove()`, `override_thread_base_profile()`, `disown_all_queues()`, and `try_unpark_waiter()` (called by `Thread::suspend_or_kill()` and `WaitQueueBase::handle_timeout()`).

### Locking and reclamation

Follows ADR-T2 and `contexts-and-locking.md`:
- `Thread::m_pi_lock` -> `WaitQueueBase::m_lock` -> downstream PI chain (`Waiting::Never` on old-owner chain).
- All wait-queue lock holders use `IrqSave` / `IrqSaveAndPreemptDisable` (timer callback `handle_timeout` runs in hard IRQ context with `NoIrqSave`).
- No `ChainLockTransaction` crosses `Scheduler::park_thread()`.
- `wake_with()` releases `m_lock` as the last action touching `this`, preserving `~Mutex()` / `~RwLock()` teardown safety.

### Rule enforcement table

| Rule | Who could break it | Held by | If not the compiler, why not |
|---|---|---|---|
| `Mutex`/`RwLock` cannot miss `Transaction::finalize()` or leak `queue_lock` | `kernel/sync` callers | Compiler + RAII (`park_with`/`wake_with` own `ChainGuard` and `finalize()`) | — |
| `Mutex`/`RwLock` cannot invert `PI -> queue` lock order | `kernel/sync` callers | Compiler (bare lock acquisition hidden inside `OwnedWaitQueue`) | — |
| Thread cannot be both `Sleeping` and queued | `Thread` / `WaitQueue` | Compiler (`WaitKind` single enum) | `std::variant` avoided to keep intrusive hook offset and DWARF `m_waitqueue` layout intact |
| `WaitQueueBase` cannot depend on `OwnedWaitQueue` | Future edits | Compiler (`wait_queue.cpp` does not include `owned_wait_queue.hpp`) | — |
| `RwLock` policy does not leak into `task` | `task` headers | Compiler (`u8 m_tag` opaque cookie in `WaiterState`) | — |
| Wake never touches `this` after dropping `queue_lock` | `OwnedWaitQueue::wake_with` | Lexical scope order (`queue_guard` drops last, stack `WakeResult` returned) | C++ cannot forbid member access after a local guard destructs |

## Alternatives considered

- **Option B (Conservative deepening only):** Add `park_with`/`wake_with` and break the `#include` cycle without extracting `PiGraph`. Rejected because `OwnedWaitQueue` remains overloaded with global graph algorithms (`override_thread_base_profile`, `disown_all_queues`) and `OwnedWaitQueueTestAccess` remains coupled to `OwnedWaitQueue` internals.
- **Option C (Drop `WaitQueueBase` inheritance; use `SpinLock` for plain `WaitQueue`):** Removes `ChainLockTransaction` from plain queues, but mixes non-yielding `SpinLock` leaves with `ChainLock` chain walks, weakening the uniform transaction invariant for negligible fast-path gain (both are a single atomic CAS uncontended).

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Layering architecture | Option A (3-layer + deep API) / Option B (conservative) / Option C (split SpinLock) | Option A | Skipped by user | Option A, 2027-01-02 |
| Implementation slicing | 3 slices (deep API -> WaiterState -> PiGraph) | 3 verified slices | — | 3 slices, 2027-01-02 |

## Testing and verification

- Existing `ktest` suites (`Mutex.*`, `RwLock*`, `PiChain.*`, `DeadlinePi.*`, `WaitQueue.*`, `Sleep.*`, `Event.*`, `Semaphore.*`) plus all host tests and both `dbg` + `rel` QEMU boots via `./ours commit` per slice and `./ours commit --base develop` before landing.
- Monitor/lldb DWARF tests (`tools/ours/tests/test_monitor*.py`) verified against `WaiterState::m_waitqueue`.

## Open questions

None.
