# sched-stress: one test that mixes the scheduler's events

**Date**: 2026-12-23
**Status**: Accepted

## Problem
The scheduler's kernel tests (`steal.test`, `hotplug.test`, `preempt.test`, `sleep.test`, the Fair ones) each drive one path on a quiet machine. None runs stealing, sleeping, waking, lock contention and CPU transitions at once, so a fault that needs two of them to meet is not looked for.

## Goals and non-goals
Goals: cover the common combinations of scheduler events in one run, and show by counts that each one happened. It runs under either discipline; Fair is the one it is for.

Non-goals: every interleaving; timing or fairness figures; runtime affinity migration (`Scheduler::migrate_thread()` is empty) and periodic balance (`.agents/tasks/periodic-balance/`, not built).

## Design
`SchedStress.Mixed` in `kernel/tests/sched_stress.cpp`. Worker threads each draw a sequence of actions from a seeded generator, one draw per action, so `seed=<n>` repeats the sequences (not the interleaving). Most workers start queued on one CPU and are then let go to every CPU; every fourth is confined to the boot CPU and one other. The test thread takes each other CPU offline and brings it back, in turn, while the workers run.

| Event | Made by | Shown by |
|---|---|---|
| Stealing | the queue on one CPU, then widened affinity | steal count of the other CPUs |
| Sleep, timeout, wake | timed sleeps, semaphore waits with a deadline, posts to a peer | a count of each |
| Lock contention | one Mutex around a plain counter | takes that found it held |
| CPU offline and online | the test thread, one CPU after another | cycles, and those of a CPU that held a thread |
| Weight change, priority inheritance | an outer Mutex held over the other, and priorities given to peers | holds boosted, chains, changes of a boosted and of a blocked worker |
| Yield | a worker gives its CPU up, half the time to a peer it names | a count of each |
| Suspend and resume | a worker suspends a peer and resumes it; a kernel thread stops only where it calls `do_suspend()`, which each worker does between actions | peers seen stopped, waits a suspend ended |
| Exit, join, detach | a worker makes a short-lived thread, then joins or detaches it | a count of each |
| Kill | a worker kills a thread it made: before it was resumed, as it blocks in a sleep, a semaphore wait or a sleep under the Mutex, or once it is suspended | killed, and killed while suspended |

Invariants, checked in every step:
1. Every worker ends in time, and every semaphore unit posted is consumed or still banked.
2. No worker runs on a CPU that its affinity forbids or that is not online, and an offline CPU holds no thread.
3. The counter under each Mutex equals the number of takes.
4. Once the workers are joined, every CPU holds only what it held before them: it is seen with nothing queued or running (the test's own CPU: the test thread alone).
5. Under its PI lock a worker's weight is its own plus what it inherits, and a waiter has added what it weighs; a worker that holds no Mutex inherits nothing.
6. Every short-lived thread ends with the code its way of ending calls for, and every detached one runs.

The actions that suspend a peer or make a thread are drawn one in sixteen: drawn as often as the others, they cost so much more that few workers were left contending, and the counts for chains and changes of a blocked worker fell to a few dozen.

A failed run leaks the state it shares with the workers: a stuck worker still uses it.

A thread that may run only on a CPU being taken offline is left out: it stays queued until the CPU is back, and one that wakes meanwhile fails placement's assertion (`take_cpu_offline()`). So a confined worker always has the boot CPU.

## Alternatives considered
- One deterministic scenario per pair of events: the pairs grow with the square of the events, and each needs its own way to hold a window open.
- A host-side model of the run queue: it tests the model; the faults looked for are in locking and hand-off on real CPUs.
- Waits without a deadline to catch lost wakeups: a worker waiting for a peer that has exited hangs a correct run. The unit count catches a lost post without that.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Coverage | every interleaving, or the common combinations | common combinations | | common combinations, 2026-12-23 |

## Testing and verification
Each check is seen to fail by breaking what it watches, then seen to pass. `ktest sel=all` on a Fair build and on the default build, on the dbg image.

## Open questions
None
