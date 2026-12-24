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
