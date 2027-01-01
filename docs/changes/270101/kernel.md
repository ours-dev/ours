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
