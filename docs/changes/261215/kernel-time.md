# kernel-time changes

## Title: a clock-event device says whether it is one CPU's own, so a one-CPU boot no longer runs the PIT one-shot (2026-12-15)

**Files**
- `kernel/include/ours/time/clock_event_device.hpp` — new `Feature::PerCpu`; the constructor's comment says that a per-CPU device passes the feature and a one-CPU mask
- `kernel/kernel/time/clock_event_device.cpp` — `enroll()` refuses a device that claims `PerCpu` with a mask that is not exactly one CPU
- `kernel/kernel/time/tick_device.cpp` — `is_percpu()` reads the feature and the mask; `check_preferred()` prefers a per-CPU device to a global one by that test and no longer compares masks
- `kernel/include/ours/time/tick_device.hpp` — the comment on `is_percpu()`
- `kernel/arch/x86/apic/local_apic.cpp` — the LVT timer enrolls with `Feature::Oneshot | Feature::PerCpu`
- `kernel/tests/tick_fallback_test.cpp` — the fake device takes `per_cpu`; new test `TickFallback.ADeviceThatDoesNotSayPerCpuIsNotAskedForOneshot`
- `kernel/tests/tick_replace_test.cpp` — the four fakes that stand for a CPU's own device say `PerCpu`
- `docs/repairs/261215/kernel-time.md` — deleted, its one item is this change

**Symptom**
`SMP=1 python3 .agents/skills/verify/scripts/boot_check.py --only rel` failed with `CPU[0] tick device I8253 failed and no other device can serve it; the CPU has no tick`, and the boot then printed nothing more: cpu0 sat in `apic_calibrate_clock()` waiting for jiffies that nothing advanced. `SMP=2` and `SMP=4` passed.

**Cause**
`TickDevice::is_percpu()` decided "this device is the CPU's own" by `dev.cpumask() == CpuMask::of(cpu)`. The mask says which CPUs a device can interrupt, and that is a fact about the machine as much as about the device: the PIT and the HPET can interrupt every CPU, and on a machine with one CPU "every CPU" is `{0}`, exactly the mask of a device that belongs to CPU 0. So the same PIT is a global device on two CPUs and the CPU's own on one, and only the first is what the code was written for.

Taken for the CPU's own, the PIT got the one-shot tick (`wants_oneshot_tick()`), which is meant for a timer that nothing else shares. A one-shot tick device is armed only for what the CPU's timer queue holds. At that point in the boot the queue is empty, so `reprogram_locked()` asked for `INFINITE_TIME`, `arm_or_park()` switched the device to `OneshotStopped`, and the PIT driver has no `stop_oneshot` slot, so `ClockEventDevice::stop_oneshot()` answered `Unsupported`. The tick device counted that as a device that refuses deadlines, three times, and retired the PIT. The HPET it moved to parks fine and runs no tick either, because the queue is still empty. The APIC calibration measures the timer against jiffies and jiffies advance only on a tick, so it polled for its whole bound and the boot stopped there. With two CPUs the PIT is global, keeps the periodic tick through the calibration, and the LVT timer, enrolled after it, takes over.

The mask had a second effect in the same place. `check_preferred()` took a device whose mask differs from the current one as a per-CPU device replacing a global one. On one CPU the LVT timer's mask and the HPET's are equal, and the LVT timer's rating is lower, so even after a successful calibration it would not have displaced the HPET: the machine would have kept a global device as its tick for good.

**Change**
The driver now says it. `Feature::PerCpu` is a bit in the device's feature word, and the local APIC timer is the only device that sets it:

```cpp
// before
return dev.cpumask() == CpuMask::of(cpu);

// after
return dev.has_feature(ClockEventDevice::Feature::PerCpu) && dev.cpumask() == CpuMask::of(cpu);
```

The mask is kept in the test because a per-CPU device has to belong to *this* CPU, and the feature says only that the device is somebody's own. `enroll()` checks the pair at enrollment: a device that claims `PerCpu` with a mask that is not exactly one CPU is a driver bug, logged and refused, with a debug assertion, as a missing method already is.

`check_preferred()` read the mask for "per-CPU replaces global" and now asks the same question as everyone else:

```cpp
// before
return newdev.rating() > m_clkdev->rating() || newdev.cpumask() != m_clkdev->cpumask();

// after
auto const cpu = Cpu::id();
return newdev.rating() > m_clkdev->rating() ||
       (is_percpu(newdev, cpu) && !is_percpu(*m_clkdev, cpu));
```

The placeholder device a fresh `TickDevice` starts with is told apart by rating alone now (0, below every real device), and the comments that said it was told apart by its empty mask were rewritten.

Rejected:
- Giving the PIT a `stop_oneshot` slot alone: the queue is still empty, so the HPET would park and the tick would stay missing.
- `time_oneshot=false` on one CPU: it hides the wrong test and makes the one-CPU machine a different configuration from every other.
- Calibrating against the clock source's counter instead of jiffies: larger, and it leaves the next one-CPU case with the same wrong test.

**Reference**
None, this project's own design. The user chose, on 2026-12-15, that the device declares it at enrollment over reading it from a mask.

**Verification**
- Build of `out/bringup.x86`: ok. clang-tidy on `tick_device.cpp`, `clock_event_device.cpp` and `tick_fallback_test.cpp`: no diagnostic on changed lines.
- `boot_check --no-tests`, default arguments:

  | SMP | dbg | rel |
  |---|---|---|
  | 1 | PASS, 48 passed, 5 skipped | PASS, 7/7 required |
  | 2 | PASS, 48 passed, 5 skipped | PASS, 7/7 required |
  | 4 | PASS, 48 passed, 5 skipped | PASS, 7/7 required |

  Before the change `SMP=1` failed on rel.
- On `SMP=1` the log now has `APIC timer: 999994989 Hz at divisor 1` and `CPU[0] tick device LVT runs one-shot`: the PIT ticks periodically through the calibration and the LVT timer takes over after it.
- Full `boot_check` on four CPUs: dbg PASS, rel PASS 7/7, host-tests 186 passed, ktest 109 passed, 0 failed, 17 skipped (108 before, the new test is the one more).
- The new test, run with the old line `return dev.cpumask() == CpuMask::of(cpu);` put back, failed: the fake device was asked for one-shot once. With the change it passes.
- `ktest sel=TickFallback.*:TickReplace.*:TickBroadcast.*`: 4 passed on four CPUs; on one CPU 2 passed and 2 skipped (`TickReplace.GivesUpARefusingDeviceAndKeepsItsTimers` needs a global timer device and a second CPU, `TickBroadcast.ServesTicksThroughAGroup` needs a global device that can be armed for one instant).
- One full run on four CPUs failed on rel with `routing_checks: /disk file write = PeerClosed`; ten diskless rel boots of the same build and the full run repeated all passed. That check does not touch time. It is recorded as its own item, not part of this change.
- Not measured: a machine with one CPU and the HPET missing, and `time_oneshot=false` on one CPU (unchanged by this, not run).

**Deliberately not done**
- The PIT's missing `stop_oneshot` slot. With the PIT global it is never one-shot on its own CPU, so nothing asks. A device that is per-CPU and lacks the slot would hit the same refusal, and the answer then is to give that driver the slot.
- Marking the HPET channels per-CPU. They can interrupt any CPU, so they are global.
- A per-device interrupt-affinity query for `check_percpu()`, which its comment still lists as missing.

**How it was found**
`SMP=1` was run to rule out an SMP race and failed on one line that the verifier's early stop made look like a single error. Booting without the early stop (`boot_free.py`) showed 5669 bytes in 40 s: a stall, not an error. An NMI injected at 15 s on the dbg image printed cpu0 in `calibrate_once()` with interrupts on, so the CPU was waiting for time. The log before it said the PIT had run one-shot and been retired; a temporary line in `timer_queue.cpp` (reverted) printed the refusal as `NotSupported` for a deadline of `INFINITE_TIME`, which led to the missing `stop_oneshot` slot. `time_oneshot=false` passing on one CPU placed the cause in the one-shot decision, and reading `is_percpu()` showed the mask.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why is "this device's mask is exactly this CPU" not a statement about the device, and which machine makes it false?
- What does a one-shot tick device do when the timer queue is empty, and why can the PIT not do it?
- Why does a device that is not per-CPU keep the periodic tick through the APIC calibration, and what is the calibration waiting for?
