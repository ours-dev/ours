# kernel-task changes


## Title: a thread is on its own stack, is known by its callbacks, and gives up what it owns before it is Dead (T-0072) (2027-01-01)

**Files**
- `kernel/include/ours/task/thread.hpp`, `types.hpp`, `kernel/kernel/task/thread.cpp`: the states, who writes them, the kill and the suspend ahead of the start, the exit, the slots
- `kernel/include/ours/task/user_thread_callbacks.hpp` (new): what a thread tells the layer that gave it a user program
- `kernel/kernel/task/init.cpp`, `idle_power_thread.cpp`, `kernel/top/main.cpp`: the boot CPU's hand-over to its idle thread
- `kernel/include/ours/task/owned_wait_queue.hpp`, `kernel/kernel/task/owned_wait_queue.cpp`: an exiting thread is refused as an owner
- `kernel/include/ours/task/wait_queue_base.hpp`, `kernel/kernel/task/wait_queue_base.cpp`, `scheduler.cpp`, `kernel/arch/x86/kernel/task/thread.cpp`: a sleep is a park on no queue
- `kernel/object/thread_dispatcher.cpp`, `process_dispatcher.cpp`, `dispatcher.cpp` and their headers, `kernel/lib/sampler/src/session.cpp`: the object layer on top of the two
- `kernel/lib/ktest/`: the thread group ends a thread it never started with `kill()`
- `tools/ours/monitor/runtime.py`: the members and widths the monitor reads
- `kernel/tests/thread_life_test.cpp`, `sampler_idle_test.cpp` (new), and the tests that used the old rules

**Symptom**
- Every sample of CPU 0's idle thread was its pc alone: the thread ran on the boot stack and recorded another.
- The boot thread stayed on the list of threads for the life of the system.
- A thread killed before it was started was started, and ran its entry. One suspended then did the same.
- A thread that exited while it owned wait queues stayed their owner after it was freed, and could be given more.

**Cause**
- `task::init()` made the idle thread the boot CPU's current thread while the CPU was still on the boot stack, and nothing ever moved it.
- `State` was a set of bits, written with and without the PI lock, with no state for a thread that is exiting. So no one could ask whether a thread may still be given something, and the only way to end an unstarted thread was to start it.
- `task::Thread` kept an `Arc` of the object that stood for it. So the task layer had to know that object's type, its process, and that process's address space.

**Change**
- `become_idle()` ends the boot thread and switches to the idle thread, which enters `IdlePowerThread::run()` on its own guarded stack, as every started CPU does. An idle thread holds preemption off from its making until then.
- Seven states, in the order a thread goes through them. `Dying` is new. `Sleeping` is gone: a sleep is Parked, and `WaiterState` says that it is one. The state and the signals are guarded by the PI lock.
- `kill()` of a thread never started makes it Dead and lets go of it. `suspend()` of one stays pending, and the thread parks ahead of its entry.
- An exit is Dying, then gives back its queues, then is Dead. `assign_owner()` answers BadState for an owner that is Dying or Dead, and a park leaves the queue without one.
- `task::UserThreadCallbacks` replaces the `Arc`, and `attach_user_thread()` sets it and the address space together. The switch and a page fault read one field. `ThreadDispatcher::activate()` cannot fail any more, and answers nothing.
- A `ThreadSlot` replaces the pointer to `object::PendingDeletions`.

This closes item 1 of `docs/repairs/260910/mm-aspace.md` and of `261005/kernel-task.md`, item 2 of `260926/kernel-task.md` and of `260928/kernel-object.md`, and item 3 of `261215/kernel-sync.md`.

A process killed before its first thread ran is not reported as started to its debugger: the thread meets the kill ahead of its entry.

**Reference**
Zircon: `Thread::Current::Exit()`, `OwnedWaitQueue::DisownAllQueues()`, `thread_secondary_cpu_init_early()`, `Thread::Forget()`. Linux: `init_idle_preempt_count()`.

**Verification**
- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 390, no failures.
- On one CPU: 269 passed, 140 skipped, no failures. With the `numa` profile: kernel tests 405, no failures. The kernel under UBSan: 390, no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail. The touched suites 10 times on 4 CPUs: no failures.
- On the code before: the 8 tests of `ThreadLife` fail, and 150 of CPU 0's 150 idle samples are less than 3 frames deep.

**Deliberately not done**
- A user thread that was never started is not ended by `kill()`; its kernel thread is made and started in one step, and an assertion says so.
- `set_aspace()` stays, for tests that run a kernel thread in an address space.

**How it was found**
By reading, in the design review of `kernel/`.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why must an exiting thread be Dying before it gives its queues back, not after?
2. Why does a kill of a thread never started let go of it only once its PI lock is dropped?
3. Why may the switch off the boot thread go past the scheduler?

## Title: Idle is a field of its own, and Thread is smaller, aligned, and has no unnamed padding (T-0104) (2027-01-01)

**Files**
- `kernel/include/ours/task/thread.hpp`, `kernel/kernel/task/thread.cpp`, `kernel/kernel/task/idle_power_thread.cpp` — `m_is_idle`, the order of the members, the bits of `Flags`, the thread cache
- `kernel/include/ours/task/scheduler_state.hpp`, `wait_queue_base.hpp` — the order of the members, padding
- `scheduler_profiles.hpp`, `preemption_state.hpp`, `dpc.hpp`, `alloc_state.hpp`, lockdep's `thread_lock_state.hpp` — padding
- `tools/ours/emu/lldb_ours.py`, `tools/ours/monitor/runtime.py` — read `m_is_idle`
- `.agents/skills/language/modern-cpp-development/references/conventions.md` — the rule on padding

**Symptom**
Latent, no wrong answer seen. `is_idle_thread()` read `m_flags` without a lock while `join()` or `detach()` on another CPU wrote it.

**Cause**
The comment argued from the bit: Idle never changes once the thread can run. But the unit of a read is the word, not the bit, and `Detached` and `Joined` in the same word do change, by plain `|=` and `&=` under the PI lock. A plain read beside a plain write is a data race whatever the bits say. `TA_NO_THREAD_SAFETY_ANALYSIS` on the reader kept the compiler from saying so. Facts may share a word only if they share their protection.

**Change**
- `return !!(m_flags & Flags::Idle);` is `return m_is_idle;`, a `bool` written by `mark_idle()` before the thread can run. It needs no atomic, as `on_cpu()` does, because nothing is ordered by it and it never changes again. The annotation is gone.
- `Flags` keeps `Detached`, `Joined` and `NoFree`. `Interruptible`, `SignalPending` and `Restricted` had no use.
- Members used together stand together, and small ones fill each other's gaps: 976 bytes became 944, and 896 with T-0105. `m_placement`, `m_on_cpu` and `m_runqueue_state` are adjacent; a waiter's key is beside its tree hook.
- `ThreadCache` has `CacheAlign`. Before, an object started on any multiple of 8, so which members shared a line differed from thread to thread.
- Each gap in the kernel's own types is a padding member, and `-Wpadded` is an error around them.

**Reference**
Linux keeps `on_cpu` a field of `task_struct` apart from `flags`. The rule on padding is the user's.

**Verification**
- `./ours commit --base baseline/20260824` on the merged branch: the checks, 896 tool tests, dbg 53 passed, rel 59, host tests 255, kernel tests 328, no failures. With `lockdep_enable=true`: both boots, host tests 255, `ThreadLife` 10.
- `ThreadLife.EverySpawnedThreadStartsOnACacheLine` failed before `CacheAlign`. `-Wpadded` named the 12 gaps that the debug information showed, and one more with lockdep on.
- The cache hit rate: not measured. No test shows the data race.

**Deliberately not done**
- The containers of ustl keep 23 bytes of unnamed padding in a `Thread`.
- Idle threads are not in `ThreadCache`, so they are not aligned by it.

**How it was found**
By reading, from the user's question why `on_cpu` is not one of `Flags`.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why can `m_on_cpu` not be cleared under the PI lock?
2. Why is a read of a bit that never changes still a data race?
3. Why does the order of the members say little about cache lines until the object is aligned?

## Title: whoever frees a thread waits for it to be off its CPU, and the switch knows nothing of exits (T-0117) (2027-01-01)

**Files**
- `kernel/kernel/task/thread.cpp`, `kernel/include/ours/task/thread.hpp`: `exit()` signals the joiner; `let_go_after_exit()` is gone
- `kernel/kernel/task/scheduler.cpp`, `kernel/include/ours/task/scheduler.hpp`: `on_thread_dead()` waits for `on_cpu()` to clear; `complete_context_switch()` no longer asks whether the previous thread is Dead
- `kernel/tests/thread_join_test.cpp`, `kernel/tests/scheduler_test_access.hpp`
- `.agents/skills/kernel-design/references/task.md`: the settled decision

**Symptom**
None that a caller sees. Every context switch read whether the thread it left was Dead, and the one away from an exited thread woke its joiner: with interrupts off, as the next thread, in code whose job is the switch.

**Cause**
`exited()` said two things at once: the thread is Dead and its return code can be read, and it is off its stack and can be freed. The thread can say the first itself. Only the far side of the last switch can say the second, so the whole signal had moved there (T-0070). But the far side already says the second, for every thread: it clears `on_cpu()`, and a wake and a mover wait for that. The one who frees a thread did not, and asserted it instead.

**Change**
In `Scheduler::on_thread_dead()`, which `destroy()` calls before it frees anything:

```cpp
DEBUG_ASSERT(!context.on_cpu());     // before
wait_until_off_cpu(*thread);         // after
```

`exit()` signals `exited()` ahead of its last switch, where a detached thread queues its Dpc. Both kinds of thread are now freed by one rule. The wait is short: from the signal to the switch the thread has interrupts and preemption off and does not block. On the thread's own CPU there is none, since the joiner cannot run there before the switch.

`exited()` now means Dead, not off its stack. Only `join()` waits on it, and it goes on to `destroy()`.

Rejected:
- A reaper thread as the joiner of every detached thread. The Dpc worker already is that, and its queue says which threads have exited.
- Counting references. The thread's own reference has to be dropped after the switch, which brings back the scheduler or a Dpc for every exit, and the JoinHandle it would need was abandoned on 2026-10-10.

**Reference**
This project's own design for `on_cpu()`: `.agents/tasks/sched-core/DESIGN.md` has "reaping waits for `on_cpu == 0`", and its model checks it. Linux has `p->on_cpu` and `finish_task_switch()`, which drops the dead task's last reference on the far side of the switch.

**Verification**
`ThreadJoin.AJoinerToldOfTheExitWaitsForTheSwitch` is new. Another CPU holds the run queue lock of the exiting thread, which keeps it between its exit and its switch; the joiner is told in that time, and is not back before the lock is let go. On the old code it fails, as nothing is signalled. With the wait taken out of `on_thread_dead()` the kernel panics in it.

`ThreadJoin`, `ThreadLife`, `Dpc` and `Hotplug`: 24 passed, and again in each of 5 more runs on 4 CPUs; on one CPU 17 passed and 7 skipped, twice. 2000 rounds of a join per CPU on 4 CPUs take 4.2 s, none bad. The scoped check: dbg 53 passed, rel 59, host tests 255, kernel tests 169, no failures. The cost of a context switch was not measured.

**Deliberately not done**
- `NoFree` and the choice in `exit()` between the signal and the Dpc stay: whom to tell differs.
- A thread whose maker exits without joining or detaching it still stays for good.

**How it was found**
The user asked why the switch has to tell the joiner.

**The user's prediction**
None was asked for. The user proposed a default joiner for detached threads, and chose this over counting references.

**Three questions you should be able to answer**
1. Why may a joiner be told of an exit while the thread is still on its stack?
2. What must the thread not do between the signal and its last switch, and why?
3. Why is `on_cpu()` cleared as the switch's last touch of the previous thread?
