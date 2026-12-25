# kernel-sync changes

## One name for a chain lock held in a transaction (2026-12-24)

**Files**
- `kernel/include/ours/sync/chain_spin_lock.hpp` — `sync::ChainGuard`.
- `kernel/kernel/sync`, `kernel/kernel/task`, `kernel/kernel/time`, `timer.hpp`,
  one test — the local declarations go.
- `system/lib/concurrent` `chain_lock.hpp`, `wait_queue_base.cpp` — comments.

**Symptom**
None. `kconcurrent::ChainLockGuard<sync::ChainSpinLock>` was given a local name
eight times, or spelled out. A comment of the library began mid-sentence, and the
one on `handle_timeout()` named a caller that no longer exists.

**Cause**
The alias was declared where it was first needed. The comments were not read
again when the text around them moved.

**Change**
`sync::ChainGuard` sits beside `ChainSpinLock`, and its users take it from there.
The two comments, and the one `gen_api_docs.py` reported on `detail::require`,
are rewritten. No behaviour changes.

**Reference**
None.

**Verification**
`./ours test` on the branch.

**Deliberately not done**
The other findings of
`.agents/tasks/chain-lock-design-review/REVIEW.md`.

**How it was found**
That review.

**The user's prediction**
None.

**Three questions you should be able to answer**
None.

## A park takes the check that decides it (2026-12-24)

**Files**
- `kernel/include/ours/task/wait_queue_base.hpp`, `wait_queue_base.cpp` —
  `ParkCheck`; `park_thread()` takes one.
- `kernel/include/ours/task/wait_queue.hpp` — the two halves of a park are no
  longer exported.
- `kernel/kernel/sync/event.cpp`, `semaphore.cpp` — the waits are a check.
- `kernel/kernel/task/owned_wait_queue.cpp` — the park that names no owner is
  `park_thread()`.
- `kernel/tests` — two tests of the check, and `WaitQueueTestAccess` for the one
  test that stands between the halves.

**Symptom**
None. The blocking protocol (both locks, back off, finalize, enqueue, unlock,
park) was written out four times.

**Cause**
`park_thread()` had no place for a waiter to look at its condition under the
queue's lock, so each waiter with a condition ran the protocol itself, and had to
know the lock order.

**Change**
`park_thread()` calls the check under both locks. What it answers ends the wait
without a park; an empty answer parks. `Event` and `Semaphore` hold no lock code
for a wait. No behaviour changes, except that the park naming no owner is no
longer counted in `park_give_ways()`; no test read the count through it.

**Reference**
None.

**Verification**
`WaitQueue.AParkWhoseCheckAnswersDoesNotPark` and
`WaitQueue.AParkWhoseCheckAnswersNothingParks`, which did not compile before the
change. `./ours test` on the branch.

**Deliberately not done**
`Mutex` and `RwLock` keep their own attempts: they assign an owner between the
check and the park. The other findings of
`.agents/tasks/chain-lock-design-review/REVIEW.md`.

**How it was found**
That review, finding M1.

**The user's prediction**
None.

**Three questions you should be able to answer**
None.
