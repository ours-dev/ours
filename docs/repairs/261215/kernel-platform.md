# kernel-platform outstanding repairs

## 1. The console read spins in the kernel until a byte arrives, which starves every other thread on a one-CPU machine

**Severity**
Medium: only a one-CPU machine with a disk is affected in a way that fails a check, but on any machine the rel image's interactive shell holds one CPU busy for as long as it waits for input.

**Symptom**
`SMP=1 DISK=<plain GPT disk> python3 .agents/skills/verify/scripts/boot_check.py --only rel --no-tests` fails with `no "routing_checks: passed" ... within 60s`, and with a 200 s timeout the same boot is still working through `/disk` and ends in a different failure. An NMI at 15 s reports cpu0 in thread `shell`, interrupts on, in `debug_console_read()` called from `debug_read_shim()`. The same boots with `SMP=2`, `SMP=3` and `SMP=4` pass in 5 s, a diskless `SMP=1` passes, and the failure is the same with `time_oneshot=false` and before the ChainSpinLock commits, so it is not the tick and not the locks. With a temporary `Thread::Current::yield()` in the loop the disk checks run to their end on one CPU.

**Cause**
`ours::platform::debug_console_read()` (`kernel/platform/pc/debug_console.cpp`) loops on `receive_ready()` and `arch::spin_hint()` until the serial port has a byte: no wait queue, no timeout, no yield. The rel image gives COM1 to the user shell (`kernel.shell=false`), whose read call is that loop, so from the moment the shell is waiting for input its thread is runnable all the time and never gives the CPU up of its own accord. With one CPU, btreefs, the volume manager, the block driver and the checks share what is left; each of the many round trips of the `/disk` checks has to wait for the spinner's slice to end.

**Change**
Options, with the first recommended:
- Block the reader: take the COM1 receive interrupt (IRQ 4) and wait on a wait queue that the interrupt handler wakes, so a thread waiting for input costs nothing. A design decision, since the platform layer has no interrupt-driven input today.
- Yield inside the loop. It is what the probe did and it is enough for the checks, but the shell still spins, and on two CPUs it still burns one of them.
Ruled out: a timeout on the read, which changes what the call means to its callers without removing the spin.

**Reference**
None, this project's own design.

**Acceptance**
`SMP=1 DISK=<plain GPT disk> python3 .agents/skills/verify/scripts/boot_check.py --out out/<dir> --no-tests --only rel` reaches `routing_checks: passed` within the default timeout. This item hides the one in `btreefs.md` for this date, so the second can only be checked once this one is fixed.
