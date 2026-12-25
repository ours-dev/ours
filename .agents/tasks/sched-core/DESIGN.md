# sched-core: one owner for a thread's placement, one commit path, a discipline that only orders

**Date**: 2026-12-22
**Status**: Proposed

## Problem

A scheduler answers one question: which runnable thread does each CPU run, and until when. That needs three things kept apart: the facts (where each thread is), the policy (in what order), and the events that change the facts (wake, block, preempt, move, reweight). The review below is against that. Paths are under `kernel/`. Findings are from reading the code, not from a run.

| # | Finding | Evidence | What it costs today |
|---|---|---|---|
| F1 | Where a thread is, is recorded six times, with no owner: `Thread::State`, `RunQueueState::m_queue_state`, `::m_transient_state`, `SchedulerState::m_curr_cpu`, `RunQueue::m_curr_thread`, the discipline's own membership | `scheduler_state.hpp:109-189`; `scheduler_pi.cpp:92-136` tells four cases apart by combining them; `rr.cpp:73,97` special-cases "is current" | Repair items 17, 25, 26. `Rescheduling` is never cleared, `DequeueDelayed` has no setter, CPU 0 doubles as "no CPU" |
| F2 | No single way to act on another CPU's run queue: each path invents "lock, then check" | `with_target_scheduler` tests Active; `Pi::common` tests CPU and Migrating; `steal_work_from` tests Active and count; `do_unpark_thread` tests nothing; `set_cpu_affinity` takes no lock | Item 38 (a wake can land on an offline CPU). `migrate_thread()` is empty (`scheduler.cpp:470`), so a running or queued thread is not moved by a new affinity, and `Thread::Current::migrate_to()` does not migrate |
| F3 | A reschedule does not say why. The pick runs without the running thread as a right of way, and every reschedule does `put_prev` and `set_next` | `scheduler.cpp:556-566`; preemption is decided in five places: unpark (asks the discipline, drops the answer, always sends an IPI, `:1011`, `:314`), PI (asks), offline drain and steal (always), yield (the discipline marks) | Extra IPIs on every wake. Under round-robin every reschedule is a rotation, so `profile_changed_preempt` must answer no |
| F4 | The next thread's PI lock is held across the context switch | `pick_and_lock_next_thread` (dequeue, drop, spin, retake, `:568-663`), `complete_context_switch`, `trampoline_handoff`; the chain walk has a rule about "a thread a CPU is switching to" (`kernel-design`, task.md) | Every preemption takes a PI lock. The lock's job here is only "nobody runs or frees this thread until its stack is free" |
| F5 | Running time is charged wherever someone remembers to | `update_clock` in enqueue, dequeue, reschedule, yield and PI; a `SkipClock` flag on every path; a `ReqSkip/ActSkip/Updated` state machine (`sched_clock.hpp`) | Ordering rules in comments instead of in structure; a skipped update shortens a slice (`sched_clock.cpp`) |
| F6 | Inheritance carries a weight only, and the discipline comes from the base profile | `scheduler_profiles.hpp:53,68-71` | A future Deadline waiter cannot boost a Normal lock owner |
| F7 | `Scheduler` does switching, placement, PI re-placement, balancing and the offline drain in one class; the discipline interface has 19 entries | `scheduler.cpp` (1508 lines); `UpdateThread`, `OverrideThreadBaseProfile`, `MigrateThread`, `OnThreadTick` (required) and `OnThreadDead` have no caller | A change to one concern reads all of them |

Kept as it is, because it follows from the same principles: a lock per CPU and no global lock; pull-based stealing over domain tiers; no tick, a deadline slot in the timer queue; the `ustl::Dyn` seam; generated weights; the ChainLock walk; inherited weight as a sum; the idle thread outside the queues.

## Goals and non-goals

Goals: F1-F5 and F7 removed by structure, not by more checks; F6 given a place to land.

Non-goals: no change to Fair's algorithm; no Deadline discipline; no new balancing policy; no speed claim without a measurement.

## Design

### Invariants

| | Invariant | Owner |
|---|---|---|
| I1 | A thread's placement is one value with one writer at a time | the table below |
| I2 | Only the core changes placement; a discipline only orders what it is given | core |
| I3 | A run queue transaction is: lock, charge the running thread, change, decide preemption once, unlock, notify | core |
| I4 | A thread's stack is used by at most one CPU | `on_cpu` |

### Objects

| Object | Owns | Never does |
|---|---|---|
| `Thread` | why it is off a run queue (`Initial`, `Parked`, `Sleeping`, `Suspend`, `Dead`), affinity, profile | say Ready or Running by itself: that is read from the placement |
| `Placement` (in `SchedulerState`) | `state` (`OffQueue`, `Queued`, `Running`, `Migrating`), `cpu` (atomic: read unlocked as a hint, checked again under the lock) | |
| `RunQueue` | the lock, the running thread, the clock, one queue per discipline, load | call another run queue |
| Discipline | the order of queued threads, its per-thread data, the running thread's horizon | read or write placement, send an IPI |
| Balancer | which CPU a thread should be on; idle and overloaded masks | touch a queue except through the core's move |

| `state` | Who may write it |
|---|---|
| `OffQueue` | holder of the PI lock |
| `Queued`, `Running` | holder of that CPU's run queue lock |
| `Migrating` | the mover, who set it. Others wait, or leave the change for it to see |

Linux counterparts: `p->on_rq`, `p->on_cpu`, `task_rq_lock()`, `p->pi_lock` (`kernel/sched/core.c`).

### One way in

```cpp
auto with_thread_rq(Thread &, f);                // caller holds the PI lock; waits out Migrating; rechecks cpu
auto with_target_rq(Thread *, CpuNum first, f);  // locks |first|, rechecks Active and affinity, selects again
```

From S3 on, `f` takes a `RunQueueGuard &` (S1 passes the `Scheduler`). The guard is a transaction: it charges the running thread when it takes the lock, collects "wants a reschedule", and sends it after the unlock. Wake, move, reweight, block, yield and pick are its only users. There is no `SkipClock`, because there is one charge per transaction.

The charge can use the `update_thread` entry that is already declared and uncalled: it advances the mark, so a discipline's own later `charge_current()` returns zero.

### One preemption decision

`preempt_if_needed(rq, thread, reason)`: idle CPU: yes. Higher discipline: yes. Same discipline: ask `evaluate_preempt(curr, thread, reason)`. Lower: no. Wake, move-in and reweight call it; none sends a request on its own.

The pick is given the running thread as a candidate, and `put_prev`/`set_next` run only when the answer differs. A discipline keeps the running thread until its horizon passes, it yields, or `evaluate_preempt` said so.

### Switching without a PI lock

```text
CPU A (switch prev -> next)              CPU B (wakes or takes prev)
  rq lock
  prev->state = OffQueue or Queued
  next->state = Running; next->on_cpu = 1
  unlock
  switch stacks                           PI lock, sees OffQueue
  [as next] prev->on_cpu = 0 (release)    wait while prev->on_cpu (acquire)
                                          insert on its CPU
```

An involuntary preemption takes the run queue lock alone. A block holds the PI lock across "why" and `state = OffQueue`, then lets it go before the switch. A steal of a `Queued` thread with `on_cpu` set skips it. Reaping waits for `on_cpu == 0`. `pick_and_lock_next_thread`, `complete_context_switch`'s unlock and the CPU-checked `release()` for this hand-off go.

### States and operations

| `state` \ operation | wake | pick | block (self) | move (balance, offline) | reweight (PI, profile) | new affinity | suspend, kill |
|---|---|---|---|---|---|---|---|
| `OffQueue`, not dead | `Queued` via `with_target_rq` | cannot: in no queue | cannot: not running | nothing: the next wake selects | record; re-key in its wait queue | store | wake if interruptible |
| `Queued` | cannot: a waker wakes only `OffQueue`, under the PI lock | `Running` | cannot | `Migrating`, then `Queued` there | in place, `preempt_if_needed` | move if excluded | set signal |
| `Running` | cannot, as above | stays, or `Queued` | `OffQueue` | ask its CPU to reschedule; it moves at switch-out | charge, change, `preempt_if_needed` | ask its CPU; moves at switch-out | set signal, IPI |
| `Migrating` | cannot, as above | cannot: in no queue | cannot | cannot: one mover | wait, then as found | mover checks again under the target lock | set signal |
| `OffQueue`, dead | no-op | cannot | cannot | cannot | record | store | no-op |

### The discipline interface

| Entry | Replaces |
|---|---|
| `enqueue_thread(rq, t, reason{Woken, Migrated, Requeued})`, `dequeue_thread(rq, t, reason{Blocked, Migrated, Requeued})` | the same, with a reason in place of option bit sets |
| `evaluate_next_thread(rq, curr)`, `set_next_thread(rq, t)`, `put_prev_thread(rq, t)` | unchanged |
| `update_thread(rq, curr)`, `slice_left(rq, curr)` | unchanged |
| `evaluate_preempt(rq, curr, t, reason)` | `unpark_preempt`, `profile_changed_preempt` |
| `yield_thread`, `yield_to_thread`, `on_thread_init`, `on_thread_dead`, `select_target_cpu` | unchanged |
| `reweight_thread(rq, t, old)`, optional; the default is a dequeue and an enqueue with `Requeued` | the `Save`/`Restore` pair written out in PI |

Existing names are kept: Fair implements them, and `fair.cpp` is the user's. `evaluate_preempt` and the reason arguments change Fair's signatures, so the step that brings them needs the user's permission. The uncalled entries stay declared.

### Balancing and inheritance

The Balancer takes `select_target_cpu`, `steal_work_from`, the domains and `StealPolicy`. Event driven, as there is no tick: an insert that makes a queue two deep while a CPU is idle wakes one (`wake_idle_cpu`, item 23); a periodic push among busy CPUs has a home here.

`InheritedProfile` gains a deadline part beside the weight sum when Deadline is built, and the effective discipline is Deadline if either the base or the inherited profile has one. Zircon's `InheritedProfileValues` carries weight, utilisation and minimum deadline (from memory, no checkout here).

### Steps

Each builds, boots and passes the tests alone.

S3 is done: `RunQueueGuard` charges on taking the lock and `SkipClock` is gone; collecting the reschedule in the guard is left to S4.

S4 is done. `preempt_if_needed()` is the one place a wake, a move or a change of weight turns into a request to reschedule. A running thread picked again is left as it is and only its slice deadline is set again, except after a yield, which `Fair` forgets in `set_next`; round-robin charges and renews its slice in `update_thread`, without which a lone thread charged by a re-placement kept a spent one and was interrupted 7360 times in 200 ms. `unpark_preempt` and `profile_changed_preempt` are `evaluate_preempt`, with the old weight for a reweight and the same answers. Three things are not built. A thread that comes still always makes its CPU pick again: a throwaway count found 0 to 6 of about 4500 arrivals a second on busy CPUs that neither changed the pick nor brought the deadline nearer, so F3's extra requests are not extra under Fair. The enqueue and dequeue option sets stay, as a single reason would lose combinations and unused values. The guard does not collect the requests, which the callers gather into one mask.

S6 is done as a split, with no change of behaviour. Since 2026-12-24 it is `Scheduler::Balancer`, and the time of a CPU's next look is its own. `Balancer` chooses: the CPU of a woken thread, the victim of a pull, and how much it takes. `Scheduler::pull_queued()` moves: which threads may leave a queue, under which lock, and where they go if the thief went offline. The two meet in a budget asked for under the source's lock. The overloaded mask of the objects table is not built, having no user; the idle one is the scheduler's Idling state. Then two policies were added: a thread that waits wakes an idle CPU, and a preemption looks for a busier CPU once in `balance-period-ms`. Item 22 stays open for a shortfall below one thread, and item 23 for a tier whose busiest CPU gives nothing.

S5 is done. The rules the model needs, each shown needed by taking it away: a waker, a mover and a reaper wait for `on_cpu`; a steal passes over such a thread; the CPU clears `on_cpu` before it places a thread it took off itself; and it takes no PI lock to place it. Beyond the sketch above, the hand-off had also been keeping a running thread on its CPU for `suspend_or_kill()`, which reads the CPU under the run queue lock instead (`Scheduler::interrupt_if_running()`). `set_cpu_affinity()` needed no change: the masks are atomics, and the run queue lock it takes next orders them.

S2 is split, both done. S2a: affinity moves threads (closes 25). S2b: `Placement`, state and CPU in one atomic, replaces the transient state and `curr_cpu`. It does not replace the queued bit: the disciplines, `fair.cpp` included, set it through `RunQueueState::on_enqueue()`, `on_dequeue()` and `is_active()`, which stay (decided 2026-12-23). `Thread` still says Ready and Running.

| Step | Change | Closes |
|---|---|---|
| S1 | `with_thread_rq` / `with_target_rq`; all remote paths use them | 38, 26 |
| S2 | `Placement` replaces the two dispositions and `curr_cpu`; affinity moves threads | 25, `migrate_to`, F1 |
| S3 | Charge in the guard; remove the skip-clock protocol | F5 |
| S4 | `preempt_if_needed`; pick sees the running thread | F3 |
| S5 | `on_cpu` replaces the PI lock hand-off | F4 |
| S6 | Split the Balancer out | F7 for balancing; 22 and 23 get a place, stay open |

## Alternatives considered

| | How | Common path | Why not |
|---|---|---|---|
| A (above) | Lock per run queue, remote changes under it | A remote wake takes one remote lock | chosen |
| B | Only a CPU writes its run queue; others post to an inbox and send an IPI | No remote lock | Every remote wake costs an IPI, where an MWAIT write or nothing does now; a PI boost, which must take effect before the walk goes on, and a steal need a reply |
| C | Keep the structure, fix the repair items one by one | No change | Each fix adds another "lock and check" variant (F2) |
| D | Two run queue locks in address order for a move, no `Migrating` | Simpler move | Nests run queue locks under PI locks; `Migrating` is already there and Zircon moves one lock at a time |

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1 Direction | A / B / C | A | | A (2026-12-22) |
| D2 Replace the PI lock hand-off with `on_cpu` (Linux; leaves Zircon's chain-lock hand-off) | yes / no | yes: `m_pi_lock` is already specified as `p->pi_lock`, which Linux does not hold across a switch | | yes, taken from the instruction to do S5 (2026-12-23) |
| D3 Pick with the running thread, `put`/`set` only on change | yes / no | no for now (was yes, before `set_next` was traced): see below | | yes, taken from the instruction to do the step (2026-12-23) |
| D4 Order of work | S1 first / S5 first | S1: it fixes a live defect and every later step stands on it | | S1 first (2026-12-22) |
| D5 Interface names | keep the existing ones / short new ones | existing, plus `evaluate_preempt`, `RunQueueGuard`, `with_thread_rq`, `with_target_rq` | | accepted (2026-12-22) |

## Testing and verification

`verify` for both images; the existing `steal`, `hotplug`, `preempt` and `pi_chain` tests per step. S1: a test that wakes a thread onto a CPU going offline. S5: a `formal-verify` model of wake against switch-out against steal before the code. S3 to S5: `switch.bench` under Fair, before and after.

### The model of the switch (S5)

`model.py`, an exhaustive search in Python, as no TLC is installed; `mutex-convoy` did the same. Two CPUs and two threads that are preempted, block, exit, are woken, stolen, moved by an affinity change and reaped. It checks that no CPU switches onto a stack another is on, that no freed thread is on a stack, that a pick finds no thread with `on_cpu` set, that a queued thread is on a CPU its affinity names, and that every actor can always finish. It passes; each of its six mutations fails.

Not in the model: memory orders (argued at `SchedulerState::on_cpu()`), priority inheritance, the delivery of a signal to a thread that moves, CPU hotplug, and a third thread.

## Open questions

- What a wake does for a thread whose only allowed CPUs are offline; today selection asserts.
- A minimum deadline cannot be taken back by subtracting a waiter's record, as the weight is (F6); it needs a walk or an ordered set of waiters.
- D3 saves little under Fair: a reschedule that keeps the thread took 2912 ns against 3151, medians of 10 alternating runs whose ranges overlap. The other cost of F3, a reschedule for every wake, is one Fair needs (see S4 above).
- F2's affinity finding and the Zircon statements were not confirmed by a run or a checkout.
