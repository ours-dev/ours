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
