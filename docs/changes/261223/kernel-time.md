# kernel-time changes

## The TickBroadcast test judges the group's record and not how late a timer fires (2026-12-23)

**Files**
- `kernel/tests/tick_broadcast_test.cpp` — each worker looks at the group's record while it waits for a timer; the two CPUs have timers of different lengths; no bound on lateness, and a refusal is no failure
- `kernel/tests/tick_broadcast_test_access.hpp` — new: `TickBroadcastTestAccess::record_of()`, a CPU's deadline and what the device is armed for, read in one hold of the group's lock
- `kernel/include/ours/time/tick_broadcast.hpp` — the friend declaration for it
- `kernel/tests/BUILD.gn` — the new header
- `scripts/ci.py` — `TickBroadcast.ServesTicksThroughAGroup` is no longer left out of `ktest`

**Symptom**
On a busy host `TickBroadcast.ServesTicksThroughAGroup` failed now and then, in three ways: the median lateness was over 5 ms, 18 or 19 of 20 timers had fired, or a device had refused a deadline. With two emulators in the host's utility class beside 40 busy threads of it, 42 of 48 runs failed the first way, 12 the second and 1 the third.

**Cause**
The test was wrong, not the kernel. All three are an emulated CPU that stands still:

| Failure | What happened | Evidence |
|---|---|---|
| median lateness | the boot CPU took the HPET's interrupt late | 71 % of the lateness lies between the HPET being due and that interrupt being taken, 21 % is the IPI, 9 % the queue |
| 18 of 20 fired | the timer came after the 200 ms the test waited | all 26 timers given up on fired later, most of them 196 to 522 ms late; 1978 deadlines came due, 1978 IPIs were sent and 1978 taken |
| a refusal | the CPU stood still between reading the HPET's counter and writing its comparator, so the deadline had passed by then | `ClockEventDevice::program_min_delta()` tries ten times and leaves 0 to 11.5 µs; the ten tries took 4 µs to 8 ms |

So no timer was lost, and the group armed the device for the earliest deadline on record every time. A larger bound would not help: under this load the most punctual of 20 timers was up to 8.0 ms late.

**Change**
While it waits for a timer due at T, the worker compares, with interrupts off, what its CPU's queue asked for with what the group has on record:

| When | What must hold | What fails it |
|---|---|---|
| before T | T is on record, and the device is armed for T or earlier | a deadline the group forgot, a device armed for the later CPU |
| after T | T is still on record with the device armed, or it was taken out | a handler that does not arm the device for the CPUs that are left |
| at the end | every timer fired, none early; one is lost after 5 s | an IPI that was not sent |

```cpp
// before
EXPECT_TRUE(median < MEDIAN_LIMIT, "and the median lateness is under 5 ms");
// after, at every look
auto const is_taken_out = record.deadline == INFINITE_TIME && wanted <= now;
if (record.deadline != wanted && !is_taken_out) {
    findings.num_forgotten += 1;
}
```

What the queue asked for is `TimerQueue::armed_deadline()` and not the timer's own deadline: after a pass that ran callbacks the queue holds the device off, and then rightly asks for later.

The timers of one CPU are 1 ms long and those of the other 3 ms. With 1 ms on both, the two CPUs ran in step, the device fired for both at once, and there was never a CPU left to arm it for. The old test had the same gap.

Lateness and refusals are logged. A device that refuses every time still fails the test: the kernel takes it out of service, and the CPUs are then no longer in the group.

Set aside:

| Option | Why not |
|---|---|
| A larger bound, or one on the most punctual timer | 8.0 ms is over the 5 ms that tells a one-shot timer from a periodic tick |
| A bound measured on the machine first | The load changes between the measurement and the test |
| Running the test again after a failure | A kernel that is wrong now and then would pass |

**Reference**
The way of judging: none, this project's own test. The mechanism it judges is that of Linux `tick_handle_oneshot_broadcast()`, which also takes out the CPUs that are due and calls `tick_broadcast_set_event()` for the rest.

**Verification**
Under QEMU 11.1.1 TCG with 4 CPUs.

- Under the load above: 24 of 24 runs passed. In 20 of them the median or the 200 ms of the old test were exceeded, and a device refused a deadline twice.
- On a quiet host: 24 of 24 passed. The 1 ms timers fired a median of 289 to 384 µs late, the 3 ms ones 800 to 902 µs.
- On a Fair build: 6 of 6 on a quiet host and 6 of 6 under the load.
- Kernels with a fault put in on purpose, the new test twice for each and the old one once:

| Fault | New | Old |
|---|---|---|
| the group records no deadline | told | told |
| it records none for one of the CPUs | told | told |
| it forgets one deadline in 8 | told | passed |
| the handler does not arm the device for the CPUs left | told | passed |
| the handler drops the deadlines of the CPUs left | told | passed |
| the device is armed for the latest deadline | told | passed |
| no IPI is sent | told | told |
| one IPI in 16 is not sent | told | told |
| one arming in 10 is reported done and is not | told | told |
| the HPET refuses always | told | told |
| the HPET is armed 10 ms late always | **passed** | told |

- `./ours test`, both images. Round-robin: host tests 206 passed, `ktest` 186 passed, 40 skipped. Fair: 206 passed, `ktest` 208 passed, 18 skipped. `scripts/test_ci.py`: 13 passed. `clang-tidy` reports nothing on the changed files.
- Not measured: a CI runner, and hardware.

**Deliberately not done**
- A device that takes a deadline and fires late, by the same amount every time, is not found by this test any more, nor by another. That is the HPET driver's part and not the group's. It cannot be told from a busy host by how late a timer is; a test of the driver that reads back what it wrote could tell.
- `Timer.ForwardLatenessHoldOffAndRestartCancel` stays out of CI: it does judge lateness (`docs/repairs/261215/ci.md`).

**How it was found**
A ring in memory recorded each deadline set, each arming, each interrupt and each IPI, and was printed at the end of a run, so that printing did not change the timing. The load had to be tried out: 40 busy threads do nothing to emulators of the normal class, and a boot under them hangs, so they start once the machines are up.

The first version of the test, with timers of 1 ms on both CPUs, passed three more of the fault kernels. In two of them the handler neglects the CPUs that are left: the looks were right and never saw such a moment, because the CPUs ran in step. In the third, one arming in 10 not made, the device still fired for an older deadline within 5 ms and no timer was lost. Without the fault kernels this would have been taken for a test of all three.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. The group's record no longer holds a CPU's deadline. When is that right, and why must the clock be read after the record?
2. Why is a timer that has not fired after 200 ms no evidence of a lost one, and what shows that none was lost?
3. Why did two CPUs with timers of the same length never test that the device is armed again for the CPU that is left?
