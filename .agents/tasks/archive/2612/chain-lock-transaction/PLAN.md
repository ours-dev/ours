# chain-lock-transaction: seven commits from hand-written retry loops to Zircon's transactions

**Date**: 2026-12-22
**Status**: Implemented

## Request

Refactor the chain locks after Zircon, as `docs/design/261222/chain-lock-transaction.md`
(`DESIGN.md` below, accepted 2026-12-22) says. Scope ends at
the deferred items listed there. Fair is not touched.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Change the generic scheduler at the context switch | Zircon handoff / pointer swap | handoff | — | handoff, 2026-12-22 |
| Nested Guard sites | `until_done` / join | `until_done` | — | `until_done`, 2026-12-22 |
| The uncommitted comment edits in `system/lib/concurrent` | commit them first, alone / leave them uncommitted | commit them first, finishing the cut sentence in the test's header | — | |

## Steps

Every step builds, passes `boot_check.py` (host tests, both images, `ktest sel=all`) and is one
commit. Work is on `feat/chain-lock-transaction`, branched from `baseline/20260824`. A commit in
the submodule comes with its gitlink bump.

The order keeps every commit correct by itself: the sites that would nest are converted before a
Guard starts a transaction, and the handoff lands with the first park inside one.

1. **The first lock of a walk waits for an older holder** (repair item 1).
   - First: a host test that holds a lock under token 1 and calls `acquire_first_in_chain()` under
     token 2; it traps today.
   - Then: spin on `Retry` and `Backoff`, trap on `Cycle`. `ChainSpinLock` calls it.
   - Commit: `fix(concurrent): the first lock of a walk waits for any holder`.
2. **The transaction and guard in the library.** Additive: the lock still takes its token.
   - First: `chain_lock_transaction_test` on a fake environment: a back-off keeps the token and
     restores the saved state; reserved tokens outrank drawn ones; the generator starts above them.
   - Then: `chain_lock_transaction.hpp` (CRTP, `until_done`, `finalize`, `restart`, accounting)
     and `chain_lock_guard.hpp`.
   - Commit: `feat(concurrent): chain lock transactions`.
3. **The kernel's transaction.** `kconcurrent` is rewritten on step 2; the old class had no caller.
   - First: a `ktest` in which an attempt backs off once: between the attempts interrupts are as
     the caller had them and no transaction is active; the token is the same.
   - Then: the per-CPU slot and the savers `None`, `IrqSave`, `IrqSaveAndPreemptDisable`.
   - Commit: `refactor(kconcurrent): the transaction runs the retry`.
4. **The sites that do not park become `until_done`**: `assign_owner`, `wake_threads`, the mutex's
   release, `override_thread_base_profile`, `disown_all_queues`, `suspend_or_kill`,
   `handle_timeout`.
   - First: a `ktest` in which an older walk holds an owned queue and wants the PI lock of a thread
     in `disown_all_queues()`. It must finish; today both wait. Bounded, so it fails and does not
     hang.
   - Then: convert. Tokens still passed by hand from `transaction.token()`.
   - Commit: `refactor(sched): walks that do not park run as transactions`.
5. **The handoff, and the sites that park**: `Mutex::take_or_park`, both
   `park_and_assign_owner`, `Event`, `Semaphore`, `RwLock`, `WaitQueueBase::park_thread`.
   - First: a `ktest` in which a thread parks inside a transaction and another transaction runs on
     that CPU; and a walk that meets the lock of a rescheduling thread is told to back off.
   - Then: `save_and_use_reserved_token()` and `restore()` in the library's transaction, used in
     `reschedule_common()`, `complete_context_switch()` and
     `trampoline_handoff()`. A reschedule entered with no transaction is left as it is today.
   - Commit: `feat(sched): a chain lock transaction crosses a context switch`.
   - Done 2026-12-23, with two deviations from `DESIGN.md`: the incoming thread's PI lock is not
     counted in the transaction (no `restart()` across the switch), and a first run has no bare
     transaction. Step 7 must count it, or release it without the count, when `release()` starts
     noting on the active transaction.

6. **A Guard is a transaction.**
   - First: a `ktest` that finds an active transaction inside a `Guard` on a PI lock, and none
     after it.
   - Then: the lock policy's `State` holds the transaction; `release()` checks the token; the
     timer handler of `sleep_etc` moves inside one; step 5's "no transaction" case is removed and
     becomes an assertion.
   - Commit: `refactor(sync): every chain lock is held under a transaction`.
   - Done 2026-12-23. `ChainSpinLock::acquire()` and `try_acquire()` without a token remain, called
     by tests only; step 7 removes them.
7. **The lock takes its token from the transaction**: `ChainLock<Transaction>`.
   - First: the test access class that writes a chosen token, and `pi_chain_test`,
     `wait_queue_test` and `chain_spin_lock_test` moved onto it.
   - Then: the token parameters and `held_token()` plumbing go; the generator becomes private.
     Close repair items 1 and 3's deadlock note, write `docs/changes/` entries, update
     `kernel-design`'s `references/task.md`.
   - Commit: `refactor(concurrent): a chain lock knows its transaction`.

## Files

- `system/lib/concurrent/include/concurrent/`: `chain_lock.hpp` changed;
  `chain_lock_transaction.hpp`, `chain_lock_guard.hpp` new. Its `test/` and `BUILD.gn` changed.
- `kernel/lib/kconcurrent/`: header and source rewritten.
- `kernel/include/ours/sync/chain_spin_lock.hpp`, `kernel/kernel/sync/`: `chain_spin_lock.cpp`,
  `mutex.cpp`, `event.cpp`, `semaphore.cpp`, `rwlock.cpp`.
- `kernel/kernel/task/`: `owned_wait_queue.cpp`, `wait_queue_base.cpp`, `thread.cpp`,
  `scheduler.cpp`, and their headers.
- `kernel/kernel/time/timer.cpp`.
- `kernel/tests/`: the three named above and one new file.
- `docs/repairs/261215/kernel-sync.md`, `docs/changes/`,
  `.claude/skills/kernel-design/references/task.md`.

## Test plan

- Each step: its new test fails before the change and passes after.
- Each step: `python3 .agents/skills/verify/scripts/boot_check.py`; expected: `dbg` and `rel`
  pass, `host-tests` and `ktest` pass. Run once before step 1 to know the baseline.
- After steps 5 and 6, repeated boots and `SMP=4`: the handoff is a race, and one boot shows
  little.
- The working tree holds another task's uncommitted files (`keyboard-input`). No step stages them.
   - Done 2026-12-23. The count DESIGN.md gives each side of a switch (2 locks) is kept by the
     locks, so step 5's two deviations are gone: `restart()` opens the set for the incoming lock, and
     a first run makes a transaction that holds the two. `chain_lock_test` uses
     `ChainLockTestAccess` for its second holder. Repair item 1 and the deadlock of item 3 were
     already gone from `docs/repairs/261215/kernel-sync.md`.
