# kernel-task outstanding repairs

## 1. A wait that masks Suspend still ends on it when another signal is pending

**Severity**
Low: needs SampleStack pending inside the kernel, and SampleStack is set only by a tick that interrupted ring 3 and is consumed at that interrupt's tail.

**Symptom**
Latent, cannot be triggered today. `WaitQueue::park_thread_preamble()` decides to stop with `signals & ~sigmask`, but then answers with `check_kill_or_suspend_signal()`, which ignores the mask (`kernel/kernel/task/wait_queue.cpp:59-64`, `kernel/include/ours/task/thread.hpp:455-462`). With Suspend masked and both Suspend and SampleStack pending, a masked wait answers InternalIrqRetry, and `ExceptionDispatcher::wait_for_handle_close()` would loop on it without sleeping.

**Cause**
The decision and the answer read the signals through different filters.

**Change**
Answer from the unmasked signals only: Kill if it is pending and not masked, Suspend likewise, and wait otherwise. This departs from Zircon, which has the same shape, so it is the user's decision; until a signal bit can be pending inside the kernel it changes nothing.

**Reference**
Zircon `WaitQueue::BlockEtcPreamble()` (`kernel/include/kernel/wait_queue_internal.h:61-66`) decides with `signals() & ~signal_mask` and answers with `CheckKillOrSuspendSignal()`, exactly as here.

**Acceptance**
A kshell case: a wait with Suspend masked and both bits pending parks instead of answering.
