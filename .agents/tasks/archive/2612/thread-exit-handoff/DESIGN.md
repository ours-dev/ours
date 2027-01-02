# thread-exit-handoff: a thread is let go of by the switch off it, and a CPU changes state whole or not at all

**Date**: 2026-12-31
**Status**: Implemented

The section **Exit** is superseded (T-0117, 2027-01-01): `exit()` tells the joiner itself, and `destroy()` waits for `on_cpu()` to clear. See `docs/changes/270101/kernel-task.md`.

## Problem

Ticket T-0070, with T-0053, T-0054 and T-0065. An exiting thread told its joiner, or had itself freed, through a Dpc on its own kernel stack. Everything else follows from that Dpc:

- its callback frees the stack it is on, so the runner had to be done with every Dpc before it called it. `State::Running` was never set, and `cancel()` answered NotFound for a callback that was running.
- a worker of the runner could not be joined: its join waited for the worker that was stopping. Workers were detached, and the stop looked every 100 us whether they were Dead.
- the Normal worker had to stop first. A stop that then timed out left the CPU online without one, and no thread that exited there was freed or joined again.

Beside it: `~Thread()` ran twice for each thread, and not at all when `spawn()` failed; `cancel()` read which queue a Dpc is on without a lock, while `take_over_from()` moved it; a CPU whose tick did not start again came online without one.

## Goals and non-goals

- `join()` does not depend on a Dpc worker.
- What `cancel()` answers is what is happening, and `cancel_sync()` returns only once the callback cannot be running.
- `take_cpu_offline()` and `bring_cpu_online()` either do the whole change or leave the CPU as it was.
- Not a goal: retrying a hook that failed.

## Design

**Exit.** The thread sets Dead and parks. `Scheduler::complete_context_switch()`, run by whatever follows it on that CPU, clears `on_cpu()` and then lets go of it:

| The thread is | What the switch does | Who destroys it |
|---|---|---|
| joinable | signals `TaskState::exited()`, its last touch | the joiner |
| detached | enqueues the thread's own `m_reap_dpc` | that Dpc |
| detached and NoFree | nothing | nobody |

Whether it is Dead is read before `on_cpu()` is cleared. After that a live thread may run on another CPU, exit and be freed.

**A Dpc's states**, each change under the lock of the queue it is on:

| From \ by | `enqueue()` | the worker | `cancel()` | `cancel_sync()` | `release()`, by its callback |
|---|---|---|---|---|---|
| Idle | Queued | - | NotFound | NotFound | not allowed |
| Queued | not allowed | Running | Idle, Ok | Idle, Ok | not allowed |
| Running | not allowed | Idle, after the callback | BadState | waits, then NotFound | Idle |

- `release()` is for a callback that frees its Dpc or enqueues it again. The worker finds the run ended and does not touch the Dpc.
- Setting Idle is the last touch, so an owner that sees Idle may free it.
- `m_queue` names the queue. It changes only under the lock of the queue it names, and under both in `take_over_from()`, so a reader locks what it read and looks again. One pointer, not a CPU and a level, so there is no half of it to read.
- Who waits in `cancel_sync()` stands on the queue's list of cancellers, which only ever wait for the one Dpc that runs there. Waiting on an event of the queue could wait out the next Dpc too, which may want a lock the caller holds.

**A queue's worker**:

| From \ by | `start()` | `ask_to_stop()` | the worker, at a Dpc boundary | `join()` | `keep_serving()` |
|---|---|---|---|---|---|
| None | Serving, the spare thread | - | - | Ok | Serving, the spare thread |
| Serving | - | Stopping | serves | - | - |
| Stopping | - | - | Left, and exits | waits | Serving |
| Left | - | - | - | None | joined, then as None |

`stop_workers()` makes sure first that every tier has a spare thread, made and not started. Whatever fails later, the tiers can be served again without allocating. The three are asked together, so that they share the deadline.

**Hotplug.** An online hook answers a `Status`. At the first that fails, the offline halves of those that ran are run, the last first, the CPU halts as Offline, and `bring_cpu_online()` gives its caller the hook's answer. The failing hook leaves its own part as its offline half does.

Locks: HOTPLUG_LOCK, then a queue's lock, then an event's, then a thread's PI lock, then a run queue's. The switch holds none of them when it lets go of a thread.

## Alternatives considered

- Two events that take turns in the queue for `cancel_sync()`. They still wake for the wrong Dpc.
- Restart workers by spawning on the way back. It can fail where nothing is left to answer with.
- Two atomics, the CPU and the level, as the ticket says. One pointer says the same and cannot be read in halves.

## Decisions

None beyond the ticket, which the user confirmed.

## Testing and verification

Suites `Dpc`, `ThreadJoin`, `Hotplug`. See the change record.

## Open questions

None.
