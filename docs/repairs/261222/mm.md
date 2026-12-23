# mm outstanding repairs

## 1. A 16 KiB kernel stack is too small for the debug kernel, and nothing stops a thread that runs off its end

**Severity**
High: the debug kernel dies of it now and then in a full `ktest` run, and where the memory below the stack belongs to somebody it is written over without a sign.

**Symptom**
One `ktest sel=all` under round-robin at `b3ac019fa` ended in `Double fault: vector=8, rip=+0x43753` during `VmoSnapshot.WhatANodeUnderAnotherSees`. `rip` is a push in `HpetClockSource::read()`, and `rsp` was 0x90 bytes below the base of the thread's stack, in the range of a stack freed 6 ms before. That test alone did not do it again in 240 runs.

A build that filled the shell thread's stack with a pattern before every test (not kept) shows how near the others come. The most used in one run of all 208 tests, of 16384 bytes:

| slice | runs | deepest use in a run | tests over 14 KiB in a run |
|---|---|---|---|
| 8 ms | 6 | 14912 to 15584 | 2 to 4 |
| 64 ms | 6 | 14912 to 15200 | 2 to 3 |

An earlier run at 8 ms reached 15664, 720 bytes from the end. Only the thread that runs the tests was looked at. So the slice of 8 ms (`docs/changes/261222/kernel-task-sched.md`) did not bring this about. It has eight times as many slice ends to find a deep moment with, and makes it a little more likely.

**Cause**
Three things add up:

1. A function that can log has a buffer for the line in its frame, so the frames of the debug kernel are about 600 bytes each: `Scheduler::reschedule_common()` 664, `TimerQueue::run_expired_timers()` 664, `HpetClockSource::read()` 632. A test's body can have 2.5 KiB more, and the shell and `ktest` have used 2.7 KiB before it starts.
2. An interrupt runs on the stack of the thread it interrupts (`docs/repairs/261005/unwind.md` item 2). The end of a slice runs the timer queue, the reschedule and the clock there, about 3 KiB.
3. `Stack::init()` maps the stack with no guard page (`kernel/mm/stack.cpp`), so what lies below is whatever was mapped next, often another stack. This fault was seen because that one had just been freed.

**Change**
Decide with the user first. In the order of what each gives:

- A guard page below every kernel stack. It does not make room. It turns an overflow into a fault at the moment it happens, with the page of the stack that ran out in the report.
- 32 KiB stacks in the debug kernel, whose frames are the large ones. Costs 16 KiB of pinned memory a thread.
- A stack for interrupts, one for each CPU, so that they add nothing to a thread's. The larger change: a reschedule at the interrupt's exit has to go back to the thread's stack first.

Ruled out: smaller log buffers alone. They cut the usual frame and not the deepest path.

**Reference**
Linux on x86-64: 16 KiB, doubled under KASAN (`THREAD_SIZE_ORDER`, `KASAN_STACK_ORDER`), an interrupt stack for each CPU (`IRQ_STACK_SIZE`, `arch/x86/include/asm/page_64_types.h`), and guard pages from `CONFIG_VMAP_STACK`. Zircon: a guard region on both sides of every stack (`kStackGuardRegionSize`, `zircon/kernel/vm/kstack.cc`), and 16 KiB in place of its default where a build asks for it (`CUSTOM_DEFAULT_STACK_SIZE`).

**Acceptance**
A ktest that recurses off the end of a stack is reported as an overflow of that stack. With the pattern above, a full `ktest` run leaves at least 4 KiB of the stack unused. `boot_check.py` passes.
