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

## inversion.bench adds the cases that run the holder at the high thread's priority (2026-12-15)

**Files**
- `benches/kernel/sched/inversion_bench.cpp` — `Config::holder_priority`, and the cases `1-medium-boosted` and `2-medium-boosted`
- `docs/perf/261215/priority-inversion.md`, `docs/perf/261215/priority-inversion/baseline-rr.csv`, `docs/perf/261215/priority-inversion/baseline-fair.csv` — the whole set run again with them

**Symptom**
Latent: the baseline said how long the high thread waits without inheritance and not how much of that inheritance could win back, so a stage had nothing to be measured against.

**Cause**
Priority inheritance does not exist yet, so the best it could do cannot be measured by running it. It can by starting the holder at the weight inheritance would give it, which is its own and the high thread's together, and is within 4 percent of the high thread's alone.

**Change**
Two cases, one and two medium threads, whose holder starts at the high thread's priority. They need no scheduler change. Under round-robin, which reads no priority, they are a control: they have to come out as the cases without `boosted`, and do (stretch 1.79 and 2.63 against 1.79 and 2.61). Under Fair they show the most inheritance could win back: the stretch falls from 5.52 and 11.1 to 1.24 and 1.52, and the wait of the high thread from 1271 ms and 2545 ms to 286 ms and 351 ms.

**Reference**
None, this project's own design.

**Verification**
`inversion.bench csv rounds=11`, three boots of each build, 200 raw rows a boot. `boot_check.py --out out/pi`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 7/7 required), host tests 186 passed, ktest 107 passed, 17 skipped.

**Deliberately not done**
A holder boosted in the middle of its critical section: nothing in the tree reweights a running thread yet (`docs/changes/261215/kernel-task-sched.md`).

**How it was found**
None.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why do the `boosted` cases under round-robin have to match the others, and what would it mean if they did not?
- Why is a holder started at the high thread's priority within 4 percent of what inheritance would give?
- Why is the weights' arithmetic, 1.20 and 1.39, below what Fair measured, 1.24 and 1.52, and what does this report do about the difference?


## inversion.bench raises the holder in the middle of its critical section, and pins its loop to a page (2026-12-15)

**Files**
- `benches/kernel/sched/inversion_bench.cpp` — two `boost-mid` cases; a failed join names the thread, its state and CPU; the loop of a chunk is not inlined and aligned to 256 bytes
- `docs/perf/261215/priority-inversion/stage-1-rr.csv`, `stage-1-fair.csv` — the raw samples of Stage 1, kept with the report

**Symptom**
Latent: the `boosted` cases start the holder at the high priority, so they cannot say whether a weight changed while a thread runs reaches its run queue, which is what `Scheduler::on_thread_base_profile_overrided()` was written for (`docs/changes/261215/kernel-task-sched.md`). And a round that failed said only `a thread did not join`.

The loop is the other symptom, found by accident. After the join diagnostics were added, and with no change to the loop, a chunk cost 6.3 us in the rounds of the round-robin build, against 0.75 us before and 1 us in the calibration of the same boot, for every one of its boots and in no boot of the Fair build. Taking the diagnostics out again brought 0.73 us back.

**Cause**
The `boost-mid` cases are new. For the loop, the emulator (QEMU `tcg`) chains one translated block to the next only within a page, so a loop that crosses a page boundary goes back to the emulator's block lookup on every pass; the 5.5 us added, over the 500 passes of a chunk, is 11 ns a pass. Where the loop falls is the linker's to say and moves with any change to any file that comes before it, which is how adding a log call to the bench moved it. This is the explanation that fits and that the fix removes: that the loop sat across a page boundary in the slow builds was not looked at in a disassembly.

**Change**
- Two cases, `1-medium-boost-mid` and `2-medium-boost-mid`: the holder starts at the low priority, and the controller raises it to the high thread's through `Thread::override_base_profile()` a millisecond after the high thread asked for the Mutex (`BOOST_DELAY`), once it has parked on it. That is what priority inheritance does, done by hand, and the weight it gives, the high thread's alone and not the two together, is within 4 percent of it. A round waits for the high thread's `h_asking` flag, so it never raises a holder the high thread is not waiting for.
- `run_round()` joins through `join_named()`, which logs the thread (`high`, `low` or `medium`), whether it is running, ready, parked, sleeping or dead, and the CPU it names.
- `do_chunk()` is `[[gnu::noinline, gnu::aligned(256)]]`: the loop is well under 256 bytes, so a 256-byte start keeps it inside one page whatever the linker does. The chunk now includes a call, which the calibration includes as well; the critical section is sized from the calibration, so the `alone` case reads about 310 ms where it read about 235 ms before, and a Stage 1 time in ms is compared with a time of the same boots, not with the baseline files, which were measured with the inlined loop. `l stretch` is a ratio and compares across.

**Reference**
None, this project's own design.

**Verification**
`boot_check.py --out out/pi`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 7/7 required), host tests 186 passed, ktest 107 passed, 17 skipped; `--out out/pi-fair --no-tests`: both PASS. `inversion.bench csv rounds=11`, three boots of each build, 280 raw rows a boot. With the aligned loop a chunk costs 0.85 us in the round-robin build and 0.82 us in the Fair build, and the calibration 0.8 us in both. `clang-tidy` on the file: nothing on it.

**Deliberately not done**
- Looking at the slow build's disassembly to see the loop on the page boundary.
- Aligning the loops the other benches run, which may have the same exposure: this is the only one measured.
- A stress that raises a holder while `steal_work_from()` moves it.

**How it was found**
Stage 1 of `docs/perf/261215/priority-inversion.md`: the first collection of its samples had three of six boots fail, which is what the join diagnostics were added to look into, and the round-robin build was then 8 times slower in every round of every boot.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why does the `boost-mid` case wait for the high thread to have asked, and a millisecond more, before it raises the holder?
- Why is a time in ms measured with the aligned loop not comparable with the baseline files, and a stretch is?
- Why can a log call added to a file make a loop in the same file 8 times slower on an emulator, and what would it do on a CPU?

## switch.bench times a yield with another thread of the CPU waiting for it (2026-12-15)

**Files**
- `benches/kernel/sched/switch_bench.cpp` — the `switch.bench` kshell command
- `benches/kernel/sched/BUILD.gn`, `benches/kernel/BUILD.gn` — `sched:switch-bench`, linked through `//benches/kernel:commands`

**Symptom**
None; a benchmark that did not exist. The scheduler's own path (the pick, the put-back of the thread that leaves, the take-up of the one that comes) had no number of its own: `inversion.bench` and `steal.bench` measure what the scheduler decides, and the cost of one decision was in neither.

**Cause**
A change that makes the reschedule path shorter or longer needs a measure that has nothing else in it. The first change that asks is the schedule reference held by `SchedulerState` (`docs/perf/261215/schedule-ref.md`); the Mutex's priority inheritance, which adds work to this path, will ask next.

**Change**
Two threads are pinned to one CPU. The measured one calls `Thread::Current::yield()` 2000 times in a row and notes the time of the run; the other yields until told to stop. A sample is one run's time over 2000, in ns with three decimals. Five runs are made and dropped, then `samples=` (200 by default) are kept; `csv` prints each as `switch.bench: csv: <discipline>,yield,ns,<value>`, the format `scripts/perf_stats.py` reads.

- The metric is `AnyMachine` in `bench::Run`'s terms, since it is a time of work an emulator does too, and the header says what that does and does not mean: two runs of one kernel under one emulator compare, one emulated number is not a processor's.
- Under round-robin the two threads take turns, so each yield is a switch to the other thread and back. Under Fair a yield may return to the thread that made it, which costs less than a switch, so the figure is per yield and not per switch.
- `do_chunk()` is `[[gnu::noinline, gnu::aligned(256)]]` for the reason `inversion.bench`'s is (a hot loop that straddles a page runs several times slower under the emulator's translation).

**Reference**
None, this project's own benchmark.

**Verification**
`boot_check.py --out out/pi`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 7/7 required), host tests 186 passed, ktest 108 passed, 17 skipped. clang-tidy: no finding. `switch.bench samples=20` on both disciplines, SMP=4: 20 chunks of 2000 yields in 491 ms (rr) and 572 ms (fair). Not measured: how steady its samples are; the report that uses it gives that.

**Deliberately not done**
- A sleep-and-wake variant, which would exercise `enqueue_thread()`, `dequeue_thread()` and the unpark path that a yield does not reach.
- A run on the rel image: the commands are linked into the dbg image only, so what it times has the dbg image's assertions in it.

**How it was found**
Asked for by the question of what the schedule reference gains: the request was a change to the reschedule path, and nothing timed it.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why is a yield under Fair not always a switch, and what does that do to the figure?
- Why is the metric not a hardware one although no cache or TLB is named in it?
- Why does the bench pin both threads to one CPU?
