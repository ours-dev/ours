# kernel changes

## Title: a lock is taken and let go through lockdep::Lock itself (T-0102) (2027-01-02)

**Files**
- `system/lib/lockdep/include/lockdep/lock_class.hpp`, `system/lib/lockdep/test/smoke.cpp`, `system/lib/lockdep/docs/interface.md`
- `kernel/arch/x86/kernel/time/hpet.cpp`, `kernel/kernel/task/scheduler.cpp`, `kernel/kernel/task/wait_queue_base.cpp`
- `kernel/tests/chain_lock_test.cpp`, `kernel/tests/handoff_test.cpp`

**Symptom**
Code that lets go of a lock it holds without a `Guard` wrote `get_lock().lock().release()`.

**Cause**
`lockdep::Lock` forwarded only `assert_held()` to the lock in it.

**Change**
`lockdep::Lock` has `acquire()`, `try_acquire()` and `release()`, each there only if the lock in it has one; `try_acquire()` only if it answers `bool`. The seven calls that went through `lock()` use them: `get_lock().release()`. What runs is the same call, so lockdep records nothing, as before. Only a `Guard` records.

**Reference**
The user's decision.

**Verification**
lockdep's own tests, with a new one: `taken_without_a_guard` takes, tries and lets go of a lock, and finds nothing recorded. The checks, the host tests, both boots and the kernel tests of the files changed.

**Deliberately not done**
`ChainLock` has no `acquire()`, and its `try_acquire()` answers a `Result`, so a PI lock has only `release()` here. Its `acquire_in_chain()` and the like, `is_held()` and `holder()` still go through `lock()`.

**How it was found**
The user pointed at the spelling.

**The user's prediction**
None was asked for.

**Three questions you should be able to answer**
1. Why does `Lock::release()` not tell lockdep, and what would go wrong if it let go of a lock a `Guard` holds?
2. Why does `switch_context()` let go of the run queue lock by hand and not with a `Guard`?
3. What does the thread-safety analysis ask of a caller of `try_acquire()`?
