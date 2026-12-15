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
- **Cases**: the number of medium threads, none (`alone`, the control), one (`1-medium`) and two (`2-medium`), and the same one and two with the holder started at the high thread's priority (`1-medium-boosted`, `2-medium-boosted`). A round runs the five in this order. Stage 1 adds two (`1-medium-boost-mid`, `2-medium-boost-mid`): the holder starts at the low priority and the controller raises it to the high thread's through `Thread::override_base_profile()` a millisecond after the high thread asked for the `Mutex`. The `boosted` cases were added later on 2026-12-15, and the whole set run again on the build with `Profile::recompute_effective_profile()` defined, which nothing calls yet, so no number here depends on it.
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

### Stage 1: `Scheduler::on_thread_base_profile_overrided()` reweights a running or queued thread

- **Commit**: `b2f591036` (`feat(task): Scheduler::on_thread_base_profile_overrided() puts a thread back in its run queue at its new weight`; `docs/changes/261215/kernel-task-sched.md`), with the bench of the commit after it (`docs/changes/261215/benches-sched.md`), which added the two cases and moved the loop of a chunk to an aligned, non-inlined function.
- **Decision and prediction**: the user approved the step on 2026-12-15: the dequeue, recompute and enqueue in `scheduler_pi.cpp`, so that raising a holder in the middle of its critical section takes effect, with `fair.cpp` untouched. No prediction: the user has paused them.
- **Samples**: `n = 30` for each case and metric in each build, three boots of 10 rounds each, in `priority-inversion/stage-1-rr.csv` and `priority-inversion/stage-1-fair.csv`. Same command as the baseline, with `rounds=11`. Three of the first six boots of this stage failed while the host was loaded (`docs/changes/261215/kernel-task-sched.md`, Verification); their samples are not here, and the six boots here are a later collection. Their `chunk` is the sample the aligned loop gives: 0.85 us and 0.82 us, as against 0.77 and 0.75 us in the baseline.

Round-robin (`stage-1-rr.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 283.2 | 309.2 | 320.6 | 354.9 | 368.3 | 308.0 | 15.7 |
| alone | l delay | ms | 30 | 283.1 | 309.1 | 320.6 | 354.9 | 368.2 | 308.0 | 15.6 |
| alone | h handoff | ms | 30 | 0.033 | 0.053 | 0.0711 | 0.0781 | 0.079 | 0.0539 | 0.0131 |
| alone | chunk | ns | 30 | 796.0 | 846.0 | 894.7 | 1014 | 1052 | 858.7 | 50.6 |
| 1-medium | h wait | ms | 30 | 600.0 | 621.1 | 638.0 | 651.9 | 654.2 | 622.5 | 12.6 |
| 1-medium | l delay | ms | 30 | 535.2 | 555.8 | 572.4 | 586.4 | 588.4 | 556.9 | 12.6 |
| 1-medium | h handoff | ms | 30 | 64.3 | 65.6 | 66.6 | 67.0 | 67.1 | 65.6 | 0.75 |
| 1-medium | l stretch | x | 30 | 1.58 | 1.81 | 1.87 | 1.91 | 1.92 | 1.81 | 0.0621 |
| 2-medium | h wait | ms | 30 | 930.0 | 949.3 | 961.3 | 968.2 | 969.0 | 948.7 | 10.0 |
| 2-medium | l delay | ms | 30 | 798.4 | 818.2 | 830.4 | 837.1 | 837.7 | 817.6 | 9.94 |
| 2-medium | h handoff | ms | 30 | 129.3 | 130.9 | 131.8 | 132.7 | 133.0 | 131.1 | 0.72 |
| 2-medium | l stretch | x | 30 | 2.27 | 2.65 | 2.78 | 2.82 | 2.83 | 2.66 | 0.10 |
| 1-medium-boosted | h wait | ms | 30 | 600.9 | 622.7 | 631.9 | 710.4 | 740.3 | 625.0 | 23.4 |
| 1-medium-boosted | l delay | ms | 30 | 536.1 | 557.6 | 565.5 | 644.6 | 674.7 | 559.5 | 23.3 |
| 1-medium-boosted | h handoff | ms | 30 | 64.4 | 65.5 | 66.5 | 67.1 | 67.1 | 65.5 | 0.77 |
| 1-medium-boosted | l stretch | x | 30 | 1.51 | 1.82 | 1.90 | 2.05 | 2.10 | 1.82 | 0.0891 |
| 2-medium-boosted | h wait | ms | 30 | 927.5 | 948.6 | 957.1 | 963.9 | 964.1 | 947.3 | 10.1 |
| 2-medium-boosted | l delay | ms | 30 | 797.3 | 817.7 | 826.3 | 832.5 | 832.6 | 816.4 | 10.0 |
| 2-medium-boosted | h handoff | ms | 30 | 129.7 | 130.8 | 131.6 | 133.0 | 133.3 | 130.9 | 0.75 |
| 2-medium-boosted | l stretch | x | 30 | 2.24 | 2.66 | 2.77 | 2.81 | 2.82 | 2.66 | 0.11 |
| 1-medium-boost-mid | h wait | ms | 30 | 603.3 | 622.0 | 634.9 | 702.5 | 723.3 | 624.2 | 21.5 |
| 1-medium-boost-mid | l delay | ms | 30 | 537.5 | 556.4 | 570.5 | 637.3 | 658.3 | 558.7 | 21.6 |
| 1-medium-boost-mid | h handoff | ms | 30 | 64.1 | 65.5 | 66.3 | 66.7 | 66.8 | 65.5 | 0.69 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.50 | 1.81 | 1.89 | 2.09 | 2.16 | 1.82 | 0.0984 |
| 2-medium-boost-mid | h wait | ms | 30 | 926.7 | 949.5 | 961.7 | 1085 | 1126 | 954.4 | 34.2 |
| 2-medium-boost-mid | l delay | ms | 30 | 796.1 | 818.3 | 830.7 | 953.6 | 994.6 | 823.4 | 34.1 |
| 2-medium-boost-mid | h handoff | ms | 30 | 129.2 | 131.0 | 131.6 | 132.6 | 132.9 | 131.0 | 0.70 |
| 2-medium-boost-mid | l stretch | x | 30 | 2.22 | 2.66 | 2.78 | 3.30 | 3.48 | 2.68 | 0.19 |

Fair (`stage-1-fair.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 271.5 | 311.2 | 315.4 | 347.5 | 358.5 | 301.7 | 20.8 |
| alone | l delay | ms | 30 | 271.4 | 311.2 | 315.3 | 347.4 | 358.4 | 301.6 | 20.8 |
| alone | h handoff | ms | 30 | 0.025 | 0.0615 | 0.0911 | 0.0951 | 0.096 | 0.0622 | 0.02 |
| alone | chunk | ns | 30 | 796.0 | 824.5 | 865.9 | 924.9 | 944.0 | 833.4 | 27.8 |
| 1-medium | h wait | ms | 30 | 1306 | 1671 | 1681 | 1687 | 1688 | 1632 | 110.2 |
| 1-medium | l delay | ms | 30 | 1306 | 1671 | 1681 | 1687 | 1688 | 1632 | 110.2 |
| 1-medium | h handoff | ms | 30 | 0.04 | 0.065 | 0.0981 | 0.12 | 0.12 | 0.0672 | 0.0216 |
| 1-medium | l stretch | x | 30 | 4.62 | 5.37 | 6.05 | 6.07 | 6.08 | 5.43 | 0.39 |
| 2-medium | h wait | ms | 30 | 2546 | 3269 | 3329 | 3779 | 3944 | 3254 | 196.3 |
| 2-medium | l delay | ms | 30 | 2546 | 3269 | 3329 | 3778 | 3944 | 3254 | 196.3 |
| 2-medium | h handoff | ms | 30 | 0.039 | 0.0725 | 0.0961 | 0.12 | 0.12 | 0.0691 | 0.0205 |
| 2-medium | l stretch | x | 30 | 9.11 | 10.6 | 12.0 | 12.5 | 12.5 | 10.8 | 0.87 |
| 1-medium-boosted | h wait | ms | 30 | 321.9 | 363.6 | 374.1 | 385.6 | 389.7 | 354.7 | 19.6 |
| 1-medium-boosted | l delay | ms | 30 | 321.8 | 363.5 | 374.0 | 385.5 | 389.6 | 354.6 | 19.6 |
| 1-medium-boosted | h handoff | ms | 30 | 0.041 | 0.068 | 0.0857 | 0.10 | 0.10 | 0.0672 | 0.017 |
| 1-medium-boosted | l stretch | x | 30 | 1.03 | 1.17 | 1.23 | 1.27 | 1.29 | 1.18 | 0.0419 |
| 2-medium-boosted | h wait | ms | 30 | 259.8 | 493.1 | 503.6 | 510.8 | 511.4 | 455.8 | 67.0 |
| 2-medium-boosted | l delay | ms | 30 | 259.8 | 493.0 | 503.5 | 510.7 | 511.3 | 453.6 | 68.0 |
| 2-medium-boosted | h handoff | ms | 30 | 0.034 | 0.0575 | 0.12 | 46.6 | 65.6 | 2.25 | 12.0 |
| 2-medium-boosted | l stretch | x | 30 | 1.24 | 1.59 | 1.69 | 1.72 | 1.72 | 1.57 | 0.10 |
| 1-medium-boost-mid | h wait | ms | 30 | 319.9 | 363.1 | 371.9 | 380.6 | 380.8 | 355.9 | 18.4 |
| 1-medium-boost-mid | l delay | ms | 30 | 319.8 | 363.0 | 371.8 | 380.6 | 380.7 | 355.9 | 18.4 |
| 1-medium-boost-mid | h handoff | ms | 30 | 0.035 | 0.059 | 0.092 | 0.12 | 0.14 | 0.0643 | 0.0222 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.02 | 1.18 | 1.23 | 1.28 | 1.29 | 1.18 | 0.0463 |
| 2-medium-boost-mid | h wait | ms | 30 | 388.1 | 432.8 | 493.8 | 497.5 | 497.6 | 441.9 | 34.7 |
| 2-medium-boost-mid | l delay | ms | 30 | 388.0 | 430.7 | 493.7 | 497.5 | 497.5 | 439.7 | 35.8 |
| 2-medium-boost-mid | h handoff | ms | 30 | 0.03 | 0.068 | 0.0882 | 46.5 | 65.4 | 2.24 | 11.9 |
| 2-medium-boost-mid | l stretch | x | 30 | 1.26 | 1.43 | 1.60 | 1.72 | 1.73 | 1.46 | 0.11 |

**Gain over the baseline.** The baseline's times in ms were measured with the loop inlined, which made the `alone` case 237 and 230 ms and now makes it 309 and 311 ms (the critical section is sized from a calibration the loop's cost enters), so the cases without a raise in this stage's own boots are what the raised cases are compared with. `perf_stats.py --compare`, before the rows of `1-medium` and `2-medium` of the stage file, after the rows of `1-medium-boost-mid` and `2-medium-boost-mid` renamed to them (`sed` on the case names; the files are not kept, the rows are in the stage files):

Round-robin:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-medium | h wait | ms | 621.1 | 622.0 | 1.00x (within noise) | +0.1% |
| 1-medium | l delay | ms | 555.8 | 556.4 | 1.00x (within noise) | +0.1% |
| 1-medium | h handoff | ms | 65.6 | 65.5 | 1.00x (within noise) | -0.1% |
| 1-medium | l stretch | x | 1.81 | 1.81 | 1.00x (within noise) | -0.1% |
| 2-medium | h wait | ms | 949.3 | 949.5 | 1.00x (within noise) | +0.0% |
| 2-medium | l delay | ms | 818.2 | 818.3 | 1.00x (within noise) | +0.0% |
| 2-medium | h handoff | ms | 130.9 | 131.0 | 1.00x (within noise) | +0.1% |
| 2-medium | l stretch | x | 2.65 | 2.66 | 1.00x (within noise) | +0.3% |

Fair:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-medium | h wait | ms | 1671 | 363.1 | 4.60x | -78.3% |
| 1-medium | l delay | ms | 1671 | 363.0 | 4.60x | -78.3% |
| 1-medium | h handoff | ms | 0.065 | 0.059 | 1.10x (within noise) | -9.2% |
| 1-medium | l stretch | x | 5.37 | 1.18 | 4.57x | -78.1% |
| 2-medium | h wait | ms | 3269 | 432.8 | 7.55x | -86.8% |
| 2-medium | l delay | ms | 3269 | 430.7 | 7.59x | -86.8% |
| 2-medium | h handoff | ms | 0.0725 | 0.068 | 1.07x (within noise) | -6.2% |
| 2-medium | l stretch | x | 10.6 | 1.43 | 7.44x | -86.6% |

**Gain over the stage before.** There is none before it: the baseline is the stage before, and the cases that the stage does not touch say it changed nothing for them. Round-robin `l stretch` of `1-medium` and `2-medium` is 1.81 and 2.65, the baseline's 1.79 and 2.61; Fair's is 5.37 and 10.6, the baseline's 5.52 and 11.1. The `boosted` cases are the ceiling the baseline measured, and the raised ones reach it: Fair `l stretch` 1.18 and 1.43 for `boost-mid` against 1.17 and 1.59 for `boosted` in the same boots, and `h wait` 363.6 and 363.1 ms for one medium thread.

**What it says.**

- **The weight reaches the run queue.** Under Fair raising the holder in the middle of the critical section brings the high thread's wait down by 4.6 times with one medium thread (1671 to 363 ms) and 7.6 times with two (3269 to 433 ms), to what a holder that started at the high priority gets. Before the stage the call changed nothing, and the cases would have come out as the ones without a raise.
- **Round-robin ignores it, as it must.** The raised cases are within 0.3 percent of the others at the median, the control that shows the stage did not break round-robin and the `rr.cpp` line was needed: without it the first raised round hangs.
- **Not explained.** Under Fair `2-medium-boost-mid` has a tail (`h wait` p90 494 ms, max 498 ms against a median of 433) and `2-medium-boosted` and `2-medium-boost-mid` each have one `h handoff` of about 65 ms in 30 samples, which no other case under Fair has: it is the size of a round-robin slice in a Fair build, and it is in a case that never calls the override, so it is not the stage's; these samples do not say what it is. `1-medium` and `2-medium` under Fair are wider than in the baseline (`l stretch` standard deviation 0.39 and 0.87 against 0.23 and 0.56, p90 of `1-medium` 6.05 against 5.63), which these samples do not explain either.
- **Prediction**: none was made.

## Conclusion

The problem exists and is measurable, but only under Fair. There the high thread waits 5.5 to 11 times as long as the critical section needs, by the weights' own arithmetic about 5.07 times longer for each medium thread added. Under round-robin priority is not read at all, so a thread that inherits a higher one's priority changes nothing, and the `boosted` cases show it: round-robin has no inversion to fix, only the equal sharing and the handoff behind it, which inheritance does not reach.

What a stage that fixes it has to move is `l stretch` under Fair, from 5.52 and 11.1 towards the 1.24 and 1.52 the `boosted` cases reach, and `h wait` from 1271 ms and 2545 ms towards the 286 ms and 351 ms they reach. Stage 1 made the last hop work: a thread whose base profile is overridden is reweighted where it stands, and raising the holder by hand in the middle of its critical section brings `l stretch` under Fair from 5.37 and 10.6 to 1.18 and 1.43, which is the ceiling. What is not there is the first hop: nothing makes a `Mutex` do the raise. A waiter's weight is not added to its holder's `InheritedProfile`, the lock protocol that would let a chain of them be walked without a lock order cycle (`lock_for_owner_replacement()` and the rest of `owned_wait_queue.cpp`) is stubs, and `Scheduler::Pi::common()` is still a skeleton nothing calls.

Not done: the stage that computes the inherited weight and does the raise on a `Mutex` (the next one, and the one that needs the lock protocol); a reschedule when the raised thread outranks the running one (it waits for its CPU's next pick; the `h wait` here includes that); a run on hardware; a smaller gap between the priorities (a gap of one level is 1.225, and the stretch with it); a holder on another CPU than the medium threads, where there is nothing to be outweighed by and no inversion; and a lock of another kind than `Mutex`.
