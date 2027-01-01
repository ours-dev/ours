# object changes

## A timer's signal is raised by a Dpc, not in interrupt context (2026-12-31)

**Files**
- `kernel/object/timer_dispatcher.cpp`, `include/ours/object/timer_dispatcher.hpp` — the expiry records that `Signaled` is owed and queues a Dpc; `raise_owed_signal()` raises it, from the Dpc, an arm or a cancel; `m_closed` becomes a bit of `m_flags`
- `system/public/ours/syscalls/event_ring.gni` — `timer_create` says that the signal follows the completion
- `kernel/tests/timer_object_test.cpp` — new, six tests; `kernel/tests/event_ring_test.cpp` waits for the signal

**Symptom**
Ticket T-0049. A timer object that expired while its lock was held stopped the kernel, "a thread acquires a mutex it already holds", when the thread it interrupted was the holder. When the holder was on another CPU, the thread it interrupted, which had nothing to do with the timer, stood still until the holder let go: 40 ms in a test that held the lock for 60. A kernel without the assertion would leave the holder queued behind itself for good; that was read, not run.

**Cause**
The expiry handler called `update_state()`, which takes the object's Mutex and, for a port that watches the object, the port's Mutex inside it. A Mutex that is taken puts the current thread to sleep. An interrupt handler has no thread of its own, so the current thread is whoever was interrupted, and that is who sleeps, with the handler's frame on top of its stack. With the lock free the first attempt takes it and nothing is noticed, which is why the tests passed.

The rule was written down already (`docs/design/260923/userspace-interface.md`, 4.8, hard rule 3: a timer posts a Dpc, which calls `update_state`). The code did not follow it.

**Change**

```cpp
if (!closed) { self->update_state(Signals::None, Signals::Signaled); }             // before

self->m_signal_dpc_ref = ustl::Arc<Self>::try_adopt(self);                         // after, under m_state_lock
self->m_flags |= Flags::SignalOwed;
...
auto _ = DpcRunner::enqueue(self->m_signal_dpc, DpcRunner::Level::High);
```

- The completion still goes to the ring from the handler.
- `SignalOwed` is used up once, under `m_op_lock`, by whoever comes first. An arm or a cancel that comes before the Dpc raises the signal and then clears it, so an observer hears of the expiry and nothing shows after the cancel. The Dpc then finds nothing owed. No one cancels the Dpc.
- The queued Dpc holds a reference, kept in `m_signal_dpc_ref`, which is also what says that it is queued. `try_adopt()` refuses an object whose destructor is waiting for the handler.

Rejected:
- The completion from the Dpc too. It keeps the old order, signal first, and makes every completion wait for a thread switch.
- A spin lock for the object's lock. It reaches every kernel object, and observers would run with interrupts off.
- No signal on a timer. It is simplest, but the signal is public.

**Reference**
Zircon's timer object also raises its signal from a DPC that its timer callback queues (`TimerDispatcher::OnTimerFired()`). Named from memory: its source was not at hand to compare.

**Verification**
On the unchanged kernel four of the six tests fail: the panic above, the stalled thread, a signal raised before the close, and the object gone before its Dpc. The other two hold what cancel and re-arm did before, and each fails on a mutant: a cancel that does not settle, and a Dpc queued while it is queued. All pass now, 12 runs on 4 CPUs and 6 on one. dbg 53 passed, rel 59, none failed; host tests 254; kernel tests 92 in scope.

Instructions after the deadline under QEMU's counter, dbg image, median of 101, one CPU and four. These are not hardware times:

| | before | after |
|---|---|---|
| completion delivered, 1 CPU / 4 CPUs | 3900 / 3910 | 1650 / 1650 |
| observer told | 1460 / 1450 | 7790 / 7810 |
| from there to the waiting thread running | 5900 / 5920 | 6080 / 9790 |

The completion no longer waits for the signal to be raised. The observer waits for one more wakeup and switch, which in this image costs about 5900; the prediction, 2000 to 4000, had that cost too low. On four CPUs the waiter is woken on another CPU, because its own runs the Dpc's worker.

**Deliberately not done**
- The Dpc is queued at every expiry, also when nobody watches the signal: finding out takes the Mutex.
- Nothing catches a Mutex taken in interrupt context while it is free. The kernel does not record that it is in an interrupt handler.

**How it was found**
By reading, in the design review of `kernel/`. It was reproduced with two probes, and the second one's first result was thrown away: a control run, with the timer due after the lock was free, hung as well, because the probe never started its thread.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Who goes to sleep when an interrupt handler waits for a Mutex, and why can it be a thread that never heard of the timer?
2. Why does a cancel raise the signal before it clears it?
3. Why may the handler not simply take a reference with `retain()`?
