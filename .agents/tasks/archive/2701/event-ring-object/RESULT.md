# event-ring-object: an event ring is one object, a handle is sent in two phases, and a badge knows its calls

**Date**: 2027-01-01

## Delivered

T-0076 and T-0052, in the commit that carries this file. What changed and why: `docs/changes/270101/kernel-object.md`.

## Verification

- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 423, no failures.
- On one CPU: 301 passed, 142 skipped, no failures. With the `numa` profile: kernel tests 439, no failures. The kernel under UBSan: 423, no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail.
- On the code before, four tests fail: a ring moved by a refused chain delivered to the server's table (T-0052); the 65th ring could not be made; 8 of 63,311 messages to a service that replaces its workers were refused; a thread of the receiver found the handle of a refused chain 566,482 times in 1,311,105 looks. The backpressured move passed there already, since that path returned the handle itself.
- `ipc.bench`, emulated, both trees in turn, medians: one call 4.2 to 5.7 us, 16 in a batch 0.96 to 1.20 us a call, 32 clients 1.62 to 1.96, two workers 2.19 to 3.36, a 4 KiB payload 9.3 to 12.6, a session's life 4.4 to 3.8. Guest instructions of one call: 3,211 to 4,341.

## Deviations from the design

- The ticket has the ring's waits on `task::WaitQueue` members. They are `RingWaiters`, which T-0050 put around a wait queue so that no wakeup is lost; it moved into `kernel/object` with the ring.
- There is a limit still, of 4,096 rings at once (D1).
- A call costs about a third more instructions than before. About a third of that is three more locks: the endpoint's, and the badge's twice. Without them come back the refusals of a live service and the look at every ring.

## Found along the way

- The first version took the endpoint's `Weak` references under the lock and asked after it whether the rings were open. A service that replaced its worker in between had none open. The test failed in about half its runs until the question moved under the lock.
- `ustl::collections::StaticVec` zeroed its room each time one was made, 2 KiB for 16 messages. It leaves it unwritten now, except in a constant.
- Two tests are gone with what they tested: waits across the reuse of a ring's slot. One of a sender whose ring closes under it takes their place.

## Not done

- Item 4 of `docs/repairs/261222/event-ring.md`: each change of handle looks the handle table up again. It names the new code.
- `system/lib/event_ring` and `ecs_cap` model the kernel's old router for the host's tests. They were moved and given the one result type, and not reshaped.
