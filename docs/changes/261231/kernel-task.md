# kernel-task changes

## Title: a thread is let go of by the switch off it, and a CPU changes state whole or not at all (T-0070, T-0053, T-0054, T-0065) (2026-12-31)

**Files**
- `kernel/kernel/task/thread.cpp`, `scheduler.cpp`, `kernel/include/ours/task/thread.hpp`: the exit, and one destruction per thread
- `kernel/include/ours/dpc.hpp`, `kernel/kernel/task/dpc.cpp`: the Dpc's states, `cancel_sync()`, `release()`, and the workers
- `kernel/include/ours/cpu_hotplug_hook.hpp`, `task/cpu_hotplug.hpp`, `kernel/kernel/task/cpu_hotplug.cpp`, `idle_power_thread.cpp`: hooks that answer a `Status`, and the way back
- `kernel/arch/x86/kernel/mp.cpp`, `kernel/kernel/time/tick_device.cpp`, `kernel/kernel/task/ipi_service.cpp`, `kernel/lib/sampler/`, `kernel/lib/lockup_detector/`: the online hooks
- `kernel/object/timer_dispatcher.cpp`: releases its Dpc before it gives up its reference
- `kernel/tests/dpc_test.cpp`, `hotplug_test.cpp`, `thread_join_test.cpp`

**Symptom**
- `~Thread()` ran twice for each thread that was freed, and never for one whose `spawn()` failed.
- `cancel()` of a Dpc whose callback was running answered NotFound, which the header gives for "not running".
- `cancel()` beside `take_over_from()` could unlink a Dpc from one queue under the lock of another.
- After `take_cpu_offline()` answered TimeOut, the CPU was online without its Normal worker. No thread that exited there was freed or joined again.
- A CPU whose tick did not start again came online without one.
- Stopping a worker slept and looked every 100 us.

**Cause**
An exiting thread queued a Dpc that was on its own stack, and the callback freed that stack. So the runner could not touch a Dpc after calling it, and marked it Idle before; and since a joiner waited for the same Dpc, the runner could not join its own workers, had to stop the Normal one first, and could not put it back.

The double destruction, the unlocked read of a Dpc's queue, and the hooks that returned nothing are causes of their own.

**Change**
- The switch away from an exited thread, once `on_cpu()` is clear, signals its joiner or queues the thread's own Dpc. Nothing is on the dying stack, and a join needs no worker.
- A Dpc is Running while its callback runs. `cancel()` answers BadState then, and `cancel_sync()` waits for that one callback. A callback that frees its Dpc or enqueues it again calls `release()` first.
- A Dpc names its queue by one atomic pointer, read, locked and read again.
- The workers are joined. `stop_workers()` asks all three at once, and on TimeOut keeps the ones that have not read the request and replaces the ones that have. Each level has its next thread made before the stop, so putting it back cannot fail.
- An online hook answers a `Status`. At the first that fails, those before it are undone, the CPU halts Offline, and `bring_cpu_online()` answers what the hook did.
- `thread.spawn` and `thread.destroy` count constructions and destructions.

A thread started by a switch takes a preemption that completing the switch asked for, as soon as its interrupts are on. Before, such a request could wait until the next interrupt; only a migration made one.

**Reference**
Linux: `finish_task_switch()`, `cancel_work_sync()`. Zircon: `DpcQueue::Shutdown()`, `mp_unplug_cpu_mask()`.

**Verification**
Before, on the old code: 32 threads made 64 destructions; a failed `spawn()` made none; the running Dpc read Idle and its cancel was not BadState; after the stop that timed out, the next thread pinned to the CPU was never joined.

With the second look at a Dpc's queue taken out, `Dpc.CancelMeetsATakeOver` panics. Its first form, with one canceller, did not notice; a wrong lock breaks something only if two unlink neighbours at once.

After: `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 373, no failures. Every kernel test on one CPU: 254 passed, 138 skipped. The `numa` profile with `--all`: 388; an earlier run of it had the one failure of T-0026. The kernel under UBSan: 53, 59 and 373. `Dpc`, `Hotplug`, `ThreadJoin` and `TimerObject` 10 times on 4 CPUs: no failures. `ktest sel=all repeat=2`: only the two tests of T-0088 fail. The test of a `spawn()` that fails passes in a build with `mm_test_alloc_failure = true`, and fails there with the old clean-up put back.

2000 rounds of a join per CPU on 4 CPUs take 2 s; the record of `thread-join` has about 5 s.

**Deliberately not done**
- A hook that failed is not tried again; the caller may call `bring_cpu_online()` again.
- A failure of the tick device itself is not provoked. The test fails a hook above the tick, and the tick's hook now answers what `restart_after_offline()` does.
- `mm_test_alloc_failure` builds are broken for other reasons: T-0089.

**How it was found**
By reading, in the design review of `kernel/`, and T-0065 while T-0049 was designed.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why must `complete_context_switch()` read whether the thread is Dead before it clears `on_cpu()`?
2. Why does a canceller wait on an event of its own, not on one of the queue?
3. Why is a level's next worker made before the present one is stopped?

## Title: a CPU's request to reschedule belongs to the CPU, and a wake carries it out before it returns (T-0071) (2026-12-31)

**Files**
- `kernel/include/ours/task/reschedule_request.hpp` (new), `preemption_state.hpp`, `kernel/kernel/task/preemption_state.cpp`: the request, and what holds it off
- `kernel/kernel/task/scheduler.cpp`, `thread.cpp`, `kernel/kernel/irq/entry.cpp`, `kernel/arch/x86/kernel/`: who asks, and who answers
- `kernel/include/ours/task/wait_queue.hpp`, `wait_queue_base.hpp`, `kernel/kernel/task/wait_queue.cpp`, `wait_queue_base.cpp`: `notify_one_with()`, `notify_all_with()`, `assert_may_notify()`
- `kernel/kernel/sync/event.cpp`, `semaphore.cpp`, `mutex.cpp`, `kernel/lib/event_ring_k/src/ring_waiters.cpp`: built on them
- `kernel/kernel/task/dpc.cpp`, `kernel/arch/x86/mm/page_table.cpp`, `kernel/mm/pmm.cpp`: spin locks held over a wake
- `tools/ours/emu/lldb_ours.py`: which CPUs `cpus` lists
- `kernel/tests/wake_preempt_test.cpp` (new), and the tests that used the old interface

**Symptom**
- A thread that woke a Deadline thread on its own CPU with `signal()` or `post()` went on running, back into user mode too, until some interrupt came. Without a tick, that could be a long time.
- `notify_all()` ran the first waiter that outranked the waker while the others were still in the queue.
- A slice ended by a charge from another CPU was noted there, and the CPU was not told.
- `set_timeslice_extension()` held preemption off for good: nothing ended it. The mutex's slow path took its answer, "set", for "not acquired".

**Cause**
The request to pick again was a bit of the running thread's `PreemptionState`, and looking at it was left to the callers' scopes. `signal()` and `post()` turned interrupts off, which looks at nothing when it ends; `notify_all()` opened a scope for each waiter; a charge from another CPU had no scope there at all.

**Change**
- `RescheduleRequest` is a flag of the CPU, raised by it alone and cleared by its next pick. Another CPU asks with an IPI.
- `WaitQueue::notify_one_with()` and `notify_all_with()` hold preemption off from before the queue's lock to after the last waiter is ready, and take the caller's step under that lock. `lock_for_notify_one()` and `lock_for_notify_all()` are gone.
- The way back to user mode looks at the request along with the signals.
- A charge that ends a slice on another CPU sends it an IPI.
- No flag shares a word with the counts any more, which closes item 4 of `docs/repairs/260926/kernel-task.md`.
- A timeslice extension runs from the first request to preempt the thread and ends at a deadline set for it.
- A wake can switch when it ends, so a caller under a spin lock holds preemption off. `assert_may_notify()` checks it at each wake and at each allocation and release of frames. It found the Dpc queue's four wakes and the page tables' six scopes.

For a hand-off between two threads of one rank on one CPU, a wake costs a pick of its own: 400 switches set the preemption deadline up to 800 times, 637 as measured.

**Reference**
Linux: `TIF_NEED_RESCHED`, `exit_to_user_mode_loop()`, `wake_up_q()`. Zircon: `AutoEagerReschedDisabler`, `Scheduler::Unblock(Thread::UnblockList)`, `PreemptionState::EvaluateTimesliceExtension()`.

**Verification**
Before, on the old code with 2 CPUs: none of 20 signals and 20 posts ran the woken thread before they returned; three waiters were still queued when the first ran; no IPI was sent; the extension never ended, and cancelling it did not preempt.

A temporary probe logged each allocation and release of frames under a spin lock with preemption on: 654 in one run of all kernel tests, every one under the page table's lock. With the scopes changed, the assertion in its place never fires.

After: `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 380, no failures. Every kernel test on one CPU: 260 passed, 139 skipped. The `numa` profile with `--all`: 395. The kernel under UBSan: 53, 59 and 380. Eight touched suites 10 times on 4 CPUs: no failures. `ktest sel=all repeat=2`: only the two tests of T-0088 fail.

**Deliberately not done**
- The fair discipline asks for a pick at every wake. Whether it should is its policy.
- An exception taken inside a section with interrupts off can still preempt as it ends: item 3 of `docs/repairs/260926/kernel-task.md`.

**How it was found**
By reading, in the design review of `kernel/`. The page tables by the probe.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why may a thread that moves to another CPU leave its request behind?
2. Why is the request cleared after the pick and under the run queue lock, not when preemption comes back on?
3. Why does the wait queue's step run before the waiters are taken off, and under the same lock?
