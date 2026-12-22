# kernel-sync outstanding repairs

## 1. Four CPUs contending one Mutex now and then make no progress for 80 to 445 ms

**Severity**
Medium: every thread of the contention stands still for up to half a second; seen only under a loop that does nothing but take the lock, on the emulator.

**Symptom**
`handlelookup.bench` runs four threads, one pinned to each CPU, that each take the handle table's `Mutex` 2000 times back to back. A round usually takes 2 to 8 ms. In six boots on 2026-12-22 (three of the release kernel, three of the debug kernel), 6 of the 360 such rounds took 80, 105, 227, 288, 362 and 445 ms (`docs/perf/261222/handle-lookup/baseline-rel.csv`, `baseline-dbg.csv`). In a slow round all four threads start within 21 us of each other and three or four of them finish together at the end. No case of the benchmark that takes no mutex had a slow round.

**Cause**
Not established. That the threads finish together says none of them got on while the round stalled, as when the lock is left to a waiter that does not run. Whether the waiter is not woken, woken and not run by its CPU, or the emulator leaves that virtual CPU unrun is not known: nothing has been traced, and nothing has run on hardware.

**Change**
Find the cause before changing anything. Record, for a slow round, the `Mutex`'s owner and when the waiter it was handed to was woken and first ran; then repeat with `kernel.time.oneshot=false` and with `SMP=2`.

**Reference**
None, this project's own design.

**Acceptance**
`python3 scripts/kshell_run.py --out out/bringup.x86 'handlelookup.bench all samples=30'` prints no `handlelookup.bench: slow:` line in ten boots, or the cause is shown to be the emulator's.
