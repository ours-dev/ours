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

## Title: the Dpc that frees a thread is on its stack, and every thread ends in its own exit() (T-0105) (2027-01-02)

**Files**
- `kernel/include/ours/task/thread.hpp`, `kernel/kernel/task/thread.cpp`
- `kernel/tests/thread_life_test.cpp`
- `.agents/skills/kernel-design/references/task.md`

**Symptom**
Every thread carried a `Dpc`, `m_reap_dpc`, that only a detached one uses, and the header declared its callback `reap()`. A thread killed before its start was marked Dead by `kill()` and never went through `exit()`, so a user thread could not be killed then: a debug assertion stopped it, as its callbacks would not have been told.

**Cause**
- T-0070 moved the `Dpc` off the stack because the queue read a `Dpc` after its callback had freed it. The same change added `DpcRunner::release()`, after which the queue does not read it, so the move was not needed.
- T-0072 made `kill()` mark an unstarted thread Dead because a started one ran its entry. The same change made the trampoline look at the signals ahead of the entry, which is enough.

**Change**
- `exit()` makes the `Dpc` on its stack and queues it ahead of the last switch. Its callback calls `release()`, then `destroy()`. `m_reap_dpc` and `reap()` are gone.
- `kill()` of an unstarted thread sets the signal and starts it. `SuspendOrKillResult` is a `bool` again.
- `let_go_after_exit()` only tells the joiner, and only the switch calls it.
- `suspend()` of an unstarted thread still does not start it.

A caller sees one difference: an unstarted thread is not Dead yet when `kill()` returns. It is once it has been scheduled.

**Reference**
The user's decision. Zircon frees a detached thread through a `Dpc` on the exiting thread's stack, and starts a thread that is killed in `THREAD_INITIAL`.

**Verification**
`ThreadLife.AUserThreadKilledBeforeItStartsTellsItsCallbacks` is new: killed before its start, a user thread's callbacks are told of the exit and then that it is freed, and its entry does not run. Before the change it hit the assertion. `./ours commit` ran the checks, the host tests, both boots and the kernel tests of the files changed.

**Deliberately not done**
`join()` is still told by the switch and not by a `Dpc`: a CPU's `Dpc` workers are threads that are joined too.

**How it was found**
The user asked why `m_reap_dpc` was not on the stack, and when it had stopped being there.

**The user's prediction**
None was asked for.

**Three questions you should be able to answer**
1. What would go wrong if the callback called `destroy()` without `release()`?
2. Why can the worker not run the callback while the thread is still on its stack?
3. Why may a kill start a thread, when a suspend may not?
