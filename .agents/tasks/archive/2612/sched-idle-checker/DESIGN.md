# sched-idle-checker: report a CPU that stays idle while a thread waits elsewhere

**Date**: 2026-12-25
**Status**: Implemented

## Problem
Nothing notices a CPU that stays idle while a thread waits on another CPU's run queue. Lozi et al., "The Linux Scheduler: a Decade of Wasted Cores" (EuroSys 2016), found four bugs of that shape with a periodic checker.

Reading the code at `dd7da751e`, none of the four has a path in Fair. One long idle-while-waiting state is by design: a CPU steals across nodes only when the victim holds `min-runnable-other-node` (3) threads, the running one counted. That number is a guess (`docs/repairs/261103/kernel-task-sched.md`). Neither statement has been run.

## Goals and non-goals
Goals:
- Detect the state when it lasts, not the short gaps every wake makes.
- Count two classes apart: the scheduler's own rules allowed the take and it did not happen; the rules forbade it and the CPU was idle all the same.

Non-goals: changing the steal thresholds or any balancing; any edit to Fair; the paper's profiling and visualisation tools; judging whether 3 is the right number, which TCG cannot show since it has no remote-memory latency.

## Design
Two stages, as in the paper's Algorithm 2: a look every S = 1 s, and for each suspect a window of M = 100 ms in which the two CPUs are watched. Fair threads only.

### What the user sees
`schedcheck on|off|status`. Off at boot. `status` prints the looks made, the suspects, how many were dismissed, missed, allowed by policy or abandoned, and the last confirmed finding (idle CPU, victim CPU, the victim's count, the waiting thread's name, the class, both CPUs' log entries). Every suspect ends in exactly one of those four, or is still pending.

### Objects
| Object | Owns | Invariant | Never |
|---|---|---|---|
| the checker, `kernel/lib/sched_checker` | its state, one timer, the suspects, the counters | at most one suspect per idle CPU; no watch unless Watching | moves a thread or walks a run queue |
| `Scheduler::CountWatch` | the watch on one CPU, writing into a `CountLog` of the checker's | lowest and highest bound every count since it began, however full the log | knows why it watches |
| `Scheduler` | the record, under its run queue lock | the record sees every change but a re-place | names the checker |

### Scheduler interface
- `Scheduler::CountWatch`: move-only; watches a CPU's count from construction to destruction, writing into a `CountLog` the checker owns and keeps alive for as long.
- `CountLog`: the lowest and highest count, and a fixed array of 64 entries (a first guess), one per change: time and new count, as the paper's trace keeps. The type is `task`'s (`ours/task/count_log.hpp`), so that `task` names nothing of the checker; the checker owns the storage.
- `Scheduler::waiter_for(victim, thief)`: under the victim's run queue lock, a waiting Fair thread of `victim` that may move to `thief`, with the victim's count; none otherwise. It looks at no more than `MAX_SCAN` threads and uses the test `ISchedule::Puller::pull_from()` uses (`is_movable`), which moves into one function for both.

The record is written by `account_enqueue()` and `account_dequeue()`. A dequeue with `DequeueOptions::Save` is the priority-inheritance re-place, not a departure, and is not recorded. Unwatched, the cost is one test of a null pointer.

### A look and a judgement
Look: every active CPU with no runnable thread is paired with an active CPU that holds at least two and has a waiter for it, preferring one that also meets the domain's `min_runnable`. Each pair is a suspect and both CPUs are watched.

Judge, M later: the verdict reads the lowest and highest counts, never the entries, so a full log cannot change it. A suspect is dismissed if the idle CPU's highest count is above 0, the victim's lowest is below 2, either CPU is no longer active, or there is no waiter now. Otherwise it is "missed" if stealing is on and the victim holds at least the domain's `min_runnable`, and "allowed by policy" if not.

### States
| State | `on` | `off` | `status` | timer expires |
|---|---|---|---|---|
| Off | to Waiting, arm S | nothing | prints | a handler already running when `off` came sees Off and does not re-arm |
| Waiting | nothing | to Off, cancel | prints | looks; to Watching (arm M) if there is a suspect, else arm S |
| Watching | nothing | to Off, cancel, abandon the suspects, end the watches | prints | judges; to Waiting, arm S |

A watched CPU that goes offline loses its threads or stops being active, so its suspects are dismissed. The timer moves with that CPU's other timers.

### Concurrency
- A spin lock (IRQs off) covers the state, the suspects and the counters; the timer handler and the commands take it.
- A mutex serialises `on` and `off`, so `on` cannot arm the timer while `off` is cancelling it.
- Order: mutex, then the checker's lock, then one run queue lock at a time. The record path takes no lock of the checker's.
- `off` marks Off under the lock, lets it go, calls `cancel()`, which waits for a running handler, and then ends the watches.
- The look runs in the timer interrupt. Its work is bounded by idle CPUs × other CPUs × `MAX_SCAN`.

### Failure and undo
Nothing is allocated (storage is static, per possible CPU) and no step can fail. A log that fills keeps its earliest entries and counts the rest as dropped; only the report loses them.

The paper's checker is a patch of its own, not a Linux function. Zircon has not been checked.

## Alternatives considered
- Report only the takes the rules allowed: quiet output, but it hides what the threshold costs, and by the code reading it would likely report nothing today.
- Judge by the idle CPU's context-switch count: no code on the switch or move paths, but it sees the waiting side only at both ends of M.
- Resample inside M: a state fixed and broken again between two samples is not seen.
- Keep only the lowest and highest count: enough to judge and cannot fill, but the report cannot show what happened in the window.
- A checker thread in place of a timer: a worker thread distorts the counts it reads (`.agents/tasks/periodic-balance/DESIGN.md`).

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Idleness the threshold permits | count and label both classes; report only misses | both | - | both, labelled (2026-12-25) |
| How "not fixed within M" is judged | idle CPU's context-switch count; recording events inside M, as the paper does; resampling inside M | switch count | - | record events (2026-12-26) |
| Where events are recorded | the run queue's count changes (`Scheduler::account_enqueue()` and `account_dequeue()`); the paper's three operations (move, create, exit) | count changes | - | count changes (2026-12-26) |
| Where the checker lives | a library `kernel/lib/sched_checker` that depends on `task`, over a small interface of `Scheduler`; inside `kernel/kernel/task` | library | - | library (2026-12-26) |
| Whether it runs by default | off, turned on at the console or by a boot option; on, turned off by a boot option, as `lockup_detector` is | off | - | off (2026-12-26) |
| S and M | the paper's 1 s and 100 ms, fixed; knobs for both | fixed | - | fixed (2026-12-26) |
| Which threads are checked | Fair only; every discipline | Fair only | - | Fair only (2026-12-26) |
| How it is turned on and read | a console command `schedcheck on\|off\|status`; that and a boot option | command only | - | command only (2026-12-26) |
| What a window keeps of the events | the lowest and highest count; a log of each change | lowest and highest | - | a log of each change (2026-12-26) |
| What a full log keeps | the earliest entries, counting the rest as dropped; the latest, overwriting | earliest | - | earliest (2026-12-26) |
| A second watch on one CPU, when two idle CPUs suspect the same one | refused, the checker sharing one log per CPU; a list of watches | refused | - | one watch per CPU (2026-12-27) |

## Testing and verification
Host tests of the judgement and classification. In the kernel: on one node with stealing on, both classes stay at zero under load; with stealing off, a waiting thread beside an idle CPU counts as "allowed by policy", which shows the checker can fire; on `--numa`, two spinners on one node and an idle CPU on the other count the same way. Run: see `RESULT.md`.

## Open questions
- Deadline's balancing has not been compared with the four bugs.
- With `sched_delay_dequeue` on (off by default) a blocked thread leaves the count late.
- A movable thread past `MAX_SCAN` is not seen, by the checker or by a steal.
