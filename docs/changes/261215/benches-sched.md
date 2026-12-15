# benches-sched changes

## inversion.bench measures how long a high-priority thread waits for a Mutex held by a low-priority one (2026-12-15)

**Files**
- `benches/kernel/sched/inversion_bench.cpp` — the `inversion.bench` console command: a low, a high and zero to two medium threads on one CPU, the low one holding a `Mutex` through a critical section of fixed work
- `benches/kernel/sched/BUILD.gn`, `benches/kernel/BUILD.gn` — the `inversion-bench` target, linked through `//benches/kernel:commands`
- `docs/perf/261215/priority-inversion.md` — the report that uses it, with its samples beside it

**Symptom**
Latent, cannot be triggered today: `docs/repairs/260915/sync-mutex.md` item 1 says a `Mutex` does no priority inheritance, so a low-priority holder can keep a high-priority thread waiting, and that nobody sees it because only equal-priority threads run. Nothing measured how long it keeps it waiting.

**Cause**
A priority here is a weight (`priority_to_weight()`, 1.225 times a level's neighbour below it), and a weight is read by the Fair discipline only. The default discipline is round-robin, which gives every runnable thread the same slice. So "a medium thread keeps the CPU from the holder" is a statement about Fair, and under round-robin the same setup measures something else: the holder's turns shared evenly with the medium threads.

**Change**
The bench runs the three kinds of thread on one CPU and the controller on another. The holder takes the `Mutex` and does a fixed number of chunks of register-only work inside it, publishing how many it has done. The high thread starts once the holder holds, notes the time and how many chunks the holder still has to do, and asks for the `Mutex`. Four metrics come out of it, in milliseconds except the stretch: the high thread's wait, the time the holder kept it waiting, how many times longer than the same chunks alone that was (the stretch, in the unit the round's own control measured), and the time from the release to the high thread running (the handoff). The cases are the number of medium threads: none (the control), one and two. The same source runs under either discipline, and the first line of a run says which.

Rejected: a calibration thread to give the unit. Its chunk cost 14 µs under Fair against 1 µs for the holder's in the same build, and about a quarter more under round-robin (990 ns against 770 ns). Giving the two the same step and keeping both states on the heap brought the Fair figure back to the holder's order, but the quarter stayed, and which of the two changes cured the first was not isolated. The round's control runs the holder's own code on the same CPU, so the unit is whatever a chunk costs there, and a calibration is left only to size the critical section (300 ms) once at the start of the command.

**Reference**
None, this project's own design: no Linux or Zircon benchmark times a priority inversion.

**Verification**
`inversion.bench csv rounds=11` on the round-robin and the Fair build, three boots each; the numbers are in `docs/perf/261215/priority-inversion.md`. `boot_check.py --out out/pi`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 7/7 required), host tests 186 passed, ktest 107 passed, 17 skipped. clang-tidy on the file: no finding in it. `inversion.bench` runs to completion under both disciplines, 120 raw rows a boot.

**Deliberately not done**
Priority inheritance itself, and a run on hardware: every metric is a time the scheduler's decisions make, but the emulator's own speed moves with its host, which the control of each round absorbs.

**How it was found**
None.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why does a medium thread not starve the holder outright under Fair, and what does the holder's share of the CPU depend on?
- Why is the handoff nearly zero under Fair and a whole slice per medium thread under round-robin?
- Why is the unit of the stretch measured in the same round, not once at the start of the command?
