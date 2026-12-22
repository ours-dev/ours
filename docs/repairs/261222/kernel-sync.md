# kernel-sync outstanding repairs

## 1. Threads contending one Mutex back to back fall into a convoy, and nearly every acquire then parks a thread and wakes a halted CPU

**Severity**
Medium: throughput only; no thread stops for long and every result is right. It takes at least three threads on three CPUs taking one `Mutex` again and again, and has only been seen on the emulator.

**Symptom**
`handlelookup.bench` runs four threads, one pinned to each CPU, that each take the handle table's `Mutex` 2000 times back to back. A round takes about 2.3 ms; now and then one takes 20 to 800 ms, and the threads that are in it finish together at the end.

**Cause**
The round does not stall: the lock keeps changing hands, slowly. `Mutex::release_slowpath()` hands the mutex to the thread at the head of the queue, which is parked on a CPU that is halted in its idle thread, and wakes it. The releaser asks again at once, finds `Contended` set because two others are still queued, and parks without spinning (`acquire_slowpath()` leaves its loop on `Contended`). When the new owner releases, the queue is as long as before, so it goes on until fewer than three threads are taking the lock. What makes the first thread give up its 150 us of spinning was not traced.

Measured on 2026-12-22 at `3e9ba9453`, debug kernel, with temporary counters and a timeline that are not committed. Rounds are those of `table-4t-own` and `table-4t-same`, slow means over 20 ms, a hand-off is a release that gives the mutex to a queued thread, and wake-to-run is the time from that release to the new owner being back from its park.

| Configuration | Boots | Slow rounds | Slow round | Round time per hand-off (median) | Wake-to-run, mean (median of rounds) / longest |
|---|---|---|---|---|---|
| Default (`oneshot=true`, 4 CPUs) | 8 | 28 of 480 | 20 to 746 ms | 114 us | 99 / 613 us |
| `log verb=level level=info` | 2 | 6 of 120 | 47 to 206 ms | 32 us | 25 / 267 us |
| `kernel.time.oneshot=false` | 8 | 115 of 480 | 29 to 784 ms | 108 us | 93 / 1234 us |
| `SMP=2`, two threads | 8 | 0 of 480 | longest round 4.1 ms | None | None |

- A fast round has no hand-off at all. A slow one has 115 to 7409, about one for each park.
- No waiter was lost and no virtual CPU was left unrun for long: the longest wake-to-run of any run is 1.2 ms. For most of a slow round the mutex belongs to a thread that has been handed it and has not run yet.
- One hand-off, from the timeline at level info, in microseconds from the release: 0 new owner published, 5 reschedule IPI sent, 12 the IPI handler runs on the halted CPU, 22 the halt returns, 36 the idle thread switches to the new owner, 39 the new owner releases and hands on. The releaser parks meanwhile, and its priority donation sends the new owner's CPU a second reschedule IPI, because that CPU still runs its idle thread (`Scheduler::Pi::common()`).
- The debug kernel pays three to four times more per hand-off for `log::trace("IPI-Resched on CPU[{}]")` in `x86_handle_ipi_resched()`, which writes to the serial port from the interrupt handler before the woken thread can run. The release kernel has no such line and still has slow rounds (104 ms in `docs/perf/261222/handle-lookup/baseline-rel.csv`).
- The tick mode is not the cause. The slow counts of the two tick modes are not comparable: other QEMU machines loaded the host during part of these runs.
- With two threads a hand-off leaves the queue empty, so the releaser spins and gets the lock without parking: at most 2 hand-offs in a round. The benchmark refuses fewer than four CPUs, so this run had its `THREADS` set to 2.

The emulator does not make the convoy; it sets the price of a wake, and so how long a round takes. On hardware a halted CPU wakes in a few microseconds, so rounds would be far shorter while still parking and waking on nearly every acquire. That has not been measured.

**Change**
None chosen: this is performance work, and the choice is the user's.

- a) Remove the trace line in `x86_handle_ipi_resched()`. Small; it makes a debug kernel's hand-off cheaper and leaves the convoy.
- b) Release leaves the mutex free and wakes the head of the queue, a running contender may take it first, and the mutex is handed over only to a waiter that was woken and lost. This ends the convoy. It changes what `release_slowpath()` guarantees, the queue's ownership and priority inheritance included, and needs a fairness bound.
- c) Keep the hand-off and accept the cost: it is fair and keeps priority inheritance simple, and only a loop that does nothing but take one lock pays it. The acceptance below then becomes this explanation.

Ruled out: a change to the timer or to the idle loop's wake-up. The measurements show every wake arriving.

**Reference**
The hand-off follows Zircon's `Mutex::ReleaseContendedMutex()`. Linux's mutex has the shape of (b): a woken waiter competes for the lock, and `MUTEX_FLAG_HANDOFF` forces a hand-off only for one that was passed over. The Linux part is from memory, not re-read.

**Acceptance**
For (a) or (b): `python3 scripts/kshell_run.py --out out/bringup.x86 'handlelookup.bench all samples=30'` prints no `handlelookup.bench: slow:` line in ten boots. (a) alone is not expected to reach that.
