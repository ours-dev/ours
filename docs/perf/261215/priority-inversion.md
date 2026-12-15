# priority-inversion: performance report

**Date**: 2026-12-15
**Status**: Measuring

## Question

`Mutex` blocks a contender correctly but does no priority inheritance (`docs/repairs/260915/sync-mutex.md` item 1): a low-priority thread that holds one can keep a high-priority thread waiting for as long as threads of medium priority take the CPU from it. That repair item says nobody sees it because only equal-priority threads run. On 2026-12-15 the user asked for priority inheritance next, step by step, and for the problem to be shown with numbers first.

What "priority" means here decides what there is to show. A priority is a weight (`BaseProfile`, `kernel/include/ours/task/scheduler_profiles.hpp`, through `priority_to_weight()` in `scheduler_common.hpp`): 32 levels, each 49/40 = 1.225 times the one below. Only the Fair discipline reads a weight. The default discipline (`sched_normal_discipline = "rr"`) is round-robin: every runnable thread gets the same slice, 64 ms, whatever its weight. So under Fair a medium thread takes CPU from a low one by its weight, and under round-robin it takes an equal share. Neither starves the holder outright, which is why the figure is a stretch of the critical section and not a hang.

The question this report answers is how much longer the high thread waits than the holder's own work needs, under each discipline.

## Method

- **Machine and build**: QEMU `x86-64` (`tcg`) with 4 CPUs on a 15-core macOS host, `dbg` image, `lockdep_enable=false`, commit `9055b4e0b` (`82d47ec1a` plus `inversion.bench`) plus the `boosted` cases and `Profile::recompute_effective_profile()`. Not hardware numbers: the emulator's speed follows its host's load. Every metric is a time the scheduler's own decisions make, none needs a cache or a TLB, so `bench::Run` marks them `AnyMachine`.
- **Builds**: `python3 tools/set.py bringup.x86 --out out/pi` is the round-robin build, and `python3 tools/set.py bringup.x86 --out out/pi-fair --args 'sched_normal_discipline="fair"'` the Fair one. No source differs between them.
- **Benchmark**: `inversion.bench` (`benches/kernel/sched/inversion_bench.cpp`, `docs/changes/261215/benches-sched.md`). One round, with the controller on one CPU and everything else on another:
  - the medium threads (priority 16) start and run a register-only loop for good;
  - the low thread (priority 8) starts, takes the `Mutex` and does 300 ms of the same loop on a CPU alone inside it, counting the chunks it has done;
  - the high thread (priority 24) starts once the low one holds, notes the time and how many chunks the low one has left, and asks for the `Mutex`;
  - the low thread notes the time and releases; the high thread notes the time it holds it.
- **Weights**: a medium thread outweighs the low one 1.225^8 = 5.07 times, and the high one the medium as much.
- **Cases**: the number of medium threads, none (`alone`, the control), one (`1-medium`) and two (`2-medium`), and the same one and two with the holder started at the high thread's priority (`1-medium-boosted`, `2-medium-boosted`). A round runs the five in this order. The `boosted` cases were added later on 2026-12-15, and the whole set run again on the build with `Profile::recompute_effective_profile()` defined, which nothing calls yet, so no number here depends on it.
- **Metrics**:
  - `h wait`: from the high thread asking for the `Mutex` to holding it, in ms.
  - `l delay`: from the high thread asking to the low thread releasing, in ms. What the holder kept it waiting.
  - `h handoff`: from the release to the high thread holding, in ms. The `Mutex` is handed to the thread it wakes, so this is the wait to run and not to lock.
  - `l stretch`: `l delay` over what the chunks the low thread still had to do take alone, which the same round's `alone` measures, so one is no slowdown. Not printed for `alone`, where it is one by definition. `chunk` is that unit in ns, printed for `alone` only.
- **Command**: `SMP=4 python3 scripts/kshell_run.py --out <out> --command-timeout 600 "log verb=level level=info" "inversion.bench csv rounds=11"`, three boots of each build, the two taking turns; the rows after `inversion.bench: csv: ` are kept. The first of the 11 rounds in a boot is a warm-up and prints no rows.
- **Samples**: `n = 30` for each case and metric in each build (3 boots of 10 rounds, 200 rows a boot), in `priority-inversion/baseline-rr.csv` and `priority-inversion/baseline-fair.csv`.

## Baseline

### Round-robin (`baseline-rr.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 216.7 | 237.2 | 259.9 | 280.8 | 284.2 | 240.8 | 15.5 |
| alone | l delay | ms | 30 | 216.6 | 237.2 | 259.8 | 280.8 | 284.1 | 240.7 | 15.5 |
| alone | h handoff | ms | 30 | 0.041 | 0.063 | 0.0873 | 0.13 | 0.14 | 0.0668 | 0.0201 |
| alone | chunk | ns | 30 | 737.0 | 768.5 | 833.5 | 964.7 | 974.0 | 785.9 | 58.9 |
| 1-medium | h wait | ms | 30 | 474.0 | 490.3 | 512.5 | 575.8 | 598.6 | 495.2 | 22.2 |
| 1-medium | l delay | ms | 30 | 408.4 | 425.4 | 446.6 | 509.8 | 533.1 | 429.7 | 22.2 |
| 1-medium | h handoff | ms | 30 | 64.1 | 65.5 | 66.5 | 67.4 | 67.4 | 65.5 | 0.84 |
| 1-medium | l stretch | x | 30 | 1.51 | 1.79 | 1.90 | 1.99 | 2.02 | 1.79 | 0.0938 |
| 2-medium | h wait | ms | 30 | 733.5 | 750.9 | 763.9 | 774.7 | 777.5 | 752.3 | 9.22 |
| 2-medium | l delay | ms | 30 | 602.6 | 620.4 | 632.6 | 642.8 | 645.1 | 621.1 | 8.94 |
| 2-medium | h handoff | ms | 30 | 129.6 | 131.0 | 132.4 | 133.2 | 133.3 | 131.1 | 0.93 |
| 2-medium | l stretch | x | 30 | 2.19 | 2.61 | 2.77 | 2.84 | 2.85 | 2.59 | 0.15 |
| 1-medium-boosted | h wait | ms | 30 | 473.2 | 493.9 | 508.3 | 512.4 | 513.6 | 493.3 | 10.0 |
| 1-medium-boosted | l delay | ms | 30 | 408.4 | 428.2 | 442.4 | 446.6 | 447.5 | 427.7 | 10.0 |
| 1-medium-boosted | h handoff | ms | 30 | 64.4 | 65.8 | 66.4 | 66.5 | 66.6 | 65.6 | 0.63 |
| 1-medium-boosted | l stretch | x | 30 | 1.46 | 1.79 | 1.90 | 1.97 | 1.99 | 1.79 | 0.11 |
| 2-medium-boosted | h wait | ms | 30 | 743.8 | 752.4 | 772.4 | 900.1 | 947.8 | 760.6 | 36.6 |
| 2-medium-boosted | l delay | ms | 30 | 612.8 | 621.2 | 639.8 | 767.8 | 815.4 | 629.4 | 36.3 |
| 2-medium-boosted | h handoff | ms | 30 | 129.4 | 131.2 | 132.4 | 133.3 | 133.4 | 131.2 | 1.09 |
| 2-medium-boosted | l stretch | x | 30 | 2.26 | 2.63 | 2.82 | 3.29 | 3.47 | 2.63 | 0.22 |

### Fair (`baseline-fair.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 219.8 | 229.8 | 236.3 | 275.2 | 288.9 | 232.4 | 11.8 |
| alone | l delay | ms | 30 | 219.7 | 229.7 | 236.2 | 275.1 | 288.7 | 232.3 | 11.8 |
| alone | h handoff | ms | 30 | 0.04 | 0.07 | 0.0842 | 0.13 | 0.14 | 0.0693 | 0.0195 |
| alone | chunk | ns | 30 | 705.0 | 747.0 | 783.1 | 902.3 | 947.0 | 757.6 | 40.2 |
| 1-medium | h wait | ms | 30 | 1252 | 1271 | 1287 | 1301 | 1304 | 1272 | 11.2 |
| 1-medium | l delay | ms | 30 | 1252 | 1270 | 1287 | 1301 | 1304 | 1272 | 11.2 |
| 1-medium | h handoff | ms | 30 | 0.042 | 0.0675 | 0.0882 | 0.10 | 0.10 | 0.0693 | 0.0162 |
| 1-medium | l stretch | x | 30 | 4.46 | 5.52 | 5.63 | 5.86 | 5.94 | 5.50 | 0.23 |
| 2-medium | h wait | ms | 30 | 2381 | 2545 | 2588 | 2637 | 2639 | 2535 | 66.8 |
| 2-medium | l delay | ms | 30 | 2381 | 2545 | 2588 | 2637 | 2639 | 2535 | 66.8 |
| 2-medium | h handoff | ms | 30 | 0.042 | 0.066 | 0.0835 | 0.10 | 0.11 | 0.0664 | 0.0151 |
| 2-medium | l stretch | x | 30 | 8.95 | 11.1 | 11.5 | 11.9 | 12.0 | 11.0 | 0.56 |
| 1-medium-boosted | h wait | ms | 30 | 275.0 | 286.4 | 292.0 | 314.7 | 321.3 | 287.1 | 7.94 |
| 1-medium-boosted | l delay | ms | 30 | 275.0 | 286.4 | 291.9 | 314.6 | 321.2 | 287.1 | 7.92 |
| 1-medium-boosted | h handoff | ms | 30 | 0.042 | 0.0645 | 0.10 | 0.13 | 0.14 | 0.0684 | 0.0226 |
| 1-medium-boosted | l stretch | x | 30 | 1.11 | 1.24 | 1.29 | 1.30 | 1.30 | 1.24 | 0.0366 |
| 2-medium-boosted | h wait | ms | 30 | 210.3 | 351.1 | 360.7 | 471.2 | 515.1 | 327.8 | 67.2 |
| 2-medium-boosted | l delay | ms | 30 | 210.2 | 351.0 | 360.6 | 471.0 | 514.9 | 327.7 | 67.2 |
| 2-medium-boosted | h handoff | ms | 30 | 0.038 | 0.0625 | 0.0829 | 0.14 | 0.15 | 0.066 | 0.022 |
| 2-medium-boosted | l stretch | x | 30 | 1.34 | 1.52 | 1.57 | 1.73 | 1.78 | 1.50 | 0.0895 |

What they say:

- **Under Fair the inversion is the weight ratio.** The holder shares its CPU with threads that outweigh it 5.07 times each, so it runs one slice in 1 + 5.07 n and its critical section stretches by that. The medians, 5.52 with one medium thread and 11.1 with two, sit at the 6.07 and 11.1 the weights give. The high thread, which asked for a critical section that takes 229.8 ms on a CPU alone, waits 1271 ms and 2545 ms. Each medium thread added costs it the holder's whole critical section again, five times over.
- **Under round-robin the stretch is the number of threads sharing the CPU, in slices.** The holder gets an equal share, so the medians, 1.79 and 2.61, sit below the 2 and 3 an even split gives: the critical section is 237 ms, under four slices, so the stretch is quantised by slices and this report does not separate that from the split itself. What the high thread waits is longer than the delay: 490 ms and 751 ms.
- **The difference between the two is the handoff.** Under round-robin the high thread is queued behind the medium threads when the `Mutex` is handed to it, and waits out a slice of each: 65.5 ms and 131 ms, 64 ms apiece, which is `h wait` less `l delay` and not the lock's doing. Under Fair it runs within 0.2 ms of the release, because its weight puts it first. That wait is the high thread being a priority-blind queue's last, not an inversion, and priority inheritance does not touch it.
- **The `boosted` cases are the most inheritance could win back.** The holder is started at the high thread's priority, which is what inheritance would make of it, to within 4 percent: it would run at its own weight and the high thread's together. Under round-robin they come out as the cases without `boosted`, which is the control: 1.79 and 2.63 against 1.79 and 2.61, and the same handoff. Under Fair `l stretch` falls from 5.52 and 11.1 to 1.24 and 1.52, and `h wait` from 1271 ms and 2545 ms to 286 ms and 351 ms, against 229.8 ms alone. The weights alone would give 1.20 and 1.39 (one medium thread weighs 1/5.07 of the holder's weight then); the measured figures are a little above that, which this report does not explain. The ceiling is not the `alone` case.
- **Noise**: the `alone` rows are the floor, 229.8 and 237.2 ms with a spread of 12 to 16 ms. Under Fair `2-medium-boosted` has a tail (`h wait` p90 361 ms, p99 471 ms, max 515 ms): a few samples sit above the median, which these samples show and this report does not explain. `chunk` is 747 and 769 ns with a spread of 40 and 59 ns: a round the host slowed is told by it, and the unit of `l stretch` moves with it.

## Stages

None.

## Conclusion

The problem exists and is measurable, but only under Fair. There the high thread waits 5.5 to 11 times as long as the critical section needs, by the weights' own arithmetic about 5.07 times longer for each medium thread added. Under round-robin priority is not read at all, so a thread that inherits a higher one's priority changes nothing, and the `boosted` cases show it: round-robin has no inversion to fix, only the equal sharing and the handoff behind it, which inheritance does not reach.

What a stage that fixes it has to move is `l stretch` under Fair, from 5.52 and 11.1 towards the 1.24 and 1.52 the `boosted` cases reach, and `h wait` from 1271 ms and 2545 ms towards the 286 ms and 351 ms they reach. Nothing in the tree makes the scheduler run a thread at an inherited weight yet: `Scheduler::on_thread_base_profile_overrided()` is empty and `Scheduler::Pi::common()` is a skeleton nothing calls, so the effective weight, now computed by `Profile::recompute_effective_profile()`, never reaches a run queue.

Not done: a run on hardware; a smaller gap between the priorities (a gap of one level is 1.225, and the stretch with it); a holder on another CPU than the medium threads, where there is nothing to be outweighed by and no inversion; and a lock of another kind than `Mutex`.
