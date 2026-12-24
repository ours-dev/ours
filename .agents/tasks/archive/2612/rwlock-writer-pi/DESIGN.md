# rwlock-writer-pi: a RwLock whose writer inherits its waiters' weight

**Date**: 2026-12-23
**Status**: Accepted

## Problem
`sync::RwLock` waits on two plain `WaitQueue`s, so the writer that holds it runs at its own weight whatever waits behind it. Measured (`docs/perf/261223/rwlock-writer-pi.md`): with two medium threads on its CPU a high thread waits 1.11 s for a 100 ms critical section, 0.145 s when the holder is raised by hand. `docs/repairs/261214/kernel-sync.md` item 1 is the same lock: a woken writer can be overtaken.

## Goals and non-goals
Goals:
- The writer that holds the lock inherits the weight of every waiter, reader or writer, from the moment the waiter parks, and on down the chain.
- No loss of read or write throughput and no new starvation.
- The public interface of `RwLock` stays.

Non-goals: boosting readers that hold the lock (they are not recorded; Zircon does not either), adaptive spinning, upgrade or downgrade, timed or interruptible acquires.

Callers today: `VmAspace::m_lock`, and the lock of `VmAreaOrMapping`. Nothing in the header is declared and unused.

## Design

### Objects
| object | owns | keeps | never does |
|---|---|---|---|
| `RwLock` | the state word, one `OwnedWaitQueue`, a count of queued writers | who holds the lock; that the queue's owner is the writer that holds it, or nobody | walk a priority chain |
| `OwnedWaitQueue` | waiters, their order, the owner edge | the weight it passes on is its waiters' sum | know what a waiter waits to do |

The state word: `WRITER_ACTIVE` (63), `HAS_WAITERS` (62), `WRITER_WAITING` (61), and in the low 61 bits either the reader count or, with `WRITER_ACTIVE`, the writer's `Thread` address shifted right by 3 (`alignof(Thread) >= 8`). `m_writer` and `m_slow_lock` go: the queue's lock serialises the slow paths, as in `Mutex`.

Changes to `OwnedWaitQueue`, the mechanism:
- `INotifyRequeueHook::allow` takes the waiter and answers `Take`, `Skip` or `Stop` (now: a bool with no argument). `Skip` leaves a waiter in place and goes on.
- A waiter carries the `WaitMode` (`Exclusive`, `Shared`) its park says (Zircon: `BlockedReadLock` / `BlockedWriteLock` in the thread's state).

### Wake policy (as today, on one queue)
| release | wakes | the woken |
|---|---|---|
| writer's, readers queued | every queued reader, writers skipped | hold it already |
| writer's, only writers queued | the first writer in queue order | holds it already, and owns the queue |
| last reader's | the first writer in queue order | the same |

Linux counterpart: none inherits priority through a `rwsem`; PREEMPT_RT's `rwbase_rt` boosts the writer alone (from memory, not checked). Zircon counterpart: `BrwLockPi` in `zircon/kernel/kernel/brwlock.rs`: one `OwnedWaitQueue`, hand-off before the wake, the writer alone tracked. It differs in order: a writer at the head is woken alone, else the consecutive readers up to the first writer.

### States and operations
| state | `acquire_shared` | `acquire` | `release_shared` | `release` | destroy |
|---|---|---|---|---|---|
| S0 free | to S1 | to S3 | cannot happen: no holder (assert) | same | waits for the queue's lock to be free |
| S1 readers, none queued | S1, one more | parks: S2 | S1 or S0 | cannot happen: no writer (assert) | bug (assert) |
| S2 readers, a writer queued, no owner | parks: S2 | parks: S2 | S2; the last: S5 | cannot happen (assert) | bug |
| S3 writer, none queued | parks and names the owner: S4 | the same: S4 (the holder itself: assert) | cannot happen (assert) | S0 | bug |
| S4 writer, queued, it owns the queue | parks: its weight reaches the owner | the same | cannot happen (assert) | readers queued: S1 or S2; else S3 or S4 of the new writer | bug |
| S5 last holder gone, not yet handed over | parks: S5 | parks: S5 | cannot happen | cannot happen | bug |

S5 lasts from the last reader's decrement to its taking the queue's lock. Nobody can take the lock in it: a writer's fast path needs an all-zero word, its slow path parks when waiters are flagged, and `WRITER_WAITING` keeps readers out. Today's "take it if nobody holds it" goes, and with it repair item 1. `num_readers()` answers zero under `WRITER_ACTIVE`, the low bits being an address then.

### Concurrency
Order, one transaction, as `Mutex::take_or_park()`: the caller's PI lock, the queue's lock, the owner's chain; a wake then takes the woken threads' PI locks. A lock an older walk holds sends the attempt back with nothing written. Interrupts and preemption are off within an attempt.

A writer's release against a parking reader:

```text
releaser                                 reader
CAS writer -> 0 fails (HAS_WAITERS)
                                         queue lock; word says writer
queue lock (waits)                       flags, park, owner = releaser; unlock
choose, publish the word, wake, unlock
```

The other way round, the reader finds the word already saying readers and takes the lock without parking. The writer's address cannot be stale under the queue's lock: with `HAS_WAITERS` set it releases only through that lock.

A wake takes each woken reader's PI lock in turn, so a long batch backs off more often than `lock_for_notify_all()` does today. Not measured.

### Failure and undo
A park with no deadline and no interrupt cannot be refused (assert). A backoff happens before anything is written. The destructor waits for the queue's lock to be free, as `~Mutex()` does: a wake is made under it, and the woken thread may release by the fast path and destroy the lock.

## Alternatives considered
- **Two queues, both owned by the writer.** A wake would walk queue, owner and meet the owner's lock twice (`ASSERT(chain.cycle_at == nullptr)`); it needs a "two queues, one owner" operation. Rejected.
- **Only the writers' queue owned.** Waiting readers would pass nothing on: the `read-*` cases stay as they are. Rejected.
- **Zircon's order** (consecutive readers in queue order). Simpler hook (`Stop` alone), and it serves a heavy writer before lighter readers that arrived earlier. Predicted to give writers more turns (a third more in 2r-2w, half again in 6r-2w) at the cost of a third of 2r-2w's reads and a quarter of 6r-2w's, and in a closed loop two readers that once get a writer between them are not batched again. Not recommended.
- **Waking the writer to compete** (today, and `Mutex`'s choice against convoys, `docs/perf/261222/mutex-convoy.md`). Until the woken writer has run, the queue has no owner and nothing boosts it: a low writer at the head behind medium threads is the inversion this design is to end. It also leaves repair item 1. Its gain, a running writer reusing the lock, is what starves the woken one. Not recommended.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Order of wakes in the one queue | today's (readers all, then a writer); Zircon's (queue order) | today's | None | today's: the user asked for the implementation without naming either, 2026-12-23 |
| The woken writer | handed the lock; woken to compete | handed the lock | None | handed the lock, the same way |

## Testing and verification
- `kernel/tests/rwlock_pi_test.cpp`, written first and run against the old lock: the holder's inherited weight, the second hop through a `Mutex`, a woken writer that holds the lock before it has run (after a writer's release and after the last reader's), every reader let in; and a churn of eight threads that must leave no weight behind. A woken writer holding at the release is what ends repair item 1; no test of looping writers was added, the benchmark's `0r-2w` measuring that.
- `RwLockStress.*` on 1, 2, 4 and 8 CPUs; `Pi*` and `Mutex*` on a Fair build.
- `rwlock.bench` against the predictions in the report, its writers-only case (`0r-2w`) measured on the old lock first.
- Not verifiable here: cache-line costs on hardware.

## Open questions
- Short holds: hand-off makes every writer-to-writer turn a wake. Without spinning, today's lock parks there too, except when a running writer overtakes; no case measures a hold shorter than a wake.
