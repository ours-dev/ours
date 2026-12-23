# pi-interface: the entries through which a changed profile reaches the scheduler

**Date**: 2026-12-17 (the wait-queue key, 2026-12-18)
**Status**: Accepted

## Problem

Priority inheritance writes a thread's profile in two places, and a written profile has to reach the scheduler: the thread must be placed again where its new weight puts it. Today there are two paths for that, and neither is whole.

- `Scheduler::on_thread_profile_changed()` (`kernel/kernel/task/scheduler_pi.cpp`), written alongside the skeleton, is the one that runs. `OwnedWaitQueue::complete_propagate()` calls it for every thread an inherited weight reaches, and `OwnedWaitQueue::override_thread_base_profile()` calls it after writing a base profile. It handles a thread that is Ready or Running. A thread that is parked just has its profile recomputed.
- `Scheduler::Pi::common()` (same file), the skeleton modelled on Zircon's `Scheduler::Pi::Common()`, is called by nobody. It has the three cases Zircon has (queued, running, not on a CPU), and known defects: its "not on a CPU" arm is taken for no thread, because `curr_cpu()` is never invalid (`docs/repairs/260910/task-sched.md`); it takes a wait queue's lock that the caller already holds (`docs/repairs/261023/kernel-task.md` item 2); a running thread is put back with its old weight (item 17 of `docs/repairs/261103/kernel-task-sched.md`, case (d)), and a thread in the window of a move between CPUs is dequeued from a queue it is not in (item 26 there).

A parked waiter whose weight changes is not re-placed in its wait queue, and its place is a key that does not follow the weight: the virtual deadline the thread had when it was last enqueued in a run queue (`WaitQueueBase::enqueue_waiter_locked()` snapshots `virtual_deadline()`), which a weight alone does not change, and which is Fair's own number and means nothing to another discipline (`docs/changes/261216/kernel-sync.md`, "a waiter whose weight changes is not moved in the queue"). The wait-queue key in Design replaces it. And a second function that does what the skeleton is for is a parallel implementation of the layer below, which `kernel-design` rules out: a defect in a layer is fixed there or reported, not routed around.

## Goals and non-goals

Goals:
- The four entries Zircon has between the PI chain and the scheduler, on `Scheduler`, each ending in one shared `Scheduler::Pi::common()`: a thread's own base profile changed, the base profile of an upstream thread changed, a node joined a PI graph, a node split from it.
- `Pi::common()` handles every state a target can be in, and the contract says which locks it needs.
- A parked waiter's place in its wait queue follows its weight, whichever discipline the thread is of.
- `Scheduler::on_thread_profile_changed()` is gone: its handling moves into `Pi::common()`.

Non-goals:
- The PI chain itself: the walk, the locks it takes, how a weight travels (`OwnedWaitQueue::begin_propagate()` and `complete_propagate()`). Unchanged, except that it calls the entries.
- Deadline profiles. Only a weight is inherited today, and `Deadline` has no schedule. The entries keep Zircon's callback (`update_dynamic_params`) and its place per entry for the day a discipline has dynamic parameters to carry.
- Fair's own placement (`docs/repairs/261216/kernel-task-sched.md` items 3 and 4), which is `fair.cpp`'s and the user's.

## Design

**Objects**
- The target: the node a change arrives at, a thread or an owned wait queue. A thread's scheduling context (`SchedulerState`) holds the base profile, the inherited profile and the effective profile computed from them (`recompute_profile()`), and is guarded by the thread's PI lock. A queue has no base profile: its weight is the sum of its waiters' (`m_ipv`), under its own lock.
- The upstream: the node the propagation started from, the same for every node it reaches (the thread that parked or woke, the queue whose owner changed, the thread whose base profile was replaced), as in Zircon's `FinishPropagate()`.
- A run queue: one CPU's, under its lock, holding the threads that are Ready there. A discipline places a thread in it by weight and answers `profile_changed_preempt()`.
- A wait queue: holds parked waiters in the order of the key each was queued by. Under its lock.
- The writers: `complete_propagate()` writes `inherited` (and a queue's `m_ipv`), `override_thread_base_profile()` writes `base`. Neither computes the effective profile, nor touches a run queue or a wait queue's order.

**Interface.** Public statics of `Scheduler` (`scheduler.hpp`), defined and explicitly instantiated for a thread and an owned wait queue as target in `scheduler_pi.cpp`, with the names and the split of Zircon's (`zircon/kernel/include/kernel/scheduler.h`):

```cpp
/// |thread|'s own base profile was replaced (Thread::override_base_profile()).
static auto thread_base_profile_changed(Thread &thread) -> void;

/// The base profile of |upstream|, a thread whose weight |target| inherits, was replaced.
template <typename Target>
static auto upstream_thread_base_profile_changed(Thread const &upstream, Target &target) -> void;

/// |upstream| began to lend its weight to |target|: an edge was added.
template <typename Upstream, typename Target>
static auto join_node_to_pi_graph(Upstream const &upstream, Target &target) -> void;

/// |upstream| stopped lending its weight to |target|: an edge was removed.
template <typename Upstream, typename Target>
static auto split_node_from_pi_graph(Upstream &upstream, Target &target) -> void;
```

Each calls the one private body, as in Zircon:

```cpp
/// Scheduler::Pi, scheduler_pi.cpp. |update_dynamic_params| is called with the old and the new
/// effective profile once the new one is known, for what a discipline derives from a profile.
template <typename Upstream, typename Target, typename UpdateDynamicParams>
static auto common(Upstream &upstream, Target &target, UpdateDynamicParams update_dynamic_params) -> void;
```

`Discipline::profile_changed_preempt()` exists already, and `OwnedWaitQueue::effective_profile()` is new: what a queue weighs to its owner, for the callback of the queue-target overload.

**Which entry, from where.** `complete_propagate()` and `override_thread_base_profile()` are where Zircon's `Propagate()` overloads and `SetThreadBaseProfileAndPropagate()` are. The operation tag `complete_propagate()` already has chooses the entry, and it is called once for each thread the walk writes, with the node the propagation started from as the upstream. A queue it writes gets no call: Zircon calls the entry for a queue only when the deadline pressure in it changed, and a weight never is one. The overload for a queue as target is built the way Zircon's is (it computes the queue's effective profile for the callback) and has no caller for a weight.

| Caller | Writes | Calls |
|---|---|---|
| `override_thread_base_profile()` | the thread's `base` | `thread_base_profile_changed(thread)` |
| `complete_propagate()`, `ADD_SINGLE_EDGE_OP` | the owner thread's `inherited`, up | `join_node_to_pi_graph(upstream, thread)` |
| `complete_propagate()`, `REMOVE_SINGLE_EDGE_OP` | the owner thread's `inherited`, down | `split_node_from_pi_graph(upstream, thread)` |
| `complete_propagate()`, `BASE_PROFILE_OVERRIDED_OP` | the owner thread's `inherited`, by the new weight less the old | `upstream_thread_base_profile_changed(upstream, thread)` |

**What the four are for.** For a weight alone they end in the same `Pi::common()`, and the callback is empty. They are four because what comes after the shared part can differ by cause, which is why Zircon has them: a deadline thread's dynamic parameters are adjusted differently by a join and by a split, and the penalty rules for a thread's own base change and for an upstream's can differ (`scheduler.h`, "two different methods"). Each is the place for its own rule; none has one today. Zircon's `ForceInheritance` argument and the `old_target_ep` of a split are deadline's (a fair node never needs them) and are left out.

**Contract of the four, through `Pi::common()`**

| | |
|---|---|
| Before | the target's lock is held: a thread's PI lock, with interrupts and preemption off, and if the thread is parked, its wait queue's lock too; a queue's own lock. The written input (`base` or `inherited`) is in place. No run queue lock is held. |
| After | the effective profile is current, `effective = f(base, inherited)`, so a caller reads the new weight from it; a thread stands where that weight puts it; a reschedule the discipline asked for is requested, and paid when preemption is on again. |
| Takes | the run queue lock of the thread's CPU, inside the PI lock and the wait queue's (the order is PI, then wait queue, then run queue). |
| Never | takes the PI lock or a wait queue's lock: they are the caller's. Waits for a lock another CPU holds while it holds the run queue lock. |

**The states of a target, in `Pi::common()`**

| Target | What it does |
|---|---|
| Thread, Ready or Running | on its CPU, under that CPU's run queue lock: take it out (`Save`), recompute, put it back (`Restore`), ask the discipline. A thread moving between CPUs is waited for outside the lock. A thread a reschedule has picked and taken out of the queue (waiting for this lock) is only recomputed: that reschedule puts it back. |
| Thread, parked | recompute, then `requeue_waiter_locked()`: out of the wait queue, new key from the stored arrival time and the new weight, back in; the arrival number is kept. |
| Thread, neither (new, asleep, suspended) | recompute. Its weight is read when it is enqueued. |
| Owned wait queue | nothing to place: its weight is written by the caller. The callback is called with its old and new effective profile. |

Which of the thread states it is comes from the thread's state (`Thread::state()`), not from `curr_cpu()`, which is never invalid and so tells nothing.

**Example.** A high thread H parks on a `Mutex` that a low thread O, Running on CPU 1, holds.
1. H's park adds H's weight to the queue Q (`begin_propagate(H, Q)`). `complete_propagate()` writes `Q.m_ipv += w(H)`. Q is not scheduled: no call.
2. It moves on to Q's owner and writes `O.inherited += w(H)`, then calls `join_node_to_pi_graph(H, O)`, which calls `Pi::common(H, O, ...)`. O is Running on CPU 1: under CPU 1's run queue lock O is taken out with `Save`, its weight recomputed, O put back with `Restore`, and the discipline asked. Round-robin says no, and Fair has no answer yet.
3. `complete_propagate()` reads O's new effective weight to see what O passes on if it waits somewhere itself.

For an O that is parked in a plain queue W, step 2 recomputes and calls `W.requeue_waiter_locked(O)`, so O's place in W follows the weight it now has.

**`override_thread_base_profile()` and a parked thread.** It takes the PI chain only for a thread that has added its weight to an owned queue, so for a thread parked in a plain queue the wait queue's lock is not held. `Pi::common()` needs it, so the chain is taken for any parked thread, a plain queue's too (the walk ends there), as Zircon's `SetThreadBaseProfileAndPropagate()` does.

**The wait-queue key.** A waiter's place is its key, smallest first, and the key is in a unit every discipline shares, so that no discipline implements it:

```text
key = (finish, seq)
finish = arrived + to_virtual_time(P, effective weight)
```

- `arrived` is the time the thread parked, stored in its `WaiterState` in place of the virtual deadline the queue copied from Fair. `to_virtual_time()` is `scheduler_common.hpp`'s (real time divided by weight, anchored at `MID_WEIGHT`), the same helper Fair places a thread with. `P` is the scheduling period, the unit the disciplines' slices are built from. `seq` breaks a tie by arrival order, as now.
- Equal weights give arrival order: `finish` grows with `arrived`. A heavier waiter's key moves earlier, by `P` less than the weight ratio's share, and the move is bounded: the heaviest and the lightest thread are about 21 times above and below `MID_WEIGHT`, so a waiter can be overtaken by later arrivals for at most about 21 `P` (1.3 s for a `P` of 64 ms), where a strict order by weight can starve it for good.
- A change of weight while parked recomputes `finish` from the stored `arrived` and the new weight: `requeue_waiter_locked()`, called by `Pi::common()` for a parked target, under the queue's lock. Nothing of Fair's is read.
- A discipline whose order differs gets an optional `Schedule` method with a default answer, the way `profile_changed_preempt()` has: round-robin for arrival order alone, a deadline discipline for its absolute deadline, ranked before Normal by its `Discipline`. No discipline needs it yet, so it is not built; `rank` and the method come with the second discipline.


**Counterparts**
- Zircon `Scheduler::ThreadBaseProfileChanged()`, `UpstreamThreadBaseProfileChanged()`, `JoinNodeToPiGraph()`, `SplitNodeFromPiGraph()` and `Scheduler::Pi::Common()` (`zircon/kernel/kernel/scheduler_pi.cc`; entries declared in `zircon/kernel/include/kernel/scheduler.h`), called from the `Propagate()` overloads of `zircon/kernel/kernel/owned_wait_queue.cc` and from `OwnedWaitQueue::SetThreadBaseProfileAndPropagate()`.
- Zircon `WaitQueueBase::UpdateBlockedThreadEffectiveProfile()` (`zircon/kernel/kernel/wait.cc`), called with the queue's lock asserted held: `requeue_waiter_locked()`.
- Linux `rt_mutex_setprio()` (`kernel/sched/core.c`): the same operation for a base profile changed by inheritance, with `DEQUEUE_SAVE | DEQUEUE_MOVE`.

## Alternatives considered

- **One entry, `Pi::common()` alone.** Proposed first: with a weight, the four have one body, and a cause tag could be added when a discipline needs it. Set aside by the user for Zircon's four (2026-12-17): the split is where a rule by cause goes, and the chain's operation tag already says which.
- **Keep `on_thread_profile_changed()` and make `Pi::common()` call it.** Two layers for one operation, and the skeleton keeps its defects behind a wrapper that hides them.
- **The scheduler reads the inherited weight itself** (a callback to the PI chain). The scheduler would reach into the PI chain's locks. The chain writes the inputs and the scheduler recomputes from them; neither takes the other's lock.
- **Fix `Pi::common()` in place and keep the other function for the running case.** The cases a profile change has are the states of a target, and two functions for them are the parallel implementation this design removes.
- **A key from the weight alone, strictly (Linux's order for real-time tasks).** No discipline code and no time stored, but a low-weight waiter can be starved by heavier ones arriving, and a wait queue then orders by a number the scheduler of a round-robin build does not read.
- **A key recomputed from Fair's virtual deadline (Zircon's architecture with the fair arm filled in).** Fair-shaped: every discipline would implement it, and it reads `fair.cpp`'s formula, which the user owns.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| How many entries | one `Pi::common()`, or Zircon's four | Zircon's four | None: paused | Zircon's four, 2026-12-17 |
| The parked case | re-place the waiter in its queue from `common()`, or only recompute | re-place it | None: paused | Re-place it, with the key above (arrival time and the weight, in `to_virtual_time()`), 2026-12-18 |
| Who computes the effective profile | `common()` recomputes from the written inputs, or each writer does | `common()`, as Zircon's `Common()` does; the writers write `base` and `inherited` only | None: paused | `common()`, 2026-12-17 |
| `override_thread_base_profile()` for a thread parked in a plain queue | take the chain for any parked thread, or lock the plain queue alone | the chain for any parked thread, as Zircon | None: paused | Needed now that the waiter is re-placed |
| `P`, the nominal service time in the key | the scheduling period, or a per-queue constant | the scheduling period, to be checked against a measurement | None: paused | The scheduling period, 2026-12-18 |
| The key under round-robin | the same key, or arrival order alone | the same: a thread that holds what others wait for gets it sooner whatever the scheduler reads | None: paused | The same key, 2026-12-18 |
| The owned-wait-queue target | Zircon's overload, which computes the queue's effective profile for the callback, or leave the overload empty | Zircon's | None: paused | Zircon's overload, 2026-12-17 |

## Testing and verification

- The existing suites keep passing: `PiPropagate`, `PiResched`, `PiWake`, `MutexPi`, `PiChain`, `PiPark`, `OverrideStress`, `RrPlace`, and `boot_check` on both images. The change moves a function behind four names and is meant to leave them as they are.
- A mutation: `join_node_to_pi_graph()` returning at once makes `PiPropagate.AddedAndRemovedEdgesCarryTheWeightDownTheChain`, `AnOverriddenBaseWeightIsCarriedOn` and `AWeightGoesRoundALoopOnce` fail.
- A test for the key, once under each discipline: two waiters parked in a queue, the later one first by arrival and then given a heavier weight (a base profile override, and an inherited weight arriving through a mutex it owns); the queue wakes the heavier one first. A thread of equal weight keeps arrival order. The same without the change fails, and a plain queue is covered as well as an owned one.
- Done (`kernel/tests/wait_queue_key_test.cpp`, `WaitKey.*`): arrival order for equal weights; a base profile override and an inherited weight moving a parked waiter ahead; a heavier waiter that parks 200 ms later not passing the first. Each of the last three fails on a mutation (no re-key; a strict order by weight).
- Not done: a bench, `inversion.bench` with a case in which the high thread waits for a lock whose holder is parked behind k waiters, in a queue with critical sections of c each; the expected gain is k times c, and the figure the key is checked against.
- `inversion.bench` is not re-measured: no behaviour of a Ready or Running thread changes, and the Running case is the one `on_thread_profile_changed()` had.

## Open questions

- What mature kernels do with a parked waiter's key (2026-12-18). Linux `rt_mutex` (`kernel/locking/rtmutex.c`) orders waiters by the task's live priority and deadline (`rt_waiter_node_less()`, `__waiter_prio()`: every non-real-time task has `DEFAULT_PRIO`, so nice is ignored and they are FIFO) and re-keys on a change (`rt_mutex_adjust_prio_chain()`: `rt_mutex_dequeue()`, `waiter_update_prio()`, `rt_mutex_enqueue()`); the chain ends where the owner is not blocked on an `rt_mutex`, and an ordinary wait queue is FIFO with no inheritance. FreeBSD's turnstile queue is sorted by thread priority and `turnstile_adjust()` re-sorts a blocked thread when its priority changes (from the commit log; the function body was not read). Zircon's key is the thread's `finish_time` copied at `WaitQueueCollection::Insert()`; `UpdateBlockedThreadEffectiveProfile()` removes, recomputes and inserts, but for a fair thread `SetFair()` changes the weight only and `finish_time_` is set when the thread is queued to run (`Scheduler::Insert()`), so for fair weights Zircon's re-key puts the waiter back where it was, as here; only a deadline thread's callbacks move the time.
- Whether `Profile` needs Zircon's dirty flags (`BaseDirty`, `InheritedDirty`, `Clean`), which each entry asserts on entry. Here the effective profile is recomputed from both inputs at every change, so a flag would only be an assertion that the right input was written. Left out for now.
- How a node written twice in a loop (`cycle_at`) reaches the entries: it is written once, so it is called once.
- Whether the queue lock is held by every caller that reaches the entries for a parked thread: by `complete_propagate()` it is (the chain locks it); by `override_thread_base_profile()` for a thread parked in a plain queue it is not, which does not matter while only a recompute is done.
