# x86-clock outstanding repairs

## 1. The HPET's periodic mode is programmed with the main counter running, and with no pause between the two comparator writes

**Severity**
Medium: not seen on QEMU, and nothing here was tried on hardware. On some of it the first tick would come only when the counter wraps, which hangs the boot in the local APIC calibration.

**Symptom**
Latent, cannot be triggered on QEMU. It would be on a chipset that needs either of the two.

**Cause**
`HpetChannel::set_mode_periodic()` (`kernel/arch/x86/kernel/time/hpet.cpp`) sets the mode, writes the first interrupt's time and then the period, back to back. Linux stops the main counter first, waits 1 us between the writes, and starts the counter again.

The stop has a recorded failure behind it. Linux once did what this kernel does, with the pause: a machine with 1000 ticks a second hung, because "the first value written to T0_CMP (when the main counter was not stopped) did not trigger an interrupt" until the counter had wrapped (`c23e253e67c9`). So the pause alone is not enough. No commit says what the pause is for; the likely reason is that some chipsets take a comparator write up to two HPET cycles late (the comment in `hpet_clkevt_set_next_event()`), and the second write must find `Tn_VAL_SET_CNF` cleared by the first.

**Change**
Not decided. Take both or neither, since only the pair is known to work. What stopping costs here: the HPET is also a clock source, and a user program reads its counter straight from a mapped page, so time stands still for both while it is stopped. The pause needs a clock other than that counter, and at `InitLevel::ReferenceTimer` none is calibrated yet.

**Reference**
Linux `hpet_clkevt_set_state_periodic()` (`arch/x86/kernel/hpet.c`), and its commits `c23e253e67c9` (stop the counter) and `7a6f9cbb3712` (the second write is needed on AMD 81xx).

**Acceptance**
A boot on hardware whose tick is the HPET's, with `CPU[0] tick moved from I8253 to HPET` in the log and the local APIC calibration finished. QEMU cannot tell the difference.

## 2. `set_mode_oneshot()` sets `Tn_VAL_SET_CNF` on a timer that is not periodic

**Severity**
Low: no effect seen on QEMU.

**Symptom**
Latent, not observed.

**Cause**
`HpetTimerRegs::ConfigAndCapRegs::set_mode_oneshot()` (`kernel/arch/x86/kernel/include/ours/arch/hpet_regs.hpp`) clears the periodic bit and then sets `Tn_VAL_SET_CNF`. That bit lets software write a periodic timer's comparator, and the HPET specification asks not to set it on a timer in one-shot mode (section 2.3.8, from memory, not re-read).

**Change**
Drop the second `set`, after reading that section.

**Reference**
Linux `hpet_clkevt_set_state_oneshot()`, which clears the periodic bit and leaves `HPET_TN_SETVAL` alone.

**Acceptance**
`./ours test` passes, `TickBroadcast.*` among its tests.
