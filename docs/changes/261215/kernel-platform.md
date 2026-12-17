# kernel-platform changes

## Title: the console read sleeps until the UART interrupts, and no longer spins in the kernel (2026-12-16)

**Files**
- `kernel/platform/pc/debug_console.cpp` — `ConsoleInput`: attaches COM1's line at init, wakes one reader from the receive interrupt, polls with a sleep when the line cannot be attached
- `kernel/platform/include/ours/platform/debug_console.hpp` — the comment says the caller sleeps and can be interrupted
- `system/service/init/test/routing_checks/routing_checks.cpp` — `check_acpi_route()` expects `interrupt_map` to refuse COM1's pin as it does the timer's
- `kernel/tests/interrupt_line_test.cpp` — the kernel owns two lines on this machine, not one, and COM1's is one of them
- `docs/repairs/261215/kernel-platform.md` — deleted, its one item is this change
- `docs/repairs/261215/btreefs.md` — the item no longer needs a probe to be seen

**Symptom**
`SMP=1 DISK=<plain GPT disk> python3 .agents/skills/verify/scripts/boot_check.py --only rel --no-tests` failed 3 of 3 with `no "routing_checks: passed" ... within 60s`: the disk checks, a few seconds of work on two or more CPUs, were still working through `/disk` after a minute. An NMI at 15 s reported cpu0 in thread `shell`, interrupts on, in `debug_console_read()`.

**Cause**
`debug_console_read()` looped on the UART's line status register with `arch::spin_hint()` until a byte arrived: no wait queue, no timeout, no yield. The rel image's COM1 belongs to the interactive shell, whose read is that call, so from the moment the shell is waiting for input one thread is runnable for good, and it is running inside a system call. With two or more CPUs the others carry the work and the spinner holds one of them; with one CPU btreefs, the volume manager, the block driver and `routing_checks` share what a spinner leaves, and every round trip of the `/disk` checks has to wait for the spinner's slice to end before the next hop can run. Nothing was ever wrong with any of them: a thread that waits for an event outside the machine has to be asleep, because only a sleeping thread costs nothing.

It was invisible until the one-CPU boot worked at all (`kernel-time.md`, 2026-12-15): before that fix `SMP=1` stopped in the APIC calibration, so no one-CPU boot had ever reached a disk check.

**Change**
The reader sleeps on an `Event`, and the UART's receive interrupt wakes it:

```cpp
// before
while (count == 0) {
    if (receive_ready()) { buffer[count++] = normalize(receive_byte()); break; }
    arch::spin_hint();
}

// after, in ConsoleInput::read(), with m_lock held
while (!receive_ready()) {
    if (auto const waited = wait_for_byte(); waited != Status::Ok) { return waited; }
}
// wait_for_byte(): outb(IER, RECEIVED); if (receive_ready()) return Ok; return m_received.wait(infinite);
```

Four decisions, each with the interleaving it answers:
- **The interrupt only wakes, and the handler turns the UART's receive interrupt off before it does.** The bytes stay in the FIFO until a reader takes them, as they did, so the interrupt needs no buffer. A byte nobody has read yet would otherwise keep the pin up, which on a level pin is an interrupt storm and on an edge pin is silence after the first one; with the interrupt off at the UART the pin is down either way. The reader turns it on again before it sleeps.
- **Turn the interrupt on first, look second.** A byte that arrived before the interrupt was on is seen by the look; one that arrives after raises the interrupt, and the event keeps one wake (`AutoUnsignal`) for a wait that has not started yet. There is no gap a byte can fall into. A stale wake costs one more trip round the loop.
- **One reader at a time, under a mutex.** A wake belongs to one reader. Two readers asleep on the same event would wake one of them, and the other would sleep on with the interrupt off and a byte waiting.
- **The line is attached at init, not by the first read.** The first version attached on the first read and `routing_checks` failed: it expects `interrupt_map` to refuse the pins the kernel holds, and with a lazy attach what the kernel holds would depend on whether anyone had read the console yet. At init (`InitLevel::Irq + 1`) the kernel holds COM1's line, `Permanent`, from the start, as it holds the timer's, and the two tests that named the timer's line as the only one now name both.

When the line cannot be attached (no ISA line for it, or the attach is refused) `init()` logs a warning and the readers poll the UART every millisecond with a sleep, which is the old behaviour without the spin.

Rejected:
- A `Thread::Current::yield()` in the old loop. It was the probe that proved the cause, and it is enough for the checks, but the shell still spins and on two CPUs it still burns one.
- A timeout on the read, which changes what the call means to its callers without removing the spin.
- Buffering the bytes in the interrupt handler. It needs a ring and a policy for when it is full, for nothing the FIFO does not already do.

**Reference**
None, this project's own design. The line, its `Permanent` attach and the `Handled` answer follow how the kernel's timer takes its line (`arch_time_init()`).

**Verification**
- Build, and clang-tidy on `debug_console.cpp` and `interrupt_line_test.cpp`: no diagnostic.
- `SMP=1` with a plain GPT disk, rel: before, 3 of 3 failed at the 60 s timeout; after, 3 of 3 reach the end of the boot in about 5 s. They still fail three `routing_checks` lines (`/disk rmdir`, `unlink twice`, the listing), which are the item in `btreefs.md`.
- An NMI at 15 s on the same boot reports cpu0 in `Idle/0`, not in `shell`.
- A command typed on the serial port of the same boot (`help`) is answered by the shell, so the interrupt does wake the reader.
- Full `boot_check` with the GPT disk on four CPUs: dbg PASS 48, rel PASS 7/7, host-tests 186, ktest 119 passed, 0 failed, 17 skipped.
- `SMP=1` diskless and `SMP=2` with the GPT disk: dbg and rel PASS 7/7. One VG disk, two VG disks: PASS; the zero-filled disk still fails with `disk checks not run`, as intended.
- Not measured: a real UART (OUT2 and the character-timeout interrupt are the emulator's), the poll fallback (the line is always attachable here, so it never ran), and a reader killed while it sleeps (the wait is interruptible, returning that status with nothing read).

**Deliberately not done**
- The FIFO's trigger level. The boot console sets 14 bytes; a single key press reaches the reader through the character-timeout interrupt, a few character times later, and changing the level would clear the FIFOs the kernel's own output is queued in.
- The other platforms' `debug_console_read()`, which return without waiting.
- A check in `boot_check.py` for one CPU with a disk. This item was invisible for as long as nothing booted that way, so the way to keep it visible is that command in the verify routine; that is the user's to decide.

**How it was found**
A merge check, `SMP=1 DISK=gpt.img` on rel, failed 3 of 3 after the tick change had made one-CPU boots possible. An NMI report named the thread and `debug_console_read`; the same failure with `time_oneshot=false` and on the tree before the ChainSpinLock commits ruled out the tick and the locks; a temporary `yield()` in the loop turned a timeout into a boot that ended, which is how the spin and the item in `btreefs.md` behind it were told apart.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does the interrupt handler turn the UART's receive interrupt off before it wakes the reader, and what would a level pin do if it did not?
- Why must the reader enable the interrupt before it looks at the line status register, and not after?
- Why is the serial line attached at init and not by the first read, and which two tests told the difference?
