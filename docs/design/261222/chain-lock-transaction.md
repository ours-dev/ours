# chain-lock-transaction: chain locks taken only under a transaction, as in Zircon

**Date**: 2026-12-22
**Status**: Accepted

## Problem

`kconcurrent::ChainLockTransaction` has no caller: it locks a bare `concurrent::ChainLock`, while
the kernel locks `sync::ChainSpinLock`. So every user of the protocol writes it out by hand.

- Six retry loops draw `concurrent::ChainLockTokenGenerator::next()` themselves: four in
  `owned_wait_queue.cpp`, two in `mutex.cpp`. A token is then passed around as `held_token()`.
- The four in `owned_wait_queue.cpp` keep interrupts and preemption off across retries.
- Some sites take a second chain lock and only wait for it: `disown_all_queues()`
  (`docs/repairs/261215/kernel-sync.md` item 3 names the deadlock), and the parks of `Event`,
  `Semaphore`, `RwLock` and `WaitQueueBase::park_thread()`, which are safe only because a plain
  queue ends every chain.
- `concurrent::ChainLock::acquire_first_in_chain()` traps on an older holder (item 1 of the same
  file).

## Goals and non-goals

Goals:

- A chain lock is taken and released only while a transaction is active on the CPU, and takes its
  token from it. No call site sees a token.
- A call site writes one attempt. The framework owns the retry, the interrupt and preemption state,
  and the window between attempts.
- A thread that holds a chain lock and waits for another can always give way.
- The algorithm of the walks, propagation and wakes does not change.

Non-goals (deferred): waking backed-off CPUs through a conflict id (they keep spinning),
contention tracing, the thread-safety capability `chainlock_transaction_token`, `ChainLockable`,
repair item 2 (the shared token counter). Fair is not touched.

## Design

### Objects

| Object | Owns | Keeps | Never does |
|---|---|---|---|
| `concurrent::ChainLock<T>` | the state word | the word is 0 or the token of its holder | draws a token, touches interrupts |
| `concurrent::ChainLockTransaction<D>` (CRTP) | token, locks held, finalized flag, the generator | one token from construction to destruction; no acquire after `finalize()` until `restart()`; 0 locks at destruction and at back-off | knows the CPU or interrupts |
| `concurrent::ChainLockGuard<T>` | one acquisition inside a transaction | releases what it acquired | starts a transaction |
| `kconcurrent::ChainLockTransaction` | the per-CPU active slot, the state savers | at most one active per CPU; interrupts off while active | decides what to lock |
| `sync::ChainSpinLock` | a `ChainLock` and the holder CPU | counts as a spin lock held; `release()` is checked by CPU and by token | draws a token |

Zircon counterparts: `concurrent::ChainLock`, `concurrent::ChainLockTransaction::UntilDone()`,
`ChainLockGuard`, `::ChainLockTransaction` with its `StateSaver`s, `SingleChainLockGuard`.

### The two ways to hold a chain lock

One lock, nothing else: `Guard<sync::ChainSpinLock, IrqSave...>`, unchanged at the call site. The
lock policy's `State` holds the saved interrupt state and a transaction, built in place before the
acquire, finalized after it and destroyed after the release. It waits for any holder. This is `SingleChainLockGuard`.

More than one lock: `until_done`. The attempt returns a value or `Action::Backoff`.

```cpp
return ChainLockTransaction::until_done(IrqSaveAndPreemptDisable, [&] -> Result<Status> {
    ChainLockGuard guard{queue_lock};          // first lock: waits
    if (!take_rest()) {                        // acquire_or_backoff()
        return Action::Backoff;                // everything released by now
    }
    ChainLockTransaction::finalize();          // the set is complete; writing starts
    mutate();
    return Status::Ok;
});
```

On `Backoff` the state saver unregisters the transaction, restores interrupts and preemption, spins
once, saves them again and registers the same transaction, so the token is kept.

There is no nesting: constructing a transaction while one is active asserts. So a `Guard` inside a
`Guard` on two chain locks is no longer possible, and every such site becomes `until_done`.

### Sites that change

| Site | Today | Becomes |
|---|---|---|
| `assign_owner`, `wake_threads`, both `park_and_assign_owner` | hand loop | `until_done` |
| `Mutex::take_or_park`, the release slow path | hand token | `until_done`; a `give_way()` retry is `Backoff`, going back to spinning ends the transaction |
| `Event::wait_etc`, `Semaphore` wait, `RwLock` slow paths, `WaitQueueBase::park_thread`, `disown_all_queues` | two nested Guards | `until_done`, the second lock with back-off |
| `override_thread_base_profile`, `suspend_or_kill`, `handle_timeout` | one lock, then a walk under its token | `until_done` |
| `sleep_etc` timer handler, `trylock_or_cancel` users | `try_acquire` with no transaction | inside `until_done` |
| every other `Guard` on a PI or queue lock | Guard | unchanged |

The park happens inside the attempt, after `finalize()`, with only the running thread's PI lock
held.

### Across a context switch

A switch takes no PI lock and carries none: a thread's `on_cpu` keeps its stack to one CPU. What
crosses a switch is the per-CPU slot, which follows a thread that blocks inside a transaction:

```text
switch_context (entry: the run queue lock, and curr's PI lock if curr blocks)
  release the run queue lock; release curr's PI lock
  saved = set_aside()                           the slot is empty
  switch
---- on the incoming thread's stack ----
  complete_context_switch()                     the slot is still empty
  put_back(saved)                               its own transaction and token
  restart(); curr.acquire_first_in_chain(); finalize()      only if it blocked
first run (trampoline_handoff)
  complete_context_switch()
```

A preempted thread is in no transaction, so `set_aside()` finds none. The reserved tokens of
`concurrent::ChainLockTransaction`, made for a lock held across a switch, have no user in the
kernel: the reserved rows below describe the library.

### States and operations

One lock, asked by a transaction with token `T`:

| Word | first lock (Guard) | `acquire_or_backoff` | `try_acquire` | `release` |
|---|---|---|---|---|
| free | taken | taken | taken | cannot happen: CPU and token check |
| younger than T | spin | spin | false | cannot happen: same |
| older than T | spin | `Backoff` | false | cannot happen: same |
| reserved (a reschedule) | spin | `Backoff` | false | cannot happen: same |
| T | trap: cycle | `Cycle`, reported to the walk | false | freed |

A transaction on a CPU:

| State | construct | acquire | `finalize` | back off | `restart` | save for a switch | destroy |
|---|---|---|---|---|---|---|---|
| none active | becomes open | assert | assert | cannot happen: no attempt runs | assert | assert | cannot happen: no object |
| open | assert: nesting | allowed | becomes finalized | 0 locks required | assert | swaps token, stays open | 0 locks required |
| finalized | assert: nesting | assert | assert | assert | becomes open | swaps token | 0 locks required |
| swapped (reserved token) | assert: nesting | allowed if open | allowed | cannot happen: the handoff does not back off | allowed | assert: already reserved | cannot happen: restored first |

### Concurrency

- A transaction is per-CPU data touched only by its CPU with interrupts off, so it takes no lock.
- The order stays: the thread's PI lock, the queue's, then the chain (a walk's direction; the
  departure from Zircon chosen on 2026-12-16).
- `m_slow_lock` of `RwLock` stays between the PI lock and the queue lock, and is released by scope
  on `Backoff`.
- `Waiting::Never` and the wake's rule for waiters' locks stay as they are.
- Code between attempts runs with the caller's interrupt state and can be preempted. Each attempt
  reads the queue, owner and thread state again; the six loops already do.

### Failure and undo

| Failure | State left |
|---|---|
| back-off | no lock held, nothing written (acquire after `finalize()` asserts) |
| cycle | as today: refused with `BadState`, or the walk stops there |
| timer cancelled while its handler tries the lock | attempt returns done, no lock held |
| deadline passed or signal pending at park | attempt returns the status, scoped guards release |

No step allocates. `suspend_or_kill()` writes the signal bits before the walk, under the PI lock;
the write is the same on every attempt.

### Libraries and order of landing

`system/lib/concurrent` (submodule) gets `chain_lock.hpp`
(templated), `chain_lock_transaction.hpp` and `chain_lock_guard.hpp`, tested on the host with a
fake environment. `kernel/lib/kconcurrent` gets the specialization. `ChainSpinLock` stays in
`ours/sync`. The preemption saver uses `spinlock::priv`, so `kconcurrent` does not depend on
`Thread`.

## Alternatives considered

- **Keep the lock explicit about tokens and add `until_done` over `ChainSpinLock`.** Much smaller:
  no per-CPU slot, no change to the scheduler or to nested Guards. Rejected on 2026-12-22 in favour
  of following Zircon: tokens stay threaded by hand and a `Guard` lock is not accounted for.
- **A second Guard joins the active transaction** instead of asserting. Nested sites need no edit.
  Rejected: the joined Guard can only wait, so "a holder can give way" would not hold.
- **Swap only the per-CPU pointer at a switch**, without reserved tokens. Safe for the reason it is
  safe today (`next` ends its chain). Not chosen: the walks then spin on a lock that is in a switch.
  With no PI lock held across a switch no lock is in one, and the switch does this (2026-12-23).

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Lock knows the transaction (`ChainLock<T>`) | yes / no | yes | — | yes, 2026-12-22 |
| Change the generic scheduler (`scheduler.cpp`: reschedule, pick, switch completion, trampoline) | Zircon handoff with reserved tokens / pointer swap only | handoff | — | handoff, 2026-12-22 |
| Nested Guard sites | convert to `until_done` / let a Guard join | convert | — | convert, 2026-12-22 |
| PI locks across a switch | the handoff above / `on_cpu`, none held | `on_cpu` | — | `on_cpu`, 2026-12-23, over the handoff |

## Testing and verification

- Host: `chain_lock_test` against a fake transaction; new cases for first-lock-on-older-holder,
  `until_done` keeping its token, reserved tokens outranking drawn ones.
- Kernel: `pi_chain_test` and `wait_queue_test` hold locks under two tokens on one CPU, which the
  slot forbids. A test-only access class (`concurrent::ChainLockTestAccess`) draws a token and
  writes it into a lock. The call sites in the tests change; what they assert does not.
- New: a test that reschedules while a walk wants the running thread's PI lock.
- `verify` (build, both images in QEMU) after each step. Lockdep no longer records the edges of the
  second lock at the converted sites.
- Not verifiable here: the arbitration on real hardware, the cost of the extra per-CPU writes.

## Open questions

- Whether `Waiting::Never` is still needed, with no PI lock held across a switch. Not part of this
  change.
