# kernel-time outstanding repairs

## 1. A one-CPU boot with kernel.time.oneshot=true gets no tick and stalls in the APIC timer calibration

**Severity**
Medium: only a machine with one CPU is affected, but every dev image boots one-shot (since `ae4216976`, 2026-10-11), and `SMP=1`, the way the verify skill rules out an SMP race, does not boot.

**Symptom**
`SMP=1 python3 .agents/skills/verify/scripts/boot_check.py --only rel` fails with `CPU[0] tick device I8253 failed and no other device can serve it; the CPU has no tick`. The kernel then moves the tick to the HPET and prints nothing more. A dbg boot sent an NMI after 15 s reports cpu0 in thread `boot` with interrupts on, in `calibrate_once()`, called from `apic_calibrate_clock()` and `init_bsp_apic_timer()`. With `SMP=2` and `SMP=4` no PIT line is printed and the boot passes; with `time_oneshot=false` (`tools/set.py bringup.x86 --args time_oneshot=false`) `SMP=1` and `SMP=4` both pass 7/7.

**Cause**
Three steps, each measured on the SMP=1 boot.
- `TickDevice::is_percpu()` is `dev.cpumask() == CpuMask::of(cpu)`. With one CPU the mask of every global device, all CPUs, is that CPU's mask, so the PIT looks like the CPU's own device and `wants_oneshot_tick()` puts it in one-shot. With two or more CPUs the PIT is global and keeps the periodic tick.
- In one-shot the timer queue arms the device only for what the queue holds, and at this point it holds nothing: `reprogram_locked()` asks for `INFINITE_TIME`, `arm_or_park()` switches the device to `OneshotStopped`, and the PIT driver has no `stop_oneshot` slot, so `ClockEventDevice::stop_oneshot()` answers `Unsupported`. The tick device counts that as a refusal, three times, retires the PIT, and finds no other device. The HPET that takes over parks fine, and runs no tick either, because the queue is still empty.
- `apic_calibrate_clock()` measures the APIC timer in jiffies: `wait_for_jiffies()` polls `ClockSource::Default::read()` for up to 10^9 spins, and with no tick nothing advances it.
The fix to the third step cannot be made by the second alone: a PIT that parks would leave the same empty queue and the same missing tick.

**Change**
Options, with the first recommended:
- Make "per-CPU" a property the driver declares when it enrolls (the local APIC timer yes, the PIT and the HPET no) and have `is_percpu()` read it. On one CPU the PIT then ticks periodically until the local APIC timer is enrolled after the calibration, as it does on two. `is_percpu()` has other callers (`check_new_device()`, `pick_replacement()`, `tick_replace_test.cpp`) that need reading first.
- Calibrate against the clock source's counter instead of jiffies, so that the calibration does not need a tick. Larger, and leaves the PIT's missing `stop_oneshot` for the next one-CPU case.
Ruled out: giving the PIT a `stop_oneshot` alone (the stall stays), and `time_oneshot=false` on one CPU (hides the wrong test).

**Reference**
None, this project's own design.

**Acceptance**
`SMP=1 python3 .agents/skills/verify/scripts/boot_check.py --out out/<dir> --no-tests` passes on both images with the default arguments, and the standard four-CPU check is unchanged.
