# kernel changes

## Title: guards that protect nothing, or repeat the enclosing one, are gone (T-0092) (2027-01-01)

**Files**
- `kernel/include/ours/time/tick_device.hpp`, `kernel/mm/vm_aspace.cpp`, `kernel/lib/ktest/src/runner.cpp`, `kernel/mm/object_cache.cpp`: an `AutoInterruptDisabler` removed
- `kernel/kernel/task/scheduler.cpp`: `Puller::pull_from()`
- `kernel/arch/x86/kernel/io_bitmap.cpp`, `kernel/kernel/task/ipi_service.cpp`, `kernel/kernel/time/timer_queue.cpp`, `kernel/mm/pm_zone.cpp`: 11 spin locks taken with `NoIrqSave`

**Symptom**
None. Each cost a few instructions, and told the reader of a danger that is not there.

**Cause**
Three kinds.

**Change**

| Kind | Where | Now |
|---|---|---|
| Interrupts off around one instruction | `TickDevice::Current::is_mode_oneshot()` and `is_mode_periodic()`, the two reads of `SpinLock::num_held_cpu()` | the read alone |
| Interrupts off for an object with no other user | the teardown of a `MemCache`'s per-CPU slabs | nothing |
| A state the enclosing scope has saved | `pull_from()`, called only inside `Scheduler::balance()`, which holds preemption off | an assertion |
| | 11 spin locks in a function that has interrupts off already | `NoIrqSave`, which asserts it |

The reads of `num_held_cpu()` needed the guard until 11b524a0c: the count was found in two steps, and a thread moved between them read another CPU's.

**Reference**
Linux's `this_cpu_read()` needs no `preempt_disable()` around it, and `spin_lock()` is what it takes inside `local_irq_save()`.

**Verification**
`./ours commit` ran the checks, the host tests, both boots and the kernel tests of the files changed. `num_held_cpu()` is one `%gs` load in the release image.

**Deliberately not done**
- Six PI lock guards in `thread.cpp` repeat the enclosing state too. A `ChainSpinLock` declares no policy for `NoIrqSave`, so they cannot say so until it does.
- `IpiService::handle_generic()` keeps `IrqSave`, as its comment asks.
- The guards of the tests and benches were not reviewed.

**How it was found**
A script listed every guard inside the scope of another, every one whose scope is a statement or two, and every one after an assertion that interrupts are off. Each was then read with its callers.

**The user's prediction**
The user expected to find guards that earlier sessions had added for nothing.

**Three questions you should be able to answer**
1. Why may `num_held_cpu()` be read with interrupts on, and `CpuLocal::access()` not?
2. In `Thread::Current::sleep_etc()` interrupts are off and preemption is held off as well. What would go wrong without the second?
3. `MemoryReclaimer::Pause` takes a lock and does nothing under it. Why is that guard needed?

## Title: one Guard for every lock: RunQueueGuard and ZoneGuard are gone (T-0093) (2027-01-01)

**Files**
- `kernel/include/ours/task/scheduler.hpp`: `RunQueueGuard`, and the comment of `update_runtime()`
- `kernel/kernel/task/scheduler.cpp`, `scheduler_impl.hpp`, `scheduler_pi.cpp`, `kernel/tests/scheduler_test_access.hpp`: its 15 uses
- `kernel/mm/pm_zone.cpp`: `ZoneGuard`, with its 7 uses; the reason for the option moved to the lock in `pm_zone.hpp`
- `.agents/skills/language/modern-cpp-development/references/vocabulary.md`: the rule

**Symptom**
The run queue lock was taken in two ways, 8 kernel sites each, and only the type's name said which of them charges the running thread.

**Cause**
A step that is not locking, the charge, was put in a lock's guard. That made a second guard type, with its own constructors, deduction guides and `unguard()`, to be changed whenever `Guard` is.

**Change**

```cpp
// before
RunQueueGuard guard{self, sync::NoIrqSave};

// after
Guard guard{self.get_lock(), sync::NoIrqSave};
self.update_runtime();
```

The function given to `with_thread_rq()` and `with_target_rq()` gets the `Scheduler` and not a guard, which it only asked for its scheduler. Every site that charged still does, at the same point.

**Reference**
Linux writes `rq_lock(rq, &rf); update_rq_clock(rq);`.

**Verification**
`./ours commit` ran the checks, the host tests, both boots and the kernel tests of the files changed.

**Deliberately not done**
- `SharedGuard` stays: making it an option of `Guard` changes lockdep's interface.
- `ChainGuard`, `ScopedGuard`, `IrqRcuReadGuard` and `MemoryWatchdog::Hold` stay. The first may be refused its lock, the second sorts several, the third takes none, and the last wakes a thread after it lets go.
- A scope that forgets the charge is caught by `is_current_charged()` in a debug build, where it queues or dequeues a thread. One that only reads `m_clock` is not.

**How it was found**
The user refused a guard of a module's own.

**The user's prediction**
One `Guard` keeps changes to the interface small.

**Three questions you should be able to answer**
1. Why does `reschedule_common()` call `unguard()` and not `unlock()`?
2. Why must `update_runtime()` come before a thread's profile changes?
3. Which locks of the run queue are taken without a charge, and why is that right?

## Title: a PI lock is held with NoIrqSave where interrupts are off already (T-0096) (2027-01-01)

**Files**
- `kernel/include/ours/sync/chain_spin_lock.hpp`: the policy for `NoIrqSave`
- `kernel/kernel/task/thread.cpp`: six guards, in `sleep_etc()`, `do_suspend()` (two), `process_pending_work()` and `exit()` (two)
- `kernel/tests/chain_spin_lock_test.cpp`: `ACallerWithInterruptsOffSavesNothing`

**Symptom**
The six saved interrupts and preemption a second time, inside a scope that had interrupts off.

**Cause**
`ChainSpinLock` declared no policy for `NoIrqSave`. The transaction's `StateSaver<NoIrqSave>` was there, but no Guard could reach it.

**Change**
The policy is declared, and the six use it. It asserts in a debug build that interrupts are off.

In five of them an `AutoInterruptDisabler` and an `AutoPreemptDisabler` cover the guard. `process_pending_work()` has interrupts off and preemption on. Its guard only clears a bit and copies a request: it wakes nobody, and with interrupts off nothing preempts it. A reschedule that became due is taken at the top of its loop, which asks `should_preempt()`, and no longer where the guard ends.

**Reference**
Zircon's chain lock transactions have `NoIrqSave` beside `IrqSave` for the same callers.

**Verification**
The new test did not compile before the policy. `./ours commit` ran the checks, the host tests, both boots and the kernel tests of the files changed.

**Deliberately not done**
`request_stack_sample()` keeps `IrqSaveAndPreemptDisable`: nothing in it asserts that its caller has interrupts off.

**How it was found**
By the search for redundant guards (T-0092), which could not remove these for want of the policy.

**The user's prediction**
None was asked for.

**Three questions you should be able to answer**
1. Why does `do_suspend()` turn interrupts off itself, and not leave it to the guard?
2. What does the guard still do when it saves nothing?
3. Why must preemption come back on only after the transaction is over?

## Title: sync::ChainSpinLock is named sync::ChainLock (2027-01-01)

**Files**
- `kernel/include/ours/sync/chain_lock.hpp`, `kernel/kernel/sync/chain_lock.cpp`, `kernel/tests/chain_lock_test.cpp`, `kernel/tests/chain_lock_test_access.hpp`: were `chain_spin_lock*`
- its users in `kernel/`, and the test suite `ChainLock` in `build/test_scopes.json`
- `tools/ours/monitor/runtime.py`, `tools/ours/emu/lldb_ours.py`: they find the lock in the debug information by its name

**Symptom**
None. The lock was the one name of its family with `Spin` in it: `ChainGuard`, `ChainLockGuard` and `ChainLockTransaction` have none.

**Cause**
It was named for what it does while it waits. The kernel has one kind of chain lock, so the word told it from nothing.

**Change**
A rename, of the type and its files. That it spins, and counts as a spin lock held, is in its comment.

`concurrent::ChainLock<Transaction>` keeps its name. It is the token and the rule for backing off; `sync::ChainLock` holds one, records the CPU that has it and counts it. The kernel writes the library's with its namespace everywhere.

**Reference**
The user's decision.

**Verification**
Apart from the name, the C++ diff is line breaks. The monitor's layout reader finds `m_holder` in the built dbg and rel images, and not the library's type of the same name. `./ours commit` ran the checks, the host tests, both boots and the kernel tests of the files changed.

**Deliberately not done**
Change records and task documents written before keep the old name.

**How it was found**
The user asked for the shorter name.

**The user's prediction**
None was asked for.

**Three questions you should be able to answer**
1. What does `sync::ChainLock` add to the `concurrent::ChainLock` it holds?
2. Why does the kernel's lock count among the spin locks held?
3. How does the monitor tell the two types apart?

## Title: a basic lock policy to build a lock's Guard from (T-0098) (2027-01-01)

**Files**
- `kernel/include/ours/sync/basic_lock_policy.hpp`, `kernel/kernel/sync/basic_lock_policy.cpp` (new): `CpuState`, `BasicLockPolicy`, and the `NoIrqSave` option, which was in `spin_lock.hpp`
- `kernel/include/ours/sync/spin_lock.hpp`, `local_lock.hpp`, `mutex.hpp`, `rwlock.hpp`: their eight policies are gone
- `kernel/lib/kconcurrent/include/kconcurrent/chain_lock_transaction.hpp`: one `StateSaver` for three
- `kernel/tests/basic_lock_policy_test.cpp` (new)
- `.agents/skills/language/modern-cpp-development/references/vocabulary.md`: that the template is optional

**Symptom**
None. Saving interrupts was written out five times, and the order in which preemption and interrupts come back twice.

**Cause**
Each lock wrote its whole policy. What belongs to the lock and what belongs to the option were not apart.

**Change**
`CpuState<Option>` saves and restores what an option changes of the CPU. `BasicLockPolicy<Lock, Option>` holds a lock with it, and turns interrupts off to record the lock when the option leaves them on. A lock declares it for each option it allows.

The template is optional. `ChainLock` keeps the policy of its own, which begins a transaction, and its `StateSaver` saves through `CpuState`. An attempt under an option that leaves interrupts on is refused by a `static_assert`; before, it had no `StateSaver` to name.

**Reference**
The user's design: an optional basic template, with room for a lock to write its own. Zircon also has a policy for each lock and option, with a state the lock chooses.

**Verification**
The new test holds a lock that writes down the CPU's state when it is acquired and released, once for each option. `./ours commit` ran the checks, the host tests, both boots and the kernel tests of the files changed.

**Deliberately not done**
- No test shows that preemption comes back before interrupts. The order is in one place now, with its reason.
- `SpinLock::acquire_irq_save()` keeps its own two calls: it is for a caller that has no Guard.

**How it was found**
By comparing the policies of the locks while options became values. A design review had listed it as CORE-18.

**The user's prediction**
None was asked for.

**Three questions you should be able to answer**
1. Why must `CpuState` have no destructor?
2. Why does a `Mutex`'s policy turn interrupts off for a moment, and a `SpinLock`'s with `IrqSave` not?
3. What does a `ChainLock` need that `BasicLockPolicy` does not give it?

## Title: next_in_pi_chain() leaves the header, and a wait queue says who owns it (T-0099) (2027-01-01)

**Files**
- `kernel/include/ours/task/wait_queue_base.hpp`, `kernel/kernel/task/wait_queue_base.cpp`: `owner()`
- `kernel/include/ours/task/owned_wait_queue.hpp`, `kernel/kernel/task/owned_wait_queue.cpp`: both forms of `next_in_pi_chain()` are functions of the `.cpp`
- `kernel/tests/pi_chain_test.cpp`: `OnlyAnOwnedQueueHasAnOwner`
- `.agents/skills/language/modern-cpp-development/references/conventions.md`: the rule

**Symptom**
None. The header of `OwnedWaitQueue` declared two private functions that its own `.cpp` alone calls.

**Cause**
The step from a queue to its owner reads a private member, and no interface gave the answer, so the step was made a member itself.

**Change**
`WaitQueueBase::owner()` answers for every queue: null for a plain `WaitQueue`. It requires the queue's lock, and a debug build asserts it, which the walks' exemption from the thread-safety analysis would otherwise hide. With it, both steps of a walk are functions in the anonymous namespace of `owned_wait_queue.cpp`.

The rule is now in the conventions: a helper that one `.cpp` alone uses is in that file's anonymous namespace, and not in the header.

**Reference**
The user's decision.

**Verification**
The new test reads the owner of a plain queue, and of an owned one before, while and after it has one. `./ours commit` ran the checks, the host tests, both boots and the kernel tests of the files changed.

**Deliberately not done**
`walk_holds()`, `unlock_chain_from()`, `ipv_is_the_waiters_sum()` and `inherited_is_the_owned_sum()` are still private members that only the `.cpp` uses.

**How it was found**
The user read the two functions and asked why they were in the header.

**The user's prediction**
None was asked for. The user asked whether a plain queue can be in a chain: it can, as its last node.

**Three questions you should be able to answer**
1. Why can a plain `WaitQueue` only be the last node of a chain?
2. Why must the queue's lock be held to read its owner?
3. Why does `owner()` assert the lock as well as declare it?

## Title: the other four helpers of OwnedWaitQueue leave its header (T-0100) (2027-01-01)

**Files**
- `kernel/include/ours/task/owned_wait_queue.hpp`, `kernel/kernel/task/owned_wait_queue.cpp`

**Symptom**
None. `walk_holds()`, `unlock_chain_from()`, `ipv_is_the_waiters_sum()` and `inherited_is_the_owned_sum()` were private members that one `.cpp` used.

**Cause**
As for `next_in_pi_chain()` (T-0099). The two sums were members because they read private members, and were two copies of one calculation.

**Change**
All are functions in the anonymous namespace of the `.cpp`, and no interface was made public for it.
- `walk_holds()` moved as it was.
- `unlock_chain_from()` moved with the release it calls, `unlock_chain_after()`. The member `unlock_pi_chain_common()` stays, for `WaitQueueBase` and the tests, and calls that.
- `is_sum_of()` is the two sums in one. The propagation, which may read the members, hands it the total, the sources, and what each source adds.

**Reference**
The user's decision.

**Verification**
With the answer of `is_sum_of()` turned round, the debug build stops in the first propagation, so the check runs. `./ours commit` ran the checks, the host tests, both boots and the kernel tests of the files changed.

**Deliberately not done**
`park_give_ways()`, `walks_ended_by_a_wake()` and `profile_of()` stay members: the tests call them.

**How it was found**
By looking for more of the same after T-0099.

**The user's prediction**
None was asked for.

**Three questions you should be able to answer**
1. Why can `is_sum_of()` be outside the class while the lambdas given to it read private members?
2. Why does a waiter without an edge add nothing to its queue's sum?
3. Why does `unlock_pi_chain_common()` stay a member?
