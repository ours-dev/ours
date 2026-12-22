# mutex-convoy: a release wakes the head waiter and leaves the mutex free

**Date**: 2026-12-22
**Status**: Accepted

## Problem

`Mutex::release_slowpath()` gives the mutex to the thread at the head of the queue before that thread runs. From the release until the new owner is running, the mutex is held by a thread that cannot use it, and every contender, the releaser included, parks behind it. Three threads on three CPUs taking one mutex back to back stay in that state: each acquire costs a park, an IPI to a halted CPU and a switch, and a round of `handlelookup.bench` that takes 2 ms takes up to 0.7 s on today's debug kernel (`docs/repairs/261222/kernel-sync.md` item 1, `docs/perf/261222/mutex-convoy.md`). The user chose on 2026-12-22 to have this designed.

## Goals and non-goals

Goals:

- The mutex can be used while a woken waiter is on its way to a CPU.
- A waiter is not passed over without bound.
- A queued waiter's weight reaches whoever holds the mutex, as now.

Non-goals: a queue for spinners; adaptive spin time; `CriticalMutex`; `RwLock`.

## Design

This is written against `baseline/20260824`, whose release records the new owner's CPU. The change is in `kernel/kernel/sync/mutex.cpp`, with one addition to the wait queue.

### State word

The owner pointer and three bits. `Handoff` is declared today and unused; `Woken` is new, and needs `alignof(Thread) >= 8`.

| Bit | Meaning |
|---|---|
| `Contended` | A release must take the queue's lock: waiters are queued, or one is woken and not settled |
| `Woken` | One waiter has been taken off the queue and woken, and has not yet taken the mutex or parked again. While it is set a release wakes nobody |
| `Handoff` | A waiter that was woken found the mutex held and claims the next release. No other thread may take a free mutex that has it |

The invariant that keeps waiters alive: **no owner and `Contended` implies `Woken`**. A free mutex with waiters always has one of them coming. `Woken` and `Handoff` each imply `Contended`, so while either is set every release goes through the queue's lock.

One write is made with no lock while another thread's release is under way: the woken waiter's `Handoff`. The release therefore publishes with a compare-exchange that it repeats.

### Release with `Contended` set, under the queue's lock

| `Handoff` | `Woken` | What is published | Who is woken |
|---|---|---|---|
| no | no | free, `Contended`, `Woken` | the head, without making it owner |
| no | yes | free, `Contended`, `Woken` | nobody |
| yes | yes | free, `Contended`, `Woken`, `Handoff`: reserved for the woken waiter | nobody |
| yes | no | the head as owner, as today | the head, as owner |

An empty queue with `Woken` clear publishes free with no bits. In every row the releaser stops being the queue's owner.

### Acquire

A thread that has not been queued:

- takes a free mutex without `Handoff`, keeping the bits. With `Contended` set it does so under the queue's lock and becomes the queue's owner in the same section, so the queued weight reaches it (decision D1);
- spins while the mutex is held, for the time it spins today, and no longer stops because `Contended` is set. It stops on `Handoff`, and when it runs on the owner's CPU;
- then parks, naming the holder as the queue's owner, as today.

A thread woken from the queue:

- owns the mutex already, if the release handed it over: done;
- takes it if it is free, under the queue's lock, clearing `Woken` and `Handoff`, and `Contended` too if the queue is empty;
- if it is held, sets `Handoff` (decision D2) and spins. The next release reserves the mutex for it. A waiter that finds it held under the queue's lock sets the bit there, whether it then parks or goes back to spin: one that only ever lost the race between its look and that lock would otherwise never claim;
- if the spin ends first, parks again **at the place it had**, clearing `Woken` and leaving `Handoff`: the next release then hands the mutex to the head of the queue.

The one addition to the wait queue: a park that keeps the arrival time of the thread's earlier park. The queue's key is the arrival time and the weight, so a waiter that lost keeps its place; today a park always arrives now.

### One timeline

T1 holds the mutex, T2 and T3 are queued, T1 takes it in a loop.

| Step | Today | Proposed |
|---|---|---|
| T1 releases | owner becomes T2, which is halted; T2 woken | free, `Woken`; T2 woken |
| T1 acquires again | held by T2, `Contended`: T1 parks | takes it, becomes the queue's owner with T3's weight |
| while T2 wakes | nobody can use the mutex | T1 takes and releases it many times |
| T2 runs | releases, hands over to T3, which is halted | finds T1 holding, sets `Handoff`, spins |
| T1 releases | T1 is parked | reserved for T2, which takes it |
| T2 releases | the same again, for every acquire | wakes T3; T1 takes it meanwhile |

A wake is then paid once for each time the mutex changes to a sleeping thread, not once for each acquire.

### What stays

`Mutex::~Mutex()` still waits for the queue's lock. A woken waiter is inside `acquire()`, so destroying the mutex under it is the same misuse as destroying one with queued waiters; the destructor asserts that the queue is empty and the state is zero. `holder()` is null for a reserved mutex.

While a woken waiter is delayed before it looks, other threads take the mutex and the queued ones wait for it: no worse than its scheduling latency.

### Counterparts

- Linux `__mutex_unlock_slowpath()` clears the owner and wakes the first waiter, unless `MUTEX_FLAG_HANDOFF` is set; `__mutex_lock_common()` sets that flag when the first waiter wakes and finds the lock held, and `__mutex_handoff()` with `MUTEX_FLAG_PICKUP` reserves it for that task. A plain mutex's spinner is not stopped by queued waiters (`mutex_optimistic_spin()`). Read on 2026-12-22.
- Go `internal/sync.Mutex`: `mutexWoken` stops a release waking a second waiter; a waiter that has waited over 1 ms switches the mutex to direct hand-off (starvation mode). Read on 2026-12-22.
- Zircon's kernel `Mutex` assigns ownership to the woken thread, which today's code follows. From memory: its source could not be fetched.

## Alternatives considered

- Keep the hand-off and accept the cost (option b of the repair item). Fair and simple for priority inheritance; the mutex stays unusable for the length of every wake.
- Keep the hand-off and let spinners go on spinning while `Contended` is set. They cannot take a mutex that is handed to a queued thread, so they park when the spin ends, and the wake per hand-off stays.
- Wake without `Woken`. Every release with waiters wakes another, so a loop that takes the mutex thousands of times during one wake wakes the whole queue at once.
- Leave the woken waiter in the queue, as Linux does with its first waiter. A thread in one of our wait queues is blocked, and the inheritance walk relies on it; changing that reaches far beyond the mutex.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1: who inherits while a woken waiter is on its way | (a) strict: a thread that takes a mutex with `Contended` does so under the queue's lock and becomes the queue's owner; (b) lazy: it takes it by one compare-exchange, and the queue has an owner again only when a thread next parks | (a): the queue of a held mutex always has the holder as owner, as now, for one more queue-lock round for each contended acquire | None | (a), 2026-12-22 |
| D2: when the woken waiter claims the next release | (a) the first time it finds the mutex held; (b) only after it has waited 1 ms | (a): the wait is bounded in releases and needs no clock; (b) gives a hot loop more throughput and others a longer worst wait | None | (a), 2026-12-22 |

D1 changes nothing that can be seen under the default round-robin discipline, which gives a slice whatever the weight; it matters under Fair, where the inherited weight decides the holder's share of its CPU.

## Testing and verification

`model.py` explores every interleaving of the state word, the queue and up to four threads: the invariants above hold, and no thread can be kept out for ever if the queue's lock is eventually granted to a thread that keeps asking for it. Taking the claim out of the design, or the queue's owner, or clearing `Woken` without parking, each makes it fail.

Kernel tests, written first:

- a release with a waiter leaves the mutex free and the waiter woken, and wakes no second one;
- a thread that takes a free mutex with waiters carries their weight;
- a woken waiter that finds the mutex held gets it at the next release, however the releaser hurries back;
- a woken waiter that parks again is still first;
- `MutexPi.TheOwnerCarriesItsWaitersWeightUntilItHandsOff` and `MutexHandoff` are rewritten: they rely on the release naming the new owner.

Then `verify`, and measurements:

- `handlelookup.bench`: no slow round in ten boots;
- acquires per second and the longest single wait, four threads on one mutex: a new benchmark, since throughput alone would not show a starved waiter;
- the inversion benchmark, whose numbers include today's hand-off.

The emulator shows the parks and wakes disappearing. What a wake costs on hardware is not measured, and no hardware is available.

## Open questions

- Whether 150 us is still the right spin once spinners no longer stop on `Contended`.
- Spinners all retry on one cache line; with more CPUs than four that may need a queue.
