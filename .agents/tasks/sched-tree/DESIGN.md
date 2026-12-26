# sched-tree: the scheduler as a root and one child per discipline behind IScheduleOp

**Date**: 2026-12-25
**Status**: Implemented

## Problem

The user's design of the scheduler is a tree: `Scheduler` manages a CPU, and a
scheduler per discipline does that discipline's work on a queue of its own. The
code has instead a `Scheduler`, a static switch (`Schedule`), a stateless class
(`Fair`) and a `RunQueue` that holds the lock, the CPU's facts and Fair's queue
at once. Nothing is a child: the root's state is split over two classes and a
discipline is handed the whole of one of them, lock included.

## Goals and non-goals

Goals:

- `Scheduler` owns the CPU's lock and facts and knows disciplines only through
  an interface, `IScheduleOp`.
- A child owns its queue. It does not see the lock and does not call the root.
- Scheduling behaves as it did.

Non-goals:

- No change to `fair.hpp` or `fair.cpp`, which are the user's.
- No `DeadlineScheduler`. No nesting: a child has no children.
- No speedup. Dispatch becomes indirect again; the cost is measured and
  reported.

## Design

```text
Scheduler                  per CPU: m_rqlock, CpuSlot, rank order, switch,
|                          preemption deadline, affinity and migration
+-- FairScheduler : IScheduleOp
        +-- RunQueue       Fair's queue (FairRunQueue) and a view of CpuSlot
```

| Object | Owns | Keeps | Never |
|---|---|---|---|
| `Scheduler` | lock, `CpuSlot`, children, load counters | one running thread; disciplines asked highest rank first | reaches into a child's queue |
| `CpuSlot` | cpu, clock, charged-up-to, running thread, nominee | charged time is counted once | is written by a child, but for a nomination and a preemption request |
| `FairScheduler` | a `RunQueue` | the calls of `IScheduleOp` reach `Fair` | takes a lock, calls `Scheduler` |
| `RunQueue` | `FairRunQueue` | what `Fair` is handed: its queue and the CPU's facts | holds a lock or a fact of its own |

`IScheduleOp` is an abstract class with a protected non-virtual destructor:
nothing deletes a child through it. The operations are the ones `Schedule` had,
without the run queue argument, and `for_each_thread`.

| Operation | Called from | Lock |
|---|---|---|
| `enqueue_thread`, `dequeue_thread` | attach, detach, block, re-weighting | run queue |
| `evaluate_next_thread` | pick, children asked by rank | run queue |
| `put_prev_thread`, `set_next_thread` | switch | run queue |
| `update_thread` | every taking of the lock (charge) | run queue |
| `slice_left` | setting the preemption deadline | run queue |
| `evaluate_preempt` | wakeup, move, re-weighting | run queue |
| `for_each_thread` | pull, deactivate | run queue |
| `yield_thread`, `yield_to_thread` | yield | run queue |
| `on_thread_unpark` | wakeup | run queue |

The root holds its children in an array indexed by `Discipline`; an
unimplemented discipline has none and the pick passes it by. The children are
`TA_GUARDED(m_rqlock)` members, so reaching one takes the lock.

The states of a thread and what each operation does in them do not change
(`.agents/tasks/sched-core/DESIGN.md`), and neither does the lock order.

Counterparts: `IScheduleOp` is Linux's `struct sched_class`, `FairScheduler`
with its `RunQueue` is `cfs_rq` and `fair_sched_class`, `Scheduler` is
`kernel/sched/core.c` with `struct rq`. Zircon has no such seam.

## Alternatives considered

- A `concept`, or `ustl::Dyn`: no base class. The user chose virtual.
- `RunQueue` stays the owner of the lock and composes the children: a level
  between root and children that manages nothing.
- Fair's logic moved into `FairScheduler` and `RunQueue` removed: the cleaner
  end state, and it rewrites `fair.hpp` and `fair.cpp`. Left to the user.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Shape | switch; tree | tree | | tree, the user's design (2026-12-25) |
| Interface | concept; `ustl::Dyn`; virtual | `ustl::Dyn` | | virtual (2026-12-25) |
| Depth | two levels; nesting | two levels | | not answered; two levels assumed |
| `fair.*` | adapt around; rewrite into `FairScheduler` | adapt around | | adapt around, by the standing rule; rewrite open |
| `next_event()`, a child's say in when to pick again | now; with Deadline | with Deadline | | implementer: deferred, see Open questions |

## Testing and verification

The scheduler's kernel suites and both boots, run in full before and after. No
test is added: behaviour does not change, and the interface has one
implementation, which every scheduling test goes through. The cost of the
indirect calls is measured with `./ours perf`.

## Open questions

- A Deadline thread may become eligible while a Fair thread runs, so the root
  will have to ask every child when it next wants a pick, not only the running
  thread's child through `slice_left()`. No child can answer yet, so
  `IScheduleOp` has no `next_event()`: it would be an indirect call on every
  pick that returns nothing and that no test can reach.
- Whether `Fair`'s functions move into `FairScheduler`, which removes
  `RunQueue`.
