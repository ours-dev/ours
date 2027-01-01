# event-ring changes

## A completion slot is set aside only if one is free (2026-12-31)

**Files**
- `kernel/lib/event_ring_k/src/event_broker.cpp`, `include/event_ring_k/event_broker.hpp` — `reserve_async_slots()` counts unread completions; an operation that gets no slot stays queued (`NoCompletionSlot`, which was `NoReplyCredit`); `place_cqe()` and `cqe_unread()` added
- `kernel/object/interrupt_dispatcher.cpp`, `include/ours/object/interrupt_dispatcher.hpp` — the object keeps where its last completion stands, and `ack()` answers `ShouldWait` while that is unread
- `system/public/ours/event_ring.hpp`, `syscalls/event_ring.gni`, `syscalls/interrupt.gni` — the rule as a program sees it
- `kernel/tests/event_ring_test.cpp` — four tests

**Symptom**
Ticket T-0048. A program that sent calls without draining its completion queue lost answers: 30 calls taken by the kernel, 16 answered, and the server told `Delivered` for the other 14. The caller waits for them for ever. A timer armed over a full queue never fired. An interrupt acked before its completion was read took a slot set aside for an answer. virtio-blk drains before it acks, so it did not hit the last; the other programs were not checked one by one.

**Cause**
A completion queue has one budget, and two things spend it: completions that are there and not yet read, and slots promised to completions that come later. What makes a promise good is

    unread + set aside <= capacity

`reserve_async_slots()` checked only `set aside < capacity - 1`. That is the same rule while the queue is empty, which is where every test started, and says nothing once it is not: with 15 answers unread it still promised 15 more slots where one was free. The promise then failed at the worst moment, after the call was claimed and with nobody left to tell.

An interrupt broke the sum from the other side. It holds one slot for as long as it is bound, and its completion is pushed without giving that slot up, so one interrupt counts twice while its completion is unread. That is harmless once. An ack before the read let the next one go out as well, and the third slot was somebody else's.

**Change**

```cpp
if (cap <= 1u || rt.reserved_async_slots >= cap - 1u) { return 0u; }                    // before
auto const taken = u64{unread} + rt.reserved_async_slots + 1u;                          // after
if (taken >= cap) { return 0u; }
```

An interrupt's next completion goes out only once the last has been read: `ack()` asks the ring whether the position it kept is still in `[head, tail)`, under the locks a delivery takes, in the same order.

What gets no slot stays at the head of the submission queue. Timers and bindings were dropped there without a word, which a stricter rule would have made common.

Rejected:
- Keeping answers in kernel memory while the queue is full: memory for each answer and a second delivery path, turned down on 2026-12-22 for the same reasons.
- Folding an interrupt into the unread completion, as a port does. The port's reader is the kernel, so it knows whether the packet was taken. Here a program may have looked at the completion and not yet published its head, and the interrupt folded into it would be lost.
- Counting exactly which slots hold an interrupt's completion. It wins back one slot for each unread interrupt and adds a counter to keep right.

**Reference**
Linux `io_cqring_event_overflow()` allocates an entry for each completion that finds the ring full and flushes the list later: the rejected first option. Zircon has no shared completion ring.

**Verification**
The four tests failed on the unchanged kernel (30 taken and 16 answered; the timer never fired; one answer lost to an interrupt) and pass now. dbg 53 passed, rel 59, no failures; host tests 254; kernel tests 49 in scope; a rel boot with a volume group on virtio-blk passes `routing_checks`.

Instructions for each operation under QEMU's counter, 4 CPUs, median of 10 (`ipc.bench mode=event-ring suite=standard`). These are not hardware times:

| case | before | after | change |
|---|---|---|---|
| 1-msg-rtt | 3216 | 3222 | +0.2% |
| 16-batch-rtt | 853.9 | 854.4 | +0.1% |
| 32-client-fan-in | 1470 | 1474 | +0.3% |
| 4k-payload-rpc | 9150 | 9159 | +0.1% |
| irq-wakeup-ack-rpc | 6628 | 6838 | +3.2% |
| 32-session-lifecycle | 3766 | 3772 | +0.2% |

The prediction was under 1% for calls and under 5% for the interrupt. The first version missed it, at +1.6% for one call and +3.2% for the fan-in: two separate bounds made `reserve_async_slots()` too large for the compiler to inline into the send path. One 64-bit sum is the same check and is inlined again.

**Deliberately not done**
- A program that moves its own head backwards still loses its own completions. Nobody else is affected.
- An interrupt whose completion is unread costs its ring one call in flight.
- An ack held back also holds back what is queued after it, as a call without a slot does.

**How it was found**
By reading, in the design review of `kernel/`: the grant was compared with the invariant written at the top of `event_broker.hpp`, and did not imply it. The lost instructions were found by putting the old check back alone, which closed the gap, and then comparing the disassembly.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why did every test pass while the grant ignored unread completions?
2. Why may a port fold an interrupt into an unread packet, and a ring not?
3. Why must a timer that gets no slot stay queued, when it used to be dropped?

## A ring slot's waiters outlive the ring in it (2026-12-31)

**Files**
- `kernel/lib/event_ring_k/src/ring_waiters.cpp`, `include/event_ring_k/ring_waiters.hpp` — new: `RingWaiters`, a count of waits under way, a count of wakeups sent, and the queue
- `kernel/lib/event_ring_k/src/event_broker.cpp`, `include/event_ring_k/event_broker.hpp` — both pairs of waiter count and `sync::Event` become a `RingWaiters`; `activate_ring_runtime()` resets neither; the wait for room is `wait_for_space()`
- `kernel/tests/ring_waiters_test.cpp` — new, three tests; `kernel/tests/event_ring_test.cpp` — two tests

**Symptom**
Tickets T-0050 and T-0051. A ring is closed while a thread waits at it, and a new ring, of any process, is made in its slot before that thread has run again. From then on a thread that waits at the new ring may never be woken. With the old thread held back it happened every time, for a completion and for room on the queue. Left to chance, a sender waiting for room slept for ever in 20 of 2000 runs, 19 of them on one CPU.

**Cause**
A wakeup is sent only if the slot's waiter count is not zero. The count was the slot's, and each entry in it belonged to a thread of one ring. Activation set the count to zero as if the slot were new, and the old ring's thread, on its way out, still took away the one it had added:

| step | count |
|---|---|
| S1 waits at ring A | 1 |
| A is closed, B is made in the slot | 0 |
| S1 leaves | 4294967295 |
| S2 waits at B | 0, "nobody is waiting" |

For completions the count stopped at zero, so there the old thread took away the new one's entry.

The event had the same fault. It is one bit, and clearing it takes back a wakeup sent to somebody else. Activation cleared it under an old thread that had counted itself and not parked yet, which then slept on the new ring's event. In T-0051 a sender cleared it after the ring's owner had signalled and before parking, and lost its own wakeup.

**Change**

```cpp
rt.cq_waiters = 0;  rt.space_waiters.store(0u);  rt.wake_event.unsignal();   // before, at activation
                                                                             // after: nothing

if (m_waiters.m_wakes.load() != m_wakes_seen) { return Ok; }                 // before the park, under the queue's lock
```

- A wait adds one and takes one away, whatever happens to the slot in between. An old thread that is still counted costs the new ring a wakeup for nothing.
- A wakeup moves a counter forward and nothing moves it back. A waiter remembers where the counter stood before it looked at its condition.
- `Waiting` is a scope, so no return path can forget to leave.

Rejected:
- Checking the generation before taking one away. It is the smallest change and repairs the counts, and an old thread can still park on the new ring's event.
- Keeping the slot until its last waiter has left. It works, and with all 64 slots in use a program that closes a ring and makes another could be refused. T-0051 would need its own fix.
- Waiter state allocated for each ring. Ownership is clearest, and every entry would take one more lock to read the count safely.

**Reference**
None compared. The shape is known as an event count.

**Verification**
The two ring tests fail on the unchanged kernel: the new ring's thread is not woken in 2 s. The three `RingWaiters` tests have no run before the change, since the type is new; each fails on a mutant (no look before the park; a wait that takes wakeups back; a leaver that clears the count). The runs left to chance: 0 lost of 2000. T-0051 was not reproduced in a ring: 800 000 messages did not hit its window, a few instructions wide, so it is shown closed by the `RingWaiters` tests only.

dbg 53 passed, rel 59, no failures; host tests 254; kernel tests 72 in scope and 1 skipped; a rel boot with a volume group on virtio-blk, whose driver waits at a ring, 59 passed. The two ring tests passed 12 more times on 4 CPUs; they need a second CPU and skip on one. The `RingWaiters` tests passed 4 more times on 4 CPUs and 6 on one.

Instructions under QEMU's counter, dbg image, 2 CPUs, median of 10. These are not hardware times:

| case | before | after | change |
|---|---|---|---|
| 1-msg-rtt | 3222 | 3243 | +0.7% |
| 16-batch-rtt | 854.4 | 856.7 | +0.3% |
| 32-client-fan-in | 1474 | 1479 | +0.4% |
| 4k-payload-rpc | 9159 | 9185 | +0.3% |
| irq-wakeup-ack-rpc | 6838 | 6869 | +0.5% |
| 32-session-lifecycle | 3772 | 3839 | +1.8% |

A parked reader, from the post to its return, median of 101: 6330 before and 6120 after on one CPU, 7210 and 7000 on four.

The prediction was within 0.5% with nobody waiting. The first version missed it, at +1.3% for one call. Stepping through both showed 17 more instructions in `enter_ring()` and none of them the new logic: the wait for room had crowded its registers. As a function of its own it costs 6. What is left is mostly the size of `RingRuntime`, 2304 bytes where it was 2368: the compiler indexes it with an add and a shift where it used one multiplication. With the old size the lifecycle case is back at 3773.

**Deliberately not done**
- Whether a sender that has just counted itself is seen by an owner that has just moved its head rests on a full barrier between that store and the load of the count. The handle lookup has one on x86, in its locked instructions; nothing states it for another architecture.

**How it was found**
By reading, in the design review of `kernel/`, then reproduced with a thread that occupies the old waiter's CPU. The runs left to chance had a control, the old waiter gone before the new ring is made, to tell this loss from T-0051's.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why is a count that is never reset right, when the slot changes its ring?
2. Why must the waiter remember the wakeup count before it looks at the head, and may do so after looking when it holds `cq_lock`?
3. Why is a wakeup for nothing harmless here, and what does each waiter look at again?
