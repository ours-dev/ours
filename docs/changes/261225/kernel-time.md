# kernel-time changes

## The one Timer test is five, and CI leaves out only the one that judges lateness (2026-12-25)

**Files**
- `kernel/tests/timer_test.cpp` — `Timer.ForwardLatenessHoldOffAndRestartCancel` becomes five tests; new check that a started timer has the device armed in time; a timer is lost after 5 s and not 200 ms; the restart test waits for events and not for 30 ms
- `kernel/tests/timer_queue_test_access.hpp` — `TimerQueueTestAccess::arming_of()`: what a queue's device is armed for and until when its timers are held off, read in one hold of the queue's lock
- `kernel/tests/BUILD.gn` — the header listed for the `timer` test
- `tools/ours/ci.py` — `KTEST_SKIPPED` names `Timer.OneShotLatenessIsUnderAFifthOfATick` only
- `tools/ours/tests/test_ci.py` — the same name

**Symptom**
CI and the nightly run left out the whole test, so `Timer::forward()`, the hold-off after a slow pass and the cancel of a restarted timer were checked on a developer's machine only.

**Cause**
One `KTEST` held four subjects, and a skip list can only name a test. Only one assertion of the four depends on how fast the machine runs. The record of why it was skipped named that one; the runs also failed the hold-off check as it then was, which armed its second timer from the test's thread and so needed the first interrupt less than 1.5 ms late. eb867db2 arms it from the first timer's callback.

**Change**

| Test | Depends on the machine's speed | On CI |
|---|---|---|
| `ForwardMovesByWholeIntervals` | no | run |
| `ShortTimersArmTheDeviceAndFire` | no | run |
| `SlowPassHoldsOffTheNext` | asks only for "at least this long after" | run |
| `CancelStopsARestartedTimer` | no | run |
| `OneShotLatenessIsUnderAFifthOfATick` | yes | left out |

The arming check is new. With interrupts off, a 1 ms timer is started and the queue's record read:

```cpp
auto const arming = TimerQueueTestAccess::arming_of(Cpu::id());
sample.armed_in_time =
    arming.armed_for && *arming.armed_for <= std::max(deadline, arming.held_off_until);
```

All 24 samples must pass: a slice that ends before the timer is due has the device armed early whatever `activate()` did, and with the re-arm taken out 6 of 24 samples still passed for that reason.

Two waits failed on a slow machine and were changed:

| Wait | Before | After |
|---|---|---|
| for a timer that should have fired | 200 ms, then it is lost | 5 s, as in the TickBroadcast test. This is a looser bound: it judges "never fired", and how late is left to the lateness test |
| for the uncancelled timer's second run | a fixed 30 ms, then both counts are read | until it has run, and then until a timer armed after it, due a whole period later, has fired |

The second is not looser. A cancelled timer left in its queue is due before that last timer, so it has run by the time the counts are read, however late the interrupts come. With 30 ms a slow enough machine read them before it had run, and passed.

Waiting for the uncancelled timer alone is not enough: the two are a microsecond apart, and a period boundary that fell inside that microsecond would put the uncancelled one first.

Set aside: a larger bound on lateness, and a bound measured on the machine first (`docs/repairs/261215/ci.md`).

**Reference**
None, this project's own test.

**Verification**
Under QEMU TCG with 4 CPUs, on a developer's Mac.

- `./ours test --all`: dbg and rel boot, 206 host tests, `ktest` 225 passed, 42 skipped, 0 failed. Script tests: 476 run, 2 skipped, none failed. `./ours check` passes.
- `Timer.*`, 20 runs on the default machine and 3 on the `numa` profile: all passed.
- With the emulator in the background priority class (`taskpolicy -b`; 1 ms timers a median of 29 to 58 ms late, several times a CI runner's) the four tests CI runs, 20 runs: all passed. The lateness test fails there, as it should.
- With the re-arm taken out of `enqueue_locked()`, the arming check fails: 6 of 24 samples armed in time.
- With the cancel taken out of the restart test, its last check fails, on the default machine and on the slowed one.
- On a CI runner (run 51755540742, `ci/timer-criteria`): `ktest` 215 passed, 0 failed, 40 skipped, 1 left out. One run.

**Deliberately not done**
- CI does not check what the device does with what it was armed for.
- `armed_for` is what the queue asked the device for, not what the hardware register holds.

**How it was found**
`gh run view --log-failed` on runs 49474018607, 49479668380 and 49487069595.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does a bound on lateness tell a one-shot timer from a periodic one on one machine and not on another?
2. What fault does the arming check catch, and what fault gets past it?
3. Why must every sample pass, and not most of them?
