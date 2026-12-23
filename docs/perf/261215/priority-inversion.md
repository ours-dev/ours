# priority-inversion: performance report

**Date**: 2026-12-15
**Status**: Optimizing

## Question

`Mutex` blocks a contender correctly but does no priority inheritance (`docs/repairs/260915/sync-mutex.md` item 1): a low-priority thread that holds one can keep a high-priority thread waiting for as long as threads of medium priority take the CPU from it. That repair item says nobody sees it because only equal-priority threads run. On 2026-12-15 the user asked for priority inheritance next, step by step, and for the problem to be shown with numbers first. Stage 2 gave the `Mutex` priority inheritance, and that repair item went with its file.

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

### Stage 2: the `Mutex` lends its waiters' weight to its holder

- **Commits**: `66827cf5a` (the `Mutex` lends its waiters' weight to its owner and hands it off; `docs/changes/261216/kernel-sync.md`), `37feb4ec0` (a change of profile asks the thread's discipline whether its CPU should reschedule; `docs/changes/261216/kernel-task-sched.md`) and `7dd0e9a2b` (round-robin keeps a re-placed thread's place; `docs/changes/261217/kernel-task-sched.md`), with the bench's comments in this section's commit. Before them come `d1e25e424` and `6bec6471a`, which carry a weight down the inheritance chain and let a park name its owner, and are in the control. The control is `6bec6471a`, the last commit before the `Mutex` took part. The two builds differ in `66827cf5a`, `37feb4ec0` and `7dd0e9a2b`, and in two merges of the baseline, which bring in two commits outside the scheduler: the console read sleeping until the UART interrupts (`3513eda47`) and btreefs's connections (`cb2e40c7d`). The difference of `kernel/kernel/task`, `kernel/kernel/sync`, `kernel/kernel/time`, `kernel/arch` and the `task` and `sync` headers is those three commits' files and nothing else.
- **Decision and prediction**: the user approved the stage a step at a time, on 2026-12-16, with the recommended option for each of the four decisions of the `Mutex` step, for the rule of a change of profile, for the round-robin place and for this measurement's method: a control built from the commit before, boots taking turns with it. No prediction: the user has paused them. What the weights give, which is mine and not the user's: the holder carries its own weight and the high thread's, which is 26.7 times its own (the high thread's is 25.7 times), against a medium thread's 5.07, so a share of 0.84 with one medium thread and 0.72 with two, and an `l stretch` of 1.19 and 1.38. A `boosted` holder carries two of the high thread's (51.4 times its own low weight), which gives 1.10 and 1.20.
- **Samples**: `n = 30` for each case and metric in each build, three boots of 10 rounds each, the four builds taking turns (before and after under round-robin, then before and after under Fair), three times. In `priority-inversion/stage-2-before-rr.csv`, `stage-2-rr.csv`, `stage-2-before-fair.csv` and `stage-2-fair.csv`. The builds are `python3 tools/set.py bringup.x86 --out out/rr` and the same with `--args 'sched_normal_discipline="fair"'` in `out/fair`, in two worktrees (`.worktrees/perf-pi-before` at `6bec6471a`, `.worktrees/perf-pi-after` at `7dd0e9a2b`), and the command is the baseline's. The `boosted` and `boost-mid` cases are the baseline's and stage 1's, unchanged. What they stand for is not: a holder that inherits runs at its own weight and the high thread's, so a `boosted` one carries two of the high thread's, and a `boost-mid` one is raised on top of what it inherits, so it is no longer a raise by hand alone. The control's `boost-mid` is.

Round-robin (`stage-2-rr.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 297.1 | 309.9 | 325.4 | 339.9 | 342.9 | 311.5 | 10.4 |
| alone | l delay | ms | 30 | 297.0 | 309.8 | 325.3 | 339.8 | 342.8 | 311.4 | 10.4 |
| alone | h handoff | ms | 30 | 0.06 | 0.086 | 0.10 | 0.23 | 0.28 | 0.0907 | 0.037 |
| alone | chunk | ns | 30 | 803.0 | 833.5 | 863.5 | 935.6 | 944.0 | 840.3 | 29.9 |
| 1-medium | h wait | ms | 30 | 611.6 | 626.5 | 647.4 | 747.5 | 750.0 | 636.1 | 31.5 |
| 1-medium | l delay | ms | 30 | 547.4 | 560.9 | 581.2 | 682.4 | 685.4 | 570.4 | 31.5 |
| 1-medium | h handoff | ms | 30 | 64.2 | 65.8 | 66.5 | 66.8 | 66.9 | 65.7 | 0.74 |
| 1-medium | l stretch | x | 30 | 1.70 | 1.82 | 1.91 | 2.20 | 2.24 | 1.84 | 0.10 |
| 2-medium | h wait | ms | 30 | 937.7 | 953.6 | 969.5 | 1144 | 1153 | 964.7 | 48.0 |
| 2-medium | l delay | ms | 30 | 806.1 | 822.4 | 837.3 | 1012 | 1021 | 833.6 | 47.7 |
| 2-medium | h handoff | ms | 30 | 129.4 | 131.1 | 132.8 | 133.0 | 133.0 | 131.1 | 1.14 |
| 2-medium | l stretch | x | 30 | 2.38 | 2.66 | 2.73 | 3.25 | 3.27 | 2.68 | 0.17 |
| 1-medium-boosted | h wait | ms | 30 | 611.7 | 624.5 | 646.0 | 726.9 | 727.1 | 632.6 | 27.2 |
| 1-medium-boosted | l delay | ms | 30 | 546.7 | 559.3 | 580.4 | 661.9 | 662.3 | 567.0 | 27.3 |
| 1-medium-boosted | h handoff | ms | 30 | 64.3 | 65.5 | 66.6 | 67.1 | 67.2 | 65.5 | 0.69 |
| 1-medium-boosted | l stretch | x | 30 | 1.61 | 1.81 | 1.87 | 2.06 | 2.09 | 1.82 | 0.0757 |
| 2-medium-boosted | h wait | ms | 30 | 939.4 | 955.4 | 984.7 | 1122 | 1123 | 971.6 | 50.7 |
| 2-medium-boosted | l delay | ms | 30 | 808.8 | 823.6 | 853.5 | 991.1 | 993.1 | 840.4 | 50.8 |
| 2-medium-boosted | h handoff | ms | 30 | 129.6 | 131.1 | 132.3 | 133.4 | 133.4 | 131.2 | 0.94 |
| 2-medium-boosted | l stretch | x | 30 | 2.41 | 2.69 | 2.81 | 3.16 | 3.21 | 2.70 | 0.15 |
| 1-medium-boost-mid | h wait | ms | 30 | 613.7 | 628.5 | 642.8 | 703.6 | 725.4 | 632.5 | 20.0 |
| 1-medium-boost-mid | l delay | ms | 30 | 549.1 | 562.8 | 577.5 | 638.4 | 659.9 | 566.9 | 20.0 |
| 1-medium-boost-mid | h handoff | ms | 30 | 64.3 | 65.6 | 66.5 | 67.1 | 67.2 | 65.6 | 0.78 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.63 | 1.83 | 1.89 | 2.01 | 2.05 | 1.82 | 0.0718 |
| 2-medium-boost-mid | h wait | ms | 30 | 937.6 | 951.9 | 968.1 | 1135 | 1143 | 964.0 | 45.7 |
| 2-medium-boost-mid | l delay | ms | 30 | 806.9 | 820.3 | 837.3 | 1004 | 1013 | 832.7 | 45.7 |
| 2-medium-boost-mid | h handoff | ms | 30 | 129.4 | 131.2 | 132.5 | 133.0 | 133.2 | 131.2 | 0.89 |
| 2-medium-boost-mid | l stretch | x | 30 | 2.37 | 2.66 | 2.77 | 3.22 | 3.24 | 2.68 | 0.16 |

Fair (`stage-2-fair.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 256.6 | 312.2 | 431.7 | 516.0 | 517.4 | 339.9 | 69.4 |
| alone | l delay | ms | 30 | 256.5 | 312.1 | 431.6 | 515.8 | 517.3 | 339.8 | 69.3 |
| alone | h handoff | ms | 30 | 0.064 | 0.10 | 0.14 | 0.19 | 0.20 | 0.11 | 0.0282 |
| alone | chunk | ns | 30 | 815.0 | 866.0 | 1253 | 1357 | 1362 | 969.7 | 168.5 |
| 1-medium | h wait | ms | 30 | 321.2 | 378.6 | 641.5 | 1087 | 1229 | 478.0 | 186.8 |
| 1-medium | l delay | ms | 30 | 321.1 | 378.5 | 635.0 | 1041 | 1164 | 473.6 | 175.2 |
| 1-medium | h handoff | ms | 30 | 0.062 | 0.10 | 0.21 | 64.9 | 65.1 | 4.43 | 16.4 |
| 1-medium | l stretch | x | 30 | 1.12 | 1.23 | 1.76 | 2.17 | 2.27 | 1.37 | 0.27 |
| 2-medium | h wait | ms | 30 | 321.9 | 505.3 | 711.3 | 803.8 | 826.9 | 526.2 | 127.3 |
| 2-medium | l delay | ms | 30 | 321.9 | 505.2 | 711.2 | 803.7 | 826.8 | 526.1 | 127.3 |
| 2-medium | h handoff | ms | 30 | 0.069 | 0.10 | 0.14 | 0.15 | 0.15 | 0.11 | 0.0245 |
| 2-medium | l stretch | x | 30 | 1.24 | 1.54 | 1.81 | 1.84 | 1.84 | 1.54 | 0.17 |
| 1-medium-boosted | h wait | ms | 30 | 328.7 | 445.6 | 582.9 | 622.0 | 622.9 | 470.6 | 79.0 |
| 1-medium-boosted | l delay | ms | 30 | 318.8 | 381.6 | 546.0 | 606.5 | 622.8 | 423.6 | 85.9 |
| 1-medium-boosted | h handoff | ms | 30 | 0.10 | 65.4 | 67.3 | 81.8 | 85.1 | 47.0 | 31.4 |
| 1-medium-boosted | l stretch | x | 30 | 0.96 | 1.22 | 1.38 | 1.73 | 1.78 | 1.25 | 0.16 |
| 2-medium-boosted | h wait | ms | 30 | 256.0 | 506.2 | 598.6 | 748.2 | 773.2 | 503.5 | 101.4 |
| 2-medium-boosted | l delay | ms | 30 | 255.9 | 445.0 | 578.5 | 682.2 | 707.4 | 459.3 | 92.2 |
| 2-medium-boosted | h handoff | ms | 30 | 0.087 | 65.3 | 66.6 | 72.0 | 74.1 | 44.2 | 31.7 |
| 2-medium-boosted | l stretch | x | 30 | 1.03 | 1.44 | 1.60 | 1.84 | 1.89 | 1.43 | 0.17 |
| 1-medium-boost-mid | h wait | ms | 30 | 319.6 | 381.0 | 604.7 | 801.2 | 855.0 | 444.4 | 124.2 |
| 1-medium-boost-mid | l delay | ms | 30 | 319.5 | 380.9 | 580.4 | 801.0 | 854.8 | 439.9 | 120.9 |
| 1-medium-boost-mid | h handoff | ms | 30 | 0.068 | 0.11 | 0.24 | 65.0 | 65.0 | 4.44 | 16.4 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.03 | 1.23 | 1.49 | 1.73 | 1.77 | 1.29 | 0.16 |
| 2-medium-boost-mid | h wait | ms | 30 | 319.0 | 448.3 | 695.6 | 778.5 | 799.3 | 498.1 | 124.7 |
| 2-medium-boost-mid | l delay | ms | 30 | 318.9 | 448.2 | 695.4 | 778.4 | 799.2 | 498.0 | 124.6 |
| 2-medium-boost-mid | h handoff | ms | 30 | 0.063 | 0.11 | 0.15 | 0.29 | 0.29 | 0.12 | 0.0499 |
| 2-medium-boost-mid | l stretch | x | 30 | 1.00 | 1.43 | 1.78 | 2.21 | 2.33 | 1.47 | 0.25 |

**Gain over the stage before.** The stage before is the build before it, measured in the same boots, and not stage 1's samples, whose host was another day's (their `alone` was 311 ms under Fair and 309 under round-robin, against the control's 294 and 304, with the same `chunk`). `perf_stats.py --compare`, before the rows of `stage-2-before-<discipline>.csv`, after those of `stage-2-<discipline>.csv`:

Round-robin:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h wait | ms | 304.3 | 309.9 | 0.98x (within noise) | +1.8% |
| alone | l delay | ms | 304.3 | 309.8 | 0.98x (within noise) | +1.8% |
| alone | h handoff | ms | 0.0695 | 0.086 | 0.81x | +23.7% |
| alone | chunk | ns | 844.5 | 833.5 | 1.01x (within noise) | -1.3% |
| 1-medium | h wait | ms | 628.2 | 626.5 | 1.00x (within noise) | -0.3% |
| 1-medium | l delay | ms | 562.9 | 560.9 | 1.00x (within noise) | -0.3% |
| 1-medium | h handoff | ms | 65.9 | 65.8 | 1.00x (within noise) | -0.1% |
| 1-medium | l stretch | x | 1.84 | 1.82 | 1.01x (within noise) | -1.3% |
| 2-medium | h wait | ms | 955.5 | 953.6 | 1.00x (within noise) | -0.2% |
| 2-medium | l delay | ms | 825.1 | 822.4 | 1.00x (within noise) | -0.3% |
| 2-medium | h handoff | ms | 131.1 | 131.1 | 1.00x (within noise) | -0.0% |
| 2-medium | l stretch | x | 2.72 | 2.66 | 1.02x (within noise) | -2.0% |
| 1-medium-boosted | h wait | ms | 628.0 | 624.5 | 1.01x (within noise) | -0.6% |
| 1-medium-boosted | l delay | ms | 562.8 | 559.3 | 1.01x (within noise) | -0.6% |
| 1-medium-boosted | h handoff | ms | 65.2 | 65.5 | 1.00x (within noise) | +0.4% |
| 1-medium-boosted | l stretch | x | 1.85 | 1.81 | 1.02x (within noise) | -1.7% |
| 2-medium-boosted | h wait | ms | 955.1 | 955.4 | 1.00x (within noise) | +0.0% |
| 2-medium-boosted | l delay | ms | 824.3 | 823.6 | 1.00x (within noise) | -0.1% |
| 2-medium-boosted | h handoff | ms | 131.2 | 131.1 | 1.00x (within noise) | -0.1% |
| 2-medium-boosted | l stretch | x | 2.71 | 2.69 | 1.01x (within noise) | -0.9% |
| 1-medium-boost-mid | h wait | ms | 628.4 | 628.5 | 1.00x (within noise) | +0.0% |
| 1-medium-boost-mid | l delay | ms | 562.8 | 562.8 | 1.00x (within noise) | +0.0% |
| 1-medium-boost-mid | h handoff | ms | 65.3 | 65.6 | 0.99x (within noise) | +0.5% |
| 1-medium-boost-mid | l stretch | x | 1.85 | 1.83 | 1.01x (within noise) | -0.9% |
| 2-medium-boost-mid | h wait | ms | 953.2 | 951.9 | 1.00x (within noise) | -0.1% |
| 2-medium-boost-mid | l delay | ms | 821.9 | 820.3 | 1.00x (within noise) | -0.2% |
| 2-medium-boost-mid | h handoff | ms | 131.1 | 131.2 | 1.00x (within noise) | +0.1% |
| 2-medium-boost-mid | l stretch | x | 2.70 | 2.66 | 1.02x (within noise) | -1.6% |

Fair:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h wait | ms | 293.6 | 312.2 | 0.94x (within noise) | +6.3% |
| alone | l delay | ms | 293.5 | 312.1 | 0.94x (within noise) | +6.3% |
| alone | h handoff | ms | 0.0805 | 0.10 | 0.78x (within noise) | +28.0% |
| alone | chunk | ns | 826.5 | 866.0 | 0.95x (within noise) | +4.8% |
| 1-medium | h wait | ms | 1657 | 378.6 | 4.38x | -77.2% |
| 1-medium | l delay | ms | 1657 | 378.5 | 4.38x | -77.2% |
| 1-medium | h handoff | ms | 0.081 | 0.10 | 0.79x (within noise) | +27.2% |
| 1-medium | l stretch | x | 5.72 | 1.23 | 4.65x | -78.5% |
| 2-medium | h wait | ms | 3264 | 505.3 | 6.46x | -84.5% |
| 2-medium | l delay | ms | 3264 | 505.2 | 6.46x | -84.5% |
| 2-medium | h handoff | ms | 0.073 | 0.10 | 0.71x (within noise) | +41.8% |
| 2-medium | l stretch | x | 11.3 | 1.54 | 7.33x | -86.4% |
| 1-medium-boosted | h wait | ms | 346.2 | 445.6 | 0.78x (within noise) | +28.7% |
| 1-medium-boosted | l delay | ms | 346.1 | 381.6 | 0.91x (within noise) | +10.2% |
| 1-medium-boosted | h handoff | ms | 0.078 | 65.4 | 0.00x | +83748.7% |
| 1-medium-boosted | l stretch | x | 1.18 | 1.22 | 0.97x (within noise) | +3.4% |
| 2-medium-boosted | h wait | ms | 476.7 | 506.2 | 0.94x (within noise) | +6.2% |
| 2-medium-boosted | l delay | ms | 476.6 | 445.0 | 1.07x (within noise) | -6.6% |
| 2-medium-boosted | h handoff | ms | 0.0675 | 65.3 | 0.00x | +96637.8% |
| 2-medium-boosted | l stretch | x | 1.62 | 1.44 | 1.13x | -11.6% |
| 1-medium-boost-mid | h wait | ms | 347.2 | 381.0 | 0.91x (within noise) | +9.7% |
| 1-medium-boost-mid | l delay | ms | 347.2 | 380.9 | 0.91x (within noise) | +9.7% |
| 1-medium-boost-mid | h handoff | ms | 0.076 | 0.11 | 0.70x (within noise) | +43.4% |
| 1-medium-boost-mid | l stretch | x | 1.19 | 1.23 | 0.97x (within noise) | +3.3% |
| 2-medium-boost-mid | h wait | ms | 415.7 | 448.3 | 0.93x (within noise) | +7.8% |
| 2-medium-boost-mid | l delay | ms | 415.6 | 448.2 | 0.93x (within noise) | +7.8% |
| 2-medium-boost-mid | h handoff | ms | 0.076 | 0.11 | 0.71x (within noise) | +41.4% |
| 2-medium-boost-mid | l stretch | x | 1.43 | 1.43 | 1.00x (within noise) | -0.5% |

**Gain over the baseline.** The baseline's `alone` was measured with the loop inlined (237 and 230 ms, against 310 and 312 in stage 2), so the wall-clock rows are not compared. `l stretch`, which is taken against the same round's `alone`, and `h handoff`, which does not depend on the critical section's length, are. `perf_stats.py --compare` before the rows of the baseline and after those of stage 2 (the `boost-mid` cases are stage 1's and are not in the baseline):

Round-robin:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h handoff | ms | 0.063 | 0.086 | 0.73x (within noise) | +36.5% |
| 1-medium | h handoff | ms | 65.5 | 65.8 | 0.99x (within noise) | +0.6% |
| 1-medium | l stretch | x | 1.79 | 1.82 | 0.98x (within noise) | +1.5% |
| 2-medium | h handoff | ms | 131.0 | 131.1 | 1.00x (within noise) | +0.1% |
| 2-medium | l stretch | x | 2.61 | 2.66 | 0.98x (within noise) | +2.1% |
| 1-medium-boosted | h handoff | ms | 65.8 | 65.5 | 1.00x (within noise) | -0.5% |
| 1-medium-boosted | l stretch | x | 1.79 | 1.81 | 0.99x (within noise) | +1.2% |
| 2-medium-boosted | h handoff | ms | 131.2 | 131.1 | 1.00x (within noise) | -0.1% |
| 2-medium-boosted | l stretch | x | 2.63 | 2.69 | 0.98x (within noise) | +2.2% |

Fair:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h handoff | ms | 0.07 | 0.10 | 0.68x (within noise) | +47.1% |
| 1-medium | h handoff | ms | 0.0675 | 0.10 | 0.66x (within noise) | +52.6% |
| 1-medium | l stretch | x | 5.52 | 1.23 | 4.49x | -77.7% |
| 2-medium | h handoff | ms | 0.066 | 0.10 | 0.64x | +56.8% |
| 2-medium | l stretch | x | 11.1 | 1.54 | 7.18x | -86.1% |
| 1-medium-boosted | h handoff | ms | 0.0645 | 65.4 | 0.00x | +101298.4% |
| 1-medium-boosted | l stretch | x | 1.24 | 1.22 | 1.01x (within noise) | -1.3% |
| 2-medium-boosted | h handoff | ms | 0.0625 | 65.3 | 0.00x | +104376.8% |
| 2-medium-boosted | l stretch | x | 1.52 | 1.44 | 1.06x (within noise) | -5.4% |

**What came between stage 1 and the control changed nothing that shows.** Stage 1's `l stretch` against the control's (`perf_stats.py --compare`, before the rows of stage 1 and after those of the control; the milliseconds are not compared, for the reason above):

Round-robin:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-medium | l stretch | x | 1.81 | 1.84 | 0.98x (within noise) | +1.7% |
| 2-medium | l stretch | x | 2.65 | 2.72 | 0.98x (within noise) | +2.5% |
| 1-medium-boosted | l stretch | x | 1.82 | 1.85 | 0.98x (within noise) | +1.5% |
| 2-medium-boosted | l stretch | x | 2.66 | 2.71 | 0.98x (within noise) | +1.9% |
| 1-medium-boost-mid | l stretch | x | 1.81 | 1.85 | 0.98x (within noise) | +2.2% |
| 2-medium-boost-mid | l stretch | x | 2.66 | 2.70 | 0.98x (within noise) | +1.7% |

Fair:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-medium | l stretch | x | 5.37 | 5.72 | 0.94x (within noise) | +6.5% |
| 2-medium | l stretch | x | 10.6 | 11.3 | 0.94x (within noise) | +6.0% |
| 1-medium-boosted | l stretch | x | 1.17 | 1.18 | 0.99x (within noise) | +1.0% |
| 2-medium-boosted | l stretch | x | 1.59 | 1.62 | 0.98x (within noise) | +2.0% |
| 1-medium-boost-mid | l stretch | x | 1.18 | 1.19 | 0.99x (within noise) | +1.1% |
| 2-medium-boost-mid | l stretch | x | 1.43 | 1.43 | 1.00x (within noise) | +0.3% |

**What it says.**

- **The inversion is much reduced under Fair.** With one medium thread the high thread waits 379 ms against 1657, and `l stretch` falls from 5.72 to 1.23, 4.65 times, and from 5.52 in the baseline. With two, 505 ms against 3264 and 1.54 against 11.3, 7.33 times, and against 11.1 in the baseline. Against the `alone` rows of its own build (312 ms, the median of the 30 `alone` samples of its three boots, whose own medians are 294, 309 and 398 ms) the wait is 1.21 and 1.62 times what the critical section takes alone, and 1.2 to 1.7 times boot by boot, where in the baseline it was 5.5 and 11.1 times (1271 and 2545 ms against 229.8 ms).
- **The `Mutex` is about what stage 1 did by hand.** The control's `boost-mid` cases, the raise by hand, measure 1.19 and 1.43; the `Mutex` measures 1.23 and 1.54. The differences, 3 and 7 percent (0.04 and 0.11), are smaller than the spread of either build (p90 less median 0.53 and 0.27 for the `Mutex`, 0.45 and 0.34 for the raise). The after build's own `boost-mid` cases are a raise on top of what the holder already inherits, and show nothing beyond the spread: 1.23 against the `Mutex`'s 1.23 with one medium thread, and 1.43 against 1.54 with two (7 percent lower, also inside the spread).
- **The figures are a little above what the weights give, as the baseline's `boosted` cases were.** The weights give 1.19 and 1.38; the measured 1.23 and 1.54 are 3 and 12 percent above. The baseline's `boosted` holder, which the report said the weights alone would put at 1.20 and 1.39, measured 1.24 and 1.52. This report does not explain that margin either.
- **With one medium thread, more weight lowers the stretch less than the weights say.** A `boosted` holder carries two of the high thread's weights, which gives 1.10 with one medium thread and 1.20 with two, against the control's one weight, 1.20 and 1.39. With one medium thread it measures 1.22 against the control's 1.18, within noise, where the weights give a fall of 8 percent. With two it measures 1.44 against 1.62, 11.6 percent lower, which the tool does not mark as noise and which is about the 14 percent the weights give. What is above the weights there (1.44 against 1.20) is the margin the control already had (1.62 against 1.39). This report does not say what sets a figure near 1.2 with one medium thread, nor that margin.
- **Round-robin is unchanged, as it must be.** Every `l stretch` is within noise of the control and of the baseline: 1.82 and 2.66 against 1.84 and 2.72, and against 1.79 and 2.61 in the baseline. That is the control for the rule that a change of profile reschedules nothing there, and for the round-robin place. Under round-robin the high thread still waits out a slice of each medium thread after the release (`h handoff` 65.8 and 131 ms), which is a queue that does not read priority, and inheritance does not touch it. The one row that is not within noise is `alone` `h handoff`, 0.0695 ms against 0.086, seventeen microseconds, which this report does not explain.
- **A slice-sized handoff under Fair, mostly in the `boosted` cases.** In the after build 21 of the 30 `h handoff` of `1-medium-boosted` and 20 of the 30 of `2-medium-boosted` are over 10 ms, 65 ms or so, the size of a slice, spread over all three boots (7, 10 and 4, and 5, 10 and 5), so that it is not one boot's host. `1-medium` and `1-medium-boost-mid` have two of 30 each. The control has none in any case. Stage 1's samples, also a build in which the `Mutex` took no part, have one each in `2-medium-boosted` and `2-medium-boost-mid` (Stage 1, "Not explained"), so it is rare before and common after. `h wait` is `l delay` plus `h handoff` row by row, so the slice is in the `h wait` medians as the gap between them: 64 ms in `1-medium-boosted` (446 less 382) and 61 ms in `2-medium-boosted` (506 less 445), against 0.1 ms in the control. Against the control the `h wait` medians rise by 99 ms and 30 ms, which is not a slice because `l delay`, which ends at the release, moves too: 346 to 382 ms, and 477 to 445 ms. That part, and most of the wider spread of the after build (`l delay` p90 less median is 164 ms in `1-medium-boosted` against the control's 65), is before the release, and these samples do not explain it. They do not say either whether the slice is lost in the `Mutex`'s release, in the wake or in Fair's pick of the next thread. Stage 3 found it and fixed it.
- **Noise and a tail under Fair.** The `alone` rows of the after build are noisier than the control's: `h wait` standard deviation 69 ms against 18, maximum 517 ms against 366, and `chunk` p90 1253 ns against 898. Per boot, `chunk` medians are 961, 847 and 1045 ns in the after build (824, 852 and 822 in the control), and `alone` `h wait` medians 294, 309 and 398 ms (287, 289 and 296). The after round-robin build, booted in the same rotation, shows no such rise (828, 830 and 846 ns), and these samples do not say whether the host or something of that build in boots 1 and 3 did it. The `alone` drift, 6 percent, explains the one-medium gap between the wait's ratio (4.38 times) and the stretch's (4.65), and half of the two-medium gap (6.46 against 7.33). The tail is wide too: `1-medium` `h wait` p90 642 ms, p99 1087 ms and maximum 1229 ms against a median of 379 ms, `l stretch` p90 1.76 and maximum 2.27, and `1-medium-boost-mid` `h wait` p99 801 ms. This report does not explain the tail.
- **Prediction**: none was made.

### Stage 3: Fair keeps the lag of a thread it places again

- **Commit**: `dff81ab8e` (`docs/changes/261222/kernel-task-sched.md`). The control is `17675c56e`, the commit before it.
- **Decision and prediction**: on 2026-12-22 the user asked whether Fair can replace round-robin, then why its wakes are late, and allowed the fix in `fair.cpp`. No prediction: the user has paused them.
- **Samples**: Fair only, `n = 30` for each case and metric, three boots of 10 rounds of each build, the two builds booted side by side. In `priority-inversion/stage-3-before-fair.csv` and `priority-inversion/stage-3-fair.csv`. Round-robin was not measured again: the change is in Fair's file, and round-robin calls none of it.

Fair (`stage-3-fair.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 290.5 | 298.3 | 302.3 | 304.6 | 304.6 | 298.6 | 2.79 |
| alone | l delay | ms | 30 | 290.4 | 298.2 | 302.2 | 304.5 | 304.5 | 298.5 | 2.79 |
| alone | h handoff | ms | 30 | 0.086 | 0.10 | 0.12 | 0.13 | 0.14 | 0.10 | 0.0106 |
| alone | chunk | ns | 30 | 829.0 | 845.5 | 854.1 | 867.0 | 867.0 | 846.9 | 7.67 |
| 1-medium | h wait | ms | 30 | 360.5 | 364.5 | 368.2 | 431.7 | 432.3 | 368.9 | 17.2 |
| 1-medium | l delay | ms | 30 | 360.4 | 364.4 | 368.1 | 431.6 | 432.2 | 368.8 | 17.2 |
| 1-medium | h handoff | ms | 30 | 0.085 | 0.10 | 0.12 | 0.13 | 0.13 | 0.10 | 0.0104 |
| 1-medium | l stretch | x | 30 | 1.19 | 1.22 | 1.24 | 1.45 | 1.45 | 1.24 | 0.0587 |
| 2-medium | h wait | ms | 30 | 425.7 | 462.4 | 498.5 | 501.7 | 502.4 | 463.0 | 33.7 |
| 2-medium | l delay | ms | 30 | 425.6 | 462.3 | 498.4 | 501.5 | 502.3 | 462.9 | 33.7 |
| 2-medium | h handoff | ms | 30 | 0.093 | 0.10 | 0.12 | 0.14 | 0.14 | 0.11 | 0.0107 |
| 2-medium | l stretch | x | 30 | 1.42 | 1.56 | 1.67 | 1.68 | 1.68 | 1.55 | 0.11 |
| 1-medium-boosted | h wait | ms | 30 | 359.9 | 364.8 | 370.0 | 373.8 | 374.4 | 364.8 | 3.54 |
| 1-medium-boosted | l delay | ms | 30 | 359.8 | 364.7 | 369.9 | 373.7 | 374.3 | 364.7 | 3.53 |
| 1-medium-boosted | h handoff | ms | 30 | 0.085 | 0.10 | 0.12 | 0.14 | 0.15 | 0.11 | 0.0133 |
| 1-medium-boosted | l stretch | x | 30 | 1.20 | 1.22 | 1.23 | 1.27 | 1.27 | 1.22 | 0.0154 |
| 2-medium-boosted | h wait | ms | 30 | 292.6 | 429.4 | 434.2 | 435.4 | 435.6 | 407.6 | 50.6 |
| 2-medium-boosted | l delay | ms | 30 | 292.5 | 429.3 | 434.1 | 435.3 | 435.5 | 407.5 | 50.6 |
| 2-medium-boosted | h handoff | ms | 30 | 0.089 | 0.10 | 0.12 | 0.14 | 0.15 | 0.11 | 0.0128 |
| 2-medium-boosted | l stretch | x | 30 | 1.26 | 1.44 | 1.45 | 1.46 | 1.46 | 1.41 | 0.0609 |
| 1-medium-boost-mid | h wait | ms | 30 | 359.8 | 364.0 | 367.5 | 410.6 | 426.7 | 366.1 | 11.7 |
| 1-medium-boost-mid | l delay | ms | 30 | 359.7 | 363.9 | 367.4 | 410.5 | 426.6 | 366.0 | 11.7 |
| 1-medium-boost-mid | h handoff | ms | 30 | 0.09 | 0.10 | 0.11 | 0.14 | 0.15 | 0.10 | 0.011 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.19 | 1.22 | 1.24 | 1.36 | 1.40 | 1.23 | 0.0351 |
| 2-medium-boost-mid | h wait | ms | 30 | 296.1 | 365.3 | 433.6 | 480.2 | 498.4 | 388.1 | 41.8 |
| 2-medium-boost-mid | l delay | ms | 30 | 296.0 | 365.2 | 433.5 | 480.1 | 498.3 | 388.0 | 41.8 |
| 2-medium-boost-mid | h handoff | ms | 30 | 0.091 | 0.10 | 0.12 | 0.12 | 0.12 | 0.10 | 0.0083 |
| 2-medium-boost-mid | l stretch | x | 30 | 1.02 | 1.23 | 1.45 | 1.60 | 1.66 | 1.30 | 0.14 |

**Gain over the stage before** (`perf_stats.py --compare`, against `stage-3-before-fair.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h wait | ms | 298.5 | 298.3 | 1.00x (within noise) | -0.1% |
| alone | l delay | ms | 298.4 | 298.2 | 1.00x (within noise) | -0.1% |
| alone | h handoff | ms | 0.10 | 0.10 | 0.97x (within noise) | +3.0% |
| alone | chunk | ns | 859.5 | 845.5 | 1.02x | -1.6% |
| 1-medium | h wait | ms | 363.4 | 364.5 | 1.00x (within noise) | +0.3% |
| 1-medium | l delay | ms | 363.3 | 364.4 | 1.00x (within noise) | +0.3% |
| 1-medium | h handoff | ms | 0.0965 | 0.10 | 0.94x (within noise) | +6.2% |
| 1-medium | l stretch | x | 1.22 | 1.22 | 1.00x (within noise) | +0.4% |
| 2-medium | h wait | ms | 435.1 | 462.4 | 0.94x (within noise) | +6.3% |
| 2-medium | l delay | ms | 435.0 | 462.3 | 0.94x (within noise) | +6.3% |
| 2-medium | h handoff | ms | 0.10 | 0.10 | 0.96x (within noise) | +4.0% |
| 2-medium | l stretch | x | 1.45 | 1.56 | 0.93x (within noise) | +7.9% |
| 1-medium-boosted | h wait | ms | 429.2 | 364.8 | 1.18x | -15.0% |
| 1-medium-boosted | l delay | ms | 363.5 | 364.7 | 1.00x (within noise) | +0.3% |
| 1-medium-boosted | h handoff | ms | 65.6 | 0.10 | 627.95x | -99.8% |
| 1-medium-boosted | l stretch | x | 1.22 | 1.22 | 1.00x (within noise) | +0.1% |
| 2-medium-boosted | h wait | ms | 492.7 | 429.4 | 1.15x | -12.8% |
| 2-medium-boosted | l delay | ms | 426.6 | 429.3 | 0.99x (within noise) | +0.6% |
| 2-medium-boosted | h handoff | ms | 65.4 | 0.10 | 641.56x | -99.8% |
| 2-medium-boosted | l stretch | x | 1.43 | 1.44 | 1.00x (within noise) | +0.1% |
| 1-medium-boost-mid | h wait | ms | 364.1 | 364.0 | 1.00x (within noise) | -0.1% |
| 1-medium-boost-mid | l delay | ms | 364.0 | 363.9 | 1.00x (within noise) | -0.1% |
| 1-medium-boost-mid | h handoff | ms | 0.10 | 0.10 | 0.98x (within noise) | +2.5% |
| 1-medium-boost-mid | l stretch | x | 1.22 | 1.22 | 1.00x (within noise) | +0.0% |
| 2-medium-boost-mid | h wait | ms | 429.1 | 365.3 | 1.17x (within noise) | -14.9% |
| 2-medium-boost-mid | l delay | ms | 429.0 | 365.2 | 1.17x (within noise) | -14.9% |
| 2-medium-boost-mid | h handoff | ms | 0.10 | 0.10 | 0.97x (within noise) | +3.5% |
| 2-medium-boost-mid | l stretch | x | 1.44 | 1.23 | 1.17x (within noise) | -14.7% |

**What it says.**

- **The slice-sized handoff is gone.** `h handoff` is over 10 ms in 30 of 30 rows of `1-medium-boosted` and 23 of 30 of `2-medium-boosted` before, and in none of the 210 after. The high thread was woken with only a part of the lag it had parked with, was not eligible, and a medium thread got a slice.
- **`h wait` falls by that slice and nothing else**: 429 to 365 ms and 493 to 429 ms in the `boosted` cases. `l delay` does not move beyond the noise in any case, so the holder's share is what it was.
- **Why the `boosted` cases** and hardly the others is not shown by these samples.

### Stage 4: Fair keeps a request across picks

- **Commit**: `8927d2dc2` (`docs/changes/261222/kernel-task-sched.md`). The control is `dff81ab8e`, stage 3.
- **Decision and prediction**: on 2026-12-22 the user allowed the fix of item 9 of `docs/repairs/261103/kernel-task-sched.md` in `fair.cpp`. No prediction: the user has paused them.
- **Samples**: Fair only, `n = 30` for each case and metric, three boots of 10 rounds of each build, the two builds booted side by side. In `priority-inversion/stage-4-before-fair.csv` and `priority-inversion/stage-4-fair.csv`. The control is the same code as `stage-3-fair.csv`, sampled again beside the new build. Round-robin was not measured again: its slices are set from the same number as before.

Fair (`stage-4-fair.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 295.7 | 298.8 | 312.6 | 324.7 | 328.7 | 302.9 | 7.89 |
| alone | l delay | ms | 30 | 295.6 | 298.7 | 312.5 | 324.6 | 328.6 | 302.8 | 7.88 |
| alone | h handoff | ms | 30 | 0.065 | 0.0905 | 0.11 | 0.18 | 0.20 | 0.0931 | 0.0265 |
| alone | chunk | ns | 30 | 829.0 | 835.0 | 893.3 | 927.1 | 939.0 | 853.6 | 29.7 |
| 1-medium | h wait | ms | 30 | 388.5 | 394.0 | 408.0 | 423.2 | 424.5 | 398.0 | 9.14 |
| 1-medium | l delay | ms | 30 | 388.4 | 393.9 | 407.9 | 423.0 | 424.4 | 397.9 | 9.13 |
| 1-medium | h handoff | ms | 30 | 0.06 | 0.0835 | 0.12 | 0.19 | 0.21 | 0.092 | 0.0297 |
| 1-medium | l stretch | x | 30 | 1.24 | 1.32 | 1.33 | 1.37 | 1.38 | 1.31 | 0.0213 |
| 2-medium | h wait | ms | 30 | 425.3 | 441.6 | 462.9 | 471.5 | 471.7 | 443.8 | 15.2 |
| 2-medium | l delay | ms | 30 | 425.2 | 441.4 | 462.8 | 471.4 | 471.6 | 443.7 | 15.2 |
| 2-medium | h handoff | ms | 30 | 0.059 | 0.0925 | 0.16 | 0.23 | 0.23 | 0.10 | 0.0418 |
| 2-medium | l stretch | x | 30 | 1.34 | 1.44 | 1.54 | 1.54 | 1.54 | 1.47 | 0.0539 |
| 1-medium-boosted | h wait | ms | 30 | 325.8 | 390.1 | 408.5 | 424.7 | 427.4 | 369.2 | 38.7 |
| 1-medium-boosted | l delay | ms | 30 | 325.7 | 390.0 | 408.4 | 424.5 | 427.2 | 369.1 | 38.7 |
| 1-medium-boosted | h handoff | ms | 30 | 0.054 | 0.099 | 0.12 | 0.22 | 0.23 | 0.10 | 0.0354 |
| 1-medium-boosted | l stretch | x | 30 | 1.08 | 1.26 | 1.32 | 1.42 | 1.42 | 1.22 | 0.11 |
| 2-medium-boosted | h wait | ms | 30 | 363.5 | 459.8 | 471.5 | 499.1 | 508.3 | 448.6 | 36.8 |
| 2-medium-boosted | l delay | ms | 30 | 363.4 | 459.8 | 471.2 | 499.0 | 508.2 | 448.5 | 36.8 |
| 2-medium-boosted | h handoff | ms | 30 | 0.064 | 0.0955 | 0.11 | 0.20 | 0.23 | 0.0982 | 0.0293 |
| 2-medium-boosted | l stretch | x | 30 | 1.45 | 1.54 | 1.57 | 1.73 | 1.74 | 1.55 | 0.0544 |
| 1-medium-boost-mid | h wait | ms | 30 | 389.7 | 395.1 | 413.6 | 434.9 | 443.4 | 400.4 | 11.4 |
| 1-medium-boost-mid | l delay | ms | 30 | 389.6 | 395.0 | 413.5 | 434.8 | 443.3 | 400.3 | 11.4 |
| 1-medium-boost-mid | h handoff | ms | 30 | 0.066 | 0.0965 | 0.11 | 0.13 | 0.13 | 0.0943 | 0.0166 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.23 | 1.32 | 1.34 | 1.46 | 1.49 | 1.32 | 0.0386 |
| 2-medium-boost-mid | h wait | ms | 30 | 426.5 | 458.0 | 472.5 | 474.3 | 474.5 | 452.1 | 16.1 |
| 2-medium-boost-mid | l delay | ms | 30 | 426.4 | 457.9 | 472.4 | 474.2 | 474.4 | 452.0 | 16.1 |
| 2-medium-boost-mid | h handoff | ms | 30 | 0.069 | 0.0995 | 0.11 | 0.15 | 0.17 | 0.0958 | 0.0197 |
| 2-medium-boost-mid | l stretch | x | 30 | 1.39 | 1.52 | 1.55 | 1.55 | 1.55 | 1.49 | 0.0537 |

**Gain over the stage before** (`perf_stats.py --compare`, against `stage-4-before-fair.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h wait | ms | 296.7 | 298.8 | 0.99x (within noise) | +0.7% |
| alone | l delay | ms | 296.6 | 298.7 | 0.99x (within noise) | +0.7% |
| alone | h handoff | ms | 0.0925 | 0.0905 | 1.02x (within noise) | -2.2% |
| alone | chunk | ns | 834.5 | 835.0 | 1.00x (within noise) | +0.1% |
| 1-medium | h wait | ms | 362.1 | 394.0 | 0.92x (within noise) | +8.8% |
| 1-medium | l delay | ms | 362.0 | 393.9 | 0.92x (within noise) | +8.8% |
| 1-medium | h handoff | ms | 0.089 | 0.0835 | 1.07x (within noise) | -6.2% |
| 1-medium | l stretch | x | 1.22 | 1.32 | 0.93x (within noise) | +7.6% |
| 2-medium | h wait | ms | 430.2 | 441.6 | 0.97x (within noise) | +2.7% |
| 2-medium | l delay | ms | 430.1 | 441.4 | 0.97x (within noise) | +2.6% |
| 2-medium | h handoff | ms | 0.098 | 0.0925 | 1.06x (within noise) | -5.6% |
| 2-medium | l stretch | x | 1.45 | 1.44 | 1.01x (within noise) | -0.6% |
| 1-medium-boosted | h wait | ms | 361.3 | 390.1 | 0.93x | +8.0% |
| 1-medium-boosted | l delay | ms | 361.2 | 390.0 | 0.93x | +8.0% |
| 1-medium-boosted | h handoff | ms | 0.0985 | 0.099 | 0.99x (within noise) | +0.5% |
| 1-medium-boosted | l stretch | x | 1.22 | 1.26 | 0.97x (within noise) | +3.2% |
| 2-medium-boosted | h wait | ms | 425.5 | 459.8 | 0.93x | +8.1% |
| 2-medium-boosted | l delay | ms | 425.4 | 459.8 | 0.93x | +8.1% |
| 2-medium-boosted | h handoff | ms | 0.0885 | 0.0955 | 0.93x (within noise) | +7.9% |
| 2-medium-boosted | l stretch | x | 1.44 | 1.54 | 0.93x | +7.1% |
| 1-medium-boost-mid | h wait | ms | 361.5 | 395.1 | 0.91x | +9.3% |
| 1-medium-boost-mid | l delay | ms | 361.4 | 395.0 | 0.91x | +9.3% |
| 1-medium-boost-mid | h handoff | ms | 0.0945 | 0.0965 | 0.98x (within noise) | +2.1% |
| 1-medium-boost-mid | l stretch | x | 1.22 | 1.32 | 0.92x | +8.3% |
| 2-medium-boost-mid | h wait | ms | 423.5 | 458.0 | 0.92x | +8.2% |
| 2-medium-boost-mid | l delay | ms | 423.4 | 457.9 | 0.92x | +8.2% |
| 2-medium-boost-mid | h handoff | ms | 0.0945 | 0.0995 | 0.95x (within noise) | +5.3% |
| 2-medium-boost-mid | l stretch | x | 1.43 | 1.52 | 0.94x | +6.5% |

**What it says.**

- **The high thread waits longer, about 8 percent**, 28 to 35 ms at the median in five of the six cases with a medium thread. All of it is in `l delay`. `h handoff` does not move, and neither does `alone`.
- **It is where the window begins, not a smaller share.** The holder has about 300 ms of work left when the high thread asks. A medium thread has one slice of 64 ms in the time in which the holder, boosted, has 5.07 of them, 325 ms. So the window holds one turn of the medium thread or two, and which it is depends on what it had left when the window began. One round of `1-medium-boosted` of each build, from a trace of every pick (a temporary build, not committed):

| | medium thread's first turn | the holder runs | its second turn | `l delay` |
|---|---|---|---|---|
| stage 3 | 65 ms: its request started again when it was picked | 302 ms, to its release | after the window | 367 ms |
| stage 4 | 27 ms: what was left of its request | 275 ms, and then the medium thread is owed service | 65 ms | 390 ms |

- Over a long time nothing moved: two busy threads 5 to 1 by weight have their shares to within 1 percent in both builds, in 6 seconds.
- Stage 3's figures near 1.2 are the same edge seen from the other side: one turn of 65 ms in 300 ms of work is 1.22, whatever the holder weighs above that. It is a part of what the conclusion lists as not explained.

### Stage 5: Fair's pick weighs the running thread

- **Commit**: `a7243523f` (`docs/changes/261222/kernel-task-sched.md`). The control is `e5e345ae8`, whose code is that of `35b5f4f31`: stage 4, and a `Mutex` that records its new owner's CPU when it is handed over.
- **Decision and prediction**: on 2026-12-22 the user allowed the fix of item 2 of `docs/repairs/261216/kernel-task-sched.md` in `fair.cpp`. No prediction: the user has paused them.
- **Samples**: Fair only, `n = 30` for each case and metric, three boots of 10 rounds of each build, the two builds booted side by side, with other programs on the host (load average 5 to 8 on 15 cores). Both images also hold a probe that runs before the benchmark and not beside it. In `priority-inversion/stage-5-before-fair.csv` and `priority-inversion/stage-5-fair.csv`. Round-robin was not measured: nothing it runs has changed.

Fair (`stage-5-fair.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 281.5 | 289.3 | 301.7 | 315.2 | 315.4 | 292.2 | 8.71 |
| alone | l delay | ms | 30 | 281.4 | 289.2 | 301.6 | 315.1 | 315.3 | 292.0 | 8.71 |
| alone | h handoff | ms | 30 | 0.079 | 0.11 | 0.12 | 0.15 | 0.16 | 0.11 | 0.0131 |
| alone | chunk | ns | 30 | 832.0 | 850.0 | 881.5 | 940.7 | 941.0 | 858.3 | 26.0 |
| 1-medium | h wait | ms | 30 | 374.7 | 385.8 | 395.6 | 404.5 | 406.5 | 386.8 | 7.35 |
| 1-medium | l delay | ms | 30 | 374.6 | 385.7 | 395.5 | 404.3 | 406.3 | 386.7 | 7.33 |
| 1-medium | h handoff | ms | 30 | 0.068 | 0.11 | 0.12 | 0.18 | 0.18 | 0.11 | 0.0235 |
| 1-medium | l stretch | x | 30 | 1.24 | 1.33 | 1.36 | 1.38 | 1.39 | 1.33 | 0.0308 |
| 2-medium | h wait | ms | 30 | 414.0 | 454.4 | 465.1 | 476.3 | 478.7 | 453.1 | 12.8 |
| 2-medium | l delay | ms | 30 | 411.5 | 423.4 | 432.7 | 445.2 | 447.4 | 423.3 | 8.25 |
| 2-medium | h handoff | ms | 30 | 0.096 | 30.7 | 39.1 | 41.1 | 41.4 | 29.8 | 9.34 |
| 2-medium | l stretch | x | 30 | 1.34 | 1.45 | 1.49 | 1.55 | 1.56 | 1.45 | 0.0425 |
| 1-medium-boosted | h wait | ms | 30 | 310.8 | 329.1 | 390.6 | 396.8 | 398.6 | 349.6 | 33.3 |
| 1-medium-boosted | l delay | ms | 30 | 310.6 | 329.0 | 390.5 | 396.7 | 398.5 | 349.5 | 33.3 |
| 1-medium-boosted | h handoff | ms | 30 | 0.079 | 0.11 | 0.15 | 0.16 | 0.17 | 0.12 | 0.0219 |
| 1-medium-boosted | l stretch | x | 30 | 1.01 | 1.15 | 1.34 | 1.36 | 1.36 | 1.20 | 0.12 |
| 2-medium-boosted | h wait | ms | 30 | 284.1 | 386.7 | 399.9 | 413.3 | 414.1 | 370.3 | 41.6 |
| 2-medium-boosted | l delay | ms | 30 | 284.0 | 386.6 | 399.8 | 413.1 | 413.9 | 370.1 | 41.6 |
| 2-medium-boosted | h handoff | ms | 30 | 0.07 | 0.14 | 0.16 | 0.21 | 0.22 | 0.13 | 0.0309 |
| 2-medium-boosted | l stretch | x | 30 | 1.21 | 1.32 | 1.38 | 1.46 | 1.47 | 1.32 | 0.0526 |
| 1-medium-boost-mid | h wait | ms | 30 | 366.7 | 388.5 | 399.5 | 405.4 | 406.4 | 388.2 | 8.92 |
| 1-medium-boost-mid | l delay | ms | 30 | 366.6 | 388.4 | 399.4 | 405.3 | 406.3 | 388.1 | 8.91 |
| 1-medium-boost-mid | h handoff | ms | 30 | 0.066 | 0.11 | 0.14 | 0.15 | 0.15 | 0.11 | 0.0211 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.21 | 1.33 | 1.39 | 1.42 | 1.43 | 1.33 | 0.0464 |
| 2-medium-boost-mid | h wait | ms | 30 | 309.1 | 363.5 | 373.4 | 382.3 | 383.6 | 361.1 | 13.4 |
| 2-medium-boost-mid | l delay | ms | 30 | 276.0 | 356.5 | 365.8 | 372.6 | 374.4 | 354.3 | 16.4 |
| 2-medium-boost-mid | h handoff | ms | 30 | 0.14 | 5.96 | 8.66 | 26.8 | 33.1 | 6.85 | 5.49 |
| 2-medium-boost-mid | l stretch | x | 30 | 0.96 | 1.23 | 1.27 | 1.30 | 1.31 | 1.21 | 0.0617 |

**Gain over the stage before** (`perf_stats.py --compare`, against `stage-5-before-fair.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h wait | ms | 290.4 | 289.3 | 1.00x (within noise) | -0.4% |
| alone | l delay | ms | 290.3 | 289.2 | 1.00x (within noise) | -0.4% |
| alone | h handoff | ms | 0.11 | 0.11 | 0.98x (within noise) | +1.9% |
| alone | chunk | ns | 853.5 | 850.0 | 1.00x (within noise) | -0.4% |
| 1-medium | h wait | ms | 384.9 | 385.8 | 1.00x (within noise) | +0.2% |
| 1-medium | l delay | ms | 384.8 | 385.7 | 1.00x (within noise) | +0.2% |
| 1-medium | h handoff | ms | 0.10 | 0.11 | 0.98x (within noise) | +1.9% |
| 1-medium | l stretch | x | 1.33 | 1.33 | 1.00x (within noise) | +0.2% |
| 2-medium | h wait | ms | 426.4 | 454.4 | 0.94x (within noise) | +6.6% |
| 2-medium | l delay | ms | 426.3 | 423.4 | 1.01x (within noise) | -0.7% |
| 2-medium | h handoff | ms | 0.10 | 30.7 | 0.00x | +29260.3% |
| 2-medium | l stretch | x | 1.47 | 1.45 | 1.02x (within noise) | -1.6% |
| 1-medium-boosted | h wait | ms | 323.4 | 329.1 | 0.98x (within noise) | +1.8% |
| 1-medium-boosted | l delay | ms | 323.3 | 329.0 | 0.98x (within noise) | +1.8% |
| 1-medium-boosted | h handoff | ms | 0.11 | 0.11 | 0.97x (within noise) | +2.8% |
| 1-medium-boosted | l stretch | x | 1.12 | 1.15 | 0.97x (within noise) | +2.7% |
| 2-medium-boosted | h wait | ms | 452.6 | 386.7 | 1.17x | -14.6% |
| 2-medium-boosted | l delay | ms | 452.5 | 386.6 | 1.17x | -14.6% |
| 2-medium-boosted | h handoff | ms | 0.11 | 0.14 | 0.76x | +32.1% |
| 2-medium-boosted | l stretch | x | 1.57 | 1.32 | 1.19x | -16.1% |
| 1-medium-boost-mid | h wait | ms | 385.5 | 388.5 | 0.99x (within noise) | +0.8% |
| 1-medium-boost-mid | l delay | ms | 385.4 | 388.4 | 0.99x (within noise) | +0.8% |
| 1-medium-boost-mid | h handoff | ms | 0.11 | 0.11 | 0.99x (within noise) | +0.9% |
| 1-medium-boost-mid | l stretch | x | 1.32 | 1.33 | 0.99x (within noise) | +0.7% |
| 2-medium-boost-mid | h wait | ms | 427.0 | 363.5 | 1.17x | -14.9% |
| 2-medium-boost-mid | l delay | ms | 426.9 | 356.5 | 1.20x | -16.5% |
| 2-medium-boost-mid | h handoff | ms | 0.10 | 5.96 | 0.02x | +5606.7% |
| 2-medium-boost-mid | l stretch | x | 1.47 | 1.23 | 1.20x | -16.5% |

**What it says.**

- **Two medium threads and a holder raised by hand: the high thread waits 15 percent less**, 453 to 387 ms (`2-medium-boosted`) and 427 to 364 (`2-medium-boost-mid`). The holder is owed service through most of its work and has the earlier deadline. Before, any pick gave the CPU to a medium thread that was owed any, for a slice of 65 ms. In one traced round of `2-medium-boost-mid` in each build (temporary builds), the medium threads had two such turns while the high thread waited before, and one after. The turn that is gone was given at a pick where the holder was owed 5.1 ms of virtual time with its deadline 1.3 ms ahead, and the medium thread's was 57 ms ahead.
- **The high thread runs later after the hand-off with two medium threads**: `h handoff` goes from 0.10 to 30.7 ms in `2-medium` and to 5.96 in `2-medium-boost-mid`. In `2-medium` that makes the whole wait 28 ms longer at the median, which is within the spread of the rows.
- **That wait is not the pick's doing.** The pick shows it. When the high thread parks, the low thread inherits its weight and keeps its lag in virtual time, which at 27 times the weight is 27 times the service. The lags of a queue add up to zero by weight, so the other threads lose what it wins, and the high thread parks owing 5.1 ms of virtual time that it never used. It comes back owing them and may not run until the medium threads have had theirs. Before this stage the high thread had been kept waiting at its own start, 27 ms in the round that was traced, which `h wait` does not count because it begins at the thread's first run, and was owed more when it parked.
- In a scratch build that scales the lag by the weights, one boot of 10 rounds, `h handoff` is 0.13 and 0.15 ms in the two cases. It is a defect of its own, `docs/repairs/261222/kernel-task-sched.md` item 1.
- `h handoff` of `2-medium-boosted` grows by 34 us, which was not looked into. The cases with one medium thread and `alone` do not move.

### Stage 6: Fair keeps what a thread is owed as service

- **Commit**: `16e8fdec3` (`docs/changes/261222/kernel-task-sched.md`). The control is `a2515cc9f`, whose code is that of `a7243523f`, stage 5, with the tests of the new commit.
- **Decision and prediction**: on 2026-12-22 the user allowed the fix of what stage 5 brought out, item 1 of `docs/repairs/261222/kernel-task-sched.md`, in `fair.cpp`. No prediction: the user has paused them.
- **Samples**: Fair only, `n = 30` for each case and metric, three boots of 10 rounds of each build, the two builds booted side by side, with other programs on the host (load average 7 to 13 on 15 cores). In `priority-inversion/stage-6-before-fair.csv` and `priority-inversion/stage-6-fair.csv`. The control is the same code as `stage-5-fair.csv`, sampled again beside the new build. Round-robin was not measured: nothing it runs has changed.

Fair (`stage-6-fair.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 291.3 | 298.5 | 304.6 | 316.5 | 318.9 | 299.7 | 5.70 |
| alone | l delay | ms | 30 | 291.1 | 298.4 | 304.5 | 316.4 | 318.8 | 299.6 | 5.70 |
| alone | h handoff | ms | 30 | 0.08 | 0.11 | 0.14 | 0.17 | 0.17 | 0.11 | 0.0231 |
| alone | chunk | ns | 30 | 831.0 | 842.0 | 856.7 | 889.3 | 896.0 | 845.3 | 14.4 |
| 1-medium | h wait | ms | 30 | 385.3 | 394.6 | 404.3 | 410.9 | 412.6 | 395.1 | 6.74 |
| 1-medium | l delay | ms | 30 | 385.1 | 394.5 | 404.1 | 410.7 | 412.4 | 395.0 | 6.73 |
| 1-medium | h handoff | ms | 30 | 0.087 | 0.14 | 0.17 | 0.19 | 0.20 | 0.14 | 0.027 |
| 1-medium | l stretch | x | 30 | 1.27 | 1.32 | 1.34 | 1.34 | 1.34 | 1.32 | 0.0178 |
| 2-medium | h wait | ms | 30 | 422.4 | 431.5 | 443.9 | 447.0 | 447.9 | 432.4 | 7.35 |
| 2-medium | l delay | ms | 30 | 422.2 | 431.4 | 443.8 | 446.8 | 447.7 | 432.3 | 7.31 |
| 2-medium | h handoff | ms | 30 | 0.076 | 0.11 | 0.15 | 0.56 | 0.71 | 0.13 | 0.11 |
| 2-medium | l stretch | x | 30 | 1.37 | 1.44 | 1.46 | 1.49 | 1.50 | 1.44 | 0.0215 |
| 1-medium-boosted | h wait | ms | 30 | 323.0 | 392.1 | 407.1 | 425.1 | 430.5 | 377.2 | 33.7 |
| 1-medium-boosted | l delay | ms | 30 | 322.0 | 392.0 | 406.9 | 425.0 | 430.4 | 376.8 | 34.1 |
| 1-medium-boosted | h handoff | ms | 30 | 0.09 | 0.14 | 1.39 | 1.93 | 2.14 | 0.44 | 0.61 |
| 1-medium-boosted | l stretch | x | 30 | 1.08 | 1.31 | 1.35 | 1.42 | 1.45 | 1.26 | 0.11 |
| 2-medium-boosted | h wait | ms | 30 | 293.8 | 394.2 | 402.1 | 415.8 | 420.4 | 383.5 | 33.1 |
| 2-medium-boosted | l delay | ms | 30 | 293.8 | 394.0 | 401.9 | 415.6 | 420.2 | 383.4 | 33.0 |
| 2-medium-boosted | h handoff | ms | 30 | 0.067 | 0.13 | 0.16 | 0.20 | 0.20 | 0.13 | 0.0271 |
| 2-medium-boosted | l stretch | x | 30 | 1.22 | 1.32 | 1.34 | 1.40 | 1.41 | 1.32 | 0.0313 |
| 1-medium-boost-mid | h wait | ms | 30 | 324.0 | 396.2 | 403.7 | 417.9 | 422.2 | 384.1 | 28.0 |
| 1-medium-boost-mid | l delay | ms | 30 | 322.7 | 396.1 | 403.6 | 417.7 | 422.1 | 383.8 | 28.4 |
| 1-medium-boost-mid | h handoff | ms | 30 | 0.085 | 0.13 | 1.37 | 1.66 | 1.77 | 0.34 | 0.50 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.08 | 1.32 | 1.35 | 1.40 | 1.42 | 1.28 | 0.095 |
| 2-medium-boost-mid | h wait | ms | 30 | 352.7 | 367.1 | 379.0 | 386.3 | 387.5 | 368.6 | 8.43 |
| 2-medium-boost-mid | l delay | ms | 30 | 352.6 | 367.0 | 378.8 | 385.7 | 386.6 | 368.4 | 8.32 |
| 2-medium-boost-mid | h handoff | ms | 30 | 0.098 | 0.13 | 0.17 | 1.05 | 1.13 | 0.19 | 0.22 |
| 2-medium-boost-mid | l stretch | x | 30 | 1.18 | 1.22 | 1.28 | 1.31 | 1.31 | 1.23 | 0.0302 |

**Gain over the stage before** (`perf_stats.py --compare`, against `stage-6-before-fair.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h wait | ms | 299.3 | 298.5 | 1.00x (within noise) | -0.3% |
| alone | l delay | ms | 299.2 | 298.4 | 1.00x (within noise) | -0.3% |
| alone | h handoff | ms | 0.10 | 0.11 | 0.93x (within noise) | +7.0% |
| alone | chunk | ns | 840.5 | 842.0 | 1.00x (within noise) | +0.2% |
| 1-medium | h wait | ms | 393.2 | 394.6 | 1.00x (within noise) | +0.4% |
| 1-medium | l delay | ms | 393.1 | 394.5 | 1.00x (within noise) | +0.3% |
| 1-medium | h handoff | ms | 0.10 | 0.14 | 0.74x | +35.0% |
| 1-medium | l stretch | x | 1.32 | 1.32 | 1.00x (within noise) | +0.5% |
| 2-medium | h wait | ms | 465.5 | 431.5 | 1.08x | -7.3% |
| 2-medium | l delay | ms | 431.4 | 431.4 | 1.00x (within noise) | -0.0% |
| 2-medium | h handoff | ms | 33.7 | 0.11 | 316.43x | -99.7% |
| 2-medium | l stretch | x | 1.44 | 1.44 | 1.00x (within noise) | +0.3% |
| 1-medium-boosted | h wait | ms | 386.5 | 392.1 | 0.99x (within noise) | +1.4% |
| 1-medium-boosted | l delay | ms | 386.4 | 392.0 | 0.99x (within noise) | +1.4% |
| 1-medium-boosted | h handoff | ms | 0.11 | 0.14 | 0.78x (within noise) | +28.4% |
| 1-medium-boosted | l stretch | x | 1.28 | 1.31 | 0.98x (within noise) | +2.0% |
| 2-medium-boosted | h wait | ms | 392.9 | 394.2 | 1.00x (within noise) | +0.3% |
| 2-medium-boosted | l delay | ms | 392.8 | 394.0 | 1.00x (within noise) | +0.3% |
| 2-medium-boosted | h handoff | ms | 0.13 | 0.13 | 1.00x (within noise) | +0.4% |
| 2-medium-boosted | l stretch | x | 1.32 | 1.32 | 1.00x (within noise) | -0.1% |
| 1-medium-boost-mid | h wait | ms | 395.2 | 396.2 | 1.00x (within noise) | +0.3% |
| 1-medium-boost-mid | l delay | ms | 395.1 | 396.1 | 1.00x (within noise) | +0.3% |
| 1-medium-boost-mid | h handoff | ms | 0.10 | 0.13 | 0.80x (within noise) | +25.7% |
| 1-medium-boost-mid | l stretch | x | 1.32 | 1.32 | 1.00x (within noise) | -0.3% |
| 2-medium-boost-mid | h wait | ms | 374.6 | 367.1 | 1.02x (within noise) | -2.0% |
| 2-medium-boost-mid | l delay | ms | 365.7 | 367.0 | 1.00x (within noise) | +0.3% |
| 2-medium-boost-mid | h handoff | ms | 9.17 | 0.13 | 71.39x | -98.6% |
| 2-medium-boost-mid | l stretch | x | 1.22 | 1.22 | 1.00x (within noise) | +0.2% |

**What it says.**

- **The hand-off is back at 0.1 ms**: `h handoff` goes from 33.7 to 0.11 ms in `2-medium` and from 9.17 to 0.13 in `2-medium-boost-mid`. No row of any case is over 2.2 ms, where all 60 rows of those two were over 3 before. `h wait` of `2-medium` falls by as much, 465 to 431 ms.
- `l delay` does not move in any case, so what stage 5 gained for a holder raised by hand is kept.
- **13 of 210 rows have a hand-off of 1.1 to 2.2 ms**, 12 of them in the two cases with one medium thread and a holder raised by hand, where none was over 0.2 before. In the two rounds that were traced it is the high thread's own debt: it ran for some tens of microseconds before it parked, owes them when it comes back, and may not run until the medium thread's clock has made up for them. The CPU picks again for that moment, and an alarm is about a millisecond late in this emulator, as every short sleep is.
- `h handoff` in `1-medium` grows by 35 us at the median, and by less than the spread in the two other cases with one medium thread. Not looked into.

### Stage 7: Fair goes on with the request of a thread it places again

- **Commit**: `d90becb0e` (`docs/changes/261222/kernel-task-sched.md`). The control is `0a158ca4a`, whose code is that of `16e8fdec3`, stage 6, with the tests of the new commit.
- **Decision and prediction**: on 2026-12-22 the user allowed the fix of item 4 of `docs/repairs/261216/kernel-task-sched.md` in `fair.cpp`. No prediction: the user has paused them.
- **Samples**: Fair only, `n = 30` for each case and metric, three boots of 10 rounds of each build, the two builds booted side by side. In `priority-inversion/stage-7-before-fair.csv` and `priority-inversion/stage-7-fair.csv`. Other programs kept the host busier than in stage 6 (load average 5 to 13 on 15 cores): 8 waits of 210 before and 7 after are over 600 ms, where stage 6 had none over 490. Compare the two builds here with each other, and not with stage 6.

Fair (`stage-7-fair.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 284.7 | 301.6 | 325.4 | 712.3 | 842.8 | 323.1 | 100.2 |
| alone | l delay | ms | 30 | 284.5 | 301.5 | 325.1 | 711.9 | 842.3 | 323.0 | 100.1 |
| alone | h handoff | ms | 30 | 0.063 | 0.11 | 0.21 | 0.46 | 0.53 | 0.14 | 0.0863 |
| alone | chunk | ns | 30 | 834.0 | 883.0 | 951.3 | 2166 | 2561 | 947.4 | 311.9 |
| 1-medium | h wait | ms | 30 | 375.9 | 395.2 | 421.3 | 761.9 | 896.2 | 414.9 | 92.2 |
| 1-medium | l delay | ms | 30 | 375.8 | 395.1 | 420.2 | 761.8 | 896.1 | 414.7 | 92.2 |
| 1-medium | h handoff | ms | 30 | 0.081 | 0.11 | 0.16 | 1.09 | 1.44 | 0.17 | 0.24 |
| 1-medium | l stretch | x | 30 | 1.06 | 1.31 | 1.36 | 1.46 | 1.46 | 1.30 | 0.0816 |
| 2-medium | h wait | ms | 30 | 413.6 | 436.7 | 458.9 | 930.5 | 1114 | 460.4 | 124.5 |
| 2-medium | l delay | ms | 30 | 413.6 | 436.6 | 458.8 | 930.3 | 1114 | 460.1 | 124.5 |
| 2-medium | h handoff | ms | 30 | 0.07 | 0.13 | 1.00 | 1.92 | 1.95 | 0.34 | 0.52 |
| 2-medium | l stretch | x | 30 | 1.17 | 1.45 | 1.51 | 1.59 | 1.60 | 1.44 | 0.078 |
| 1-medium-boosted | h wait | ms | 30 | 313.4 | 404.5 | 426.9 | 786.3 | 920.2 | 401.2 | 106.9 |
| 1-medium-boosted | l delay | ms | 30 | 312.0 | 404.4 | 426.8 | 786.1 | 920.0 | 400.8 | 107.1 |
| 1-medium-boosted | h handoff | ms | 30 | 0.088 | 0.15 | 1.39 | 1.41 | 1.41 | 0.44 | 0.53 |
| 1-medium-boosted | l stretch | x | 30 | 1.03 | 1.28 | 1.42 | 1.48 | 1.49 | 1.25 | 0.14 |
| 2-medium-boosted | h wait | ms | 30 | 286.2 | 391.0 | 420.0 | 965.7 | 1186 | 404.7 | 153.8 |
| 2-medium-boosted | l delay | ms | 30 | 286.1 | 390.9 | 419.8 | 965.6 | 1186 | 404.6 | 153.8 |
| 2-medium-boosted | h handoff | ms | 30 | 0.071 | 0.14 | 0.19 | 0.42 | 0.48 | 0.15 | 0.0742 |
| 2-medium-boosted | l stretch | x | 30 | 0.96 | 1.33 | 1.40 | 1.41 | 1.41 | 1.31 | 0.0854 |
| 1-medium-boost-mid | h wait | ms | 30 | 313.2 | 401.7 | 417.3 | 970.0 | 1194 | 412.4 | 151.9 |
| 1-medium-boost-mid | l delay | ms | 30 | 312.8 | 401.5 | 417.1 | 969.8 | 1194 | 412.2 | 152.0 |
| 1-medium-boost-mid | h handoff | ms | 30 | 0.095 | 0.15 | 0.32 | 1.38 | 1.39 | 0.26 | 0.36 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.06 | 1.31 | 1.39 | 1.41 | 1.42 | 1.27 | 0.12 |
| 2-medium-boost-mid | h wait | ms | 30 | 349.0 | 365.8 | 386.9 | 845.8 | 1031 | 388.4 | 121.9 |
| 2-medium-boost-mid | l delay | ms | 30 | 348.9 | 365.6 | 386.7 | 845.7 | 1030 | 388.2 | 121.9 |
| 2-medium-boost-mid | h handoff | ms | 30 | 0.092 | 0.14 | 0.23 | 1.10 | 1.45 | 0.19 | 0.24 |
| 2-medium-boost-mid | l stretch | x | 30 | 0.93 | 1.22 | 1.26 | 1.28 | 1.29 | 1.20 | 0.0683 |

**Gain over the stage before** (`perf_stats.py --compare`, against `stage-7-before-fair.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h wait | ms | 299.8 | 301.6 | 0.99x (within noise) | +0.6% |
| alone | l delay | ms | 299.7 | 301.5 | 0.99x (within noise) | +0.6% |
| alone | h handoff | ms | 0.12 | 0.11 | 1.04x (within noise) | -3.8% |
| alone | chunk | ns | 859.0 | 883.0 | 0.97x (within noise) | +2.8% |
| 1-medium | h wait | ms | 398.3 | 395.2 | 1.01x (within noise) | -0.8% |
| 1-medium | l delay | ms | 398.2 | 395.1 | 1.01x (within noise) | -0.8% |
| 1-medium | h handoff | ms | 0.15 | 0.11 | 1.32x (within noise) | -24.0% |
| 1-medium | l stretch | x | 1.32 | 1.31 | 1.01x (within noise) | -0.9% |
| 2-medium | h wait | ms | 434.9 | 436.7 | 1.00x (within noise) | +0.4% |
| 2-medium | l delay | ms | 434.8 | 436.6 | 1.00x (within noise) | +0.4% |
| 2-medium | h handoff | ms | 0.12 | 0.13 | 0.97x (within noise) | +3.6% |
| 2-medium | l stretch | x | 1.46 | 1.45 | 1.01x (within noise) | -0.7% |
| 1-medium-boosted | h wait | ms | 398.7 | 404.5 | 0.99x (within noise) | +1.5% |
| 1-medium-boosted | l delay | ms | 398.5 | 404.4 | 0.99x (within noise) | +1.5% |
| 1-medium-boosted | h handoff | ms | 0.26 | 0.15 | 1.72x (within noise) | -42.0% |
| 1-medium-boosted | l stretch | x | 1.28 | 1.28 | 1.01x (within noise) | -0.6% |
| 2-medium-boosted | h wait | ms | 390.8 | 391.0 | 1.00x (within noise) | +0.0% |
| 2-medium-boosted | l delay | ms | 390.7 | 390.9 | 1.00x (within noise) | +0.0% |
| 2-medium-boosted | h handoff | ms | 0.14 | 0.14 | 1.03x (within noise) | -2.8% |
| 2-medium-boosted | l stretch | x | 1.33 | 1.33 | 1.00x (within noise) | -0.2% |
| 1-medium-boost-mid | h wait | ms | 397.3 | 401.7 | 0.99x (within noise) | +1.1% |
| 1-medium-boost-mid | l delay | ms | 397.2 | 401.5 | 0.99x (within noise) | +1.1% |
| 1-medium-boost-mid | h handoff | ms | 0.15 | 0.15 | 1.01x (within noise) | -0.7% |
| 1-medium-boost-mid | l stretch | x | 1.32 | 1.31 | 1.00x (within noise) | -0.4% |
| 2-medium-boost-mid | h wait | ms | 361.8 | 365.8 | 0.99x (within noise) | +1.1% |
| 2-medium-boost-mid | l delay | ms | 361.7 | 365.6 | 0.99x (within noise) | +1.1% |
| 2-medium-boost-mid | h handoff | ms | 0.14 | 0.14 | 1.01x (within noise) | -0.7% |
| 2-medium-boost-mid | l stretch | x | 1.23 | 1.22 | 1.01x (within noise) | -0.7% |

**What it says.**

- **Nothing moves.** Every median is within the spread, and 15 of 210 hand-offs take 1 ms or more, where 12 did. The change is one of correctness. The likely reason, not tested: a holder that inherits the high thread's weight has a deadline at most 12 ms of virtual time ahead even with a whole new request, and a medium thread's request is 64 ms, so the holder comes first either way.
- What a thread gains whose weight changes many times within one request is not measured. No bench here has one.

### Stage 8: Fair reschedules for an owner made heavier, and sets its debt aside

- **Commit**: `d3a9dda2b` (`docs/changes/261222/kernel-task-sched.md`). The control is the kernel of `64615f816` with the tests and the bench of the new commit.
- **Decision and prediction**: on 2026-12-22 the user asked for item 3 of `docs/repairs/261216/kernel-task-sched.md`, and, once the owner's debt turned out to stand in the way, chose that it runs first and pays later. No prediction: the user has paused them.
- **What the cases before could not show.** Every thread but the controller shares a CPU there, so the weight reaches the holder inside the high thread's own park, which reschedules that CPU anyway. Two cases are new, `1-medium-elsewhere` and `2-medium-elsewhere`: the high thread asks from the controller's CPU, once the holder has lost its own CPU to the medium threads. It asks at 10 points, spread over the time the holder waits for its turn, 29 ms apart for each medium thread, so that neither the best moment nor the worst is picked.
- **Metrics that are new**, for these two cases:
  - `l resume`: from the high thread asking to the holder running again, in ms.
  - `l stopped`: how long the holder had been without the CPU when the high thread asked, in ms. A check that the two builds were asked at the same points.
- **Samples**: both disciplines, `n = 30` for each case and metric, three boots of 10 rounds of each build, the four builds booted side by side, load average 11 to 13 on 15 cores. In `priority-inversion/stage-8-before-fair.csv`, `stage-8-fair.csv`, `stage-8-before-rr.csv` and `stage-8-rr.csv`.

Fair (`stage-8-fair.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 283.6 | 297.8 | 301.6 | 313.4 | 318.0 | 298.2 | 5.31 |
| alone | l delay | ms | 30 | 283.5 | 297.6 | 301.4 | 313.3 | 317.8 | 298.1 | 5.31 |
| alone | h handoff | ms | 30 | 0.11 | 0.13 | 0.21 | 0.27 | 0.29 | 0.15 | 0.0413 |
| alone | chunk | ns | 30 | 803.0 | 851.0 | 877.2 | 899.0 | 906.0 | 855.4 | 18.3 |
| 1-medium | h wait | ms | 30 | 386.5 | 393.0 | 400.5 | 457.5 | 478.6 | 396.5 | 16.0 |
| 1-medium | l delay | ms | 30 | 386.3 | 392.8 | 400.3 | 457.2 | 478.3 | 396.2 | 16.0 |
| 1-medium | h handoff | ms | 30 | 0.18 | 0.23 | 0.26 | 0.34 | 0.36 | 0.23 | 0.0339 |
| 1-medium | l stretch | x | 30 | 1.26 | 1.32 | 1.35 | 1.53 | 1.59 | 1.33 | 0.0528 |
| 2-medium | h wait | ms | 30 | 422.1 | 430.4 | 436.5 | 442.6 | 443.1 | 431.0 | 4.82 |
| 2-medium | l delay | ms | 30 | 421.9 | 430.3 | 436.3 | 442.4 | 442.9 | 430.9 | 4.82 |
| 2-medium | h handoff | ms | 30 | 0.081 | 0.14 | 0.20 | 0.21 | 0.21 | 0.14 | 0.0362 |
| 2-medium | l stretch | x | 30 | 1.35 | 1.44 | 1.47 | 1.49 | 1.49 | 1.45 | 0.0233 |
| 1-medium-boosted | h wait | ms | 30 | 319.8 | 388.9 | 395.6 | 397.9 | 398.7 | 366.4 | 31.9 |
| 1-medium-boosted | l delay | ms | 30 | 319.5 | 388.7 | 395.4 | 397.7 | 398.4 | 366.1 | 32.1 |
| 1-medium-boosted | h handoff | ms | 30 | 0.17 | 0.25 | 0.45 | 1.65 | 1.69 | 0.35 | 0.36 |
| 1-medium-boosted | l stretch | x | 30 | 1.03 | 1.30 | 1.33 | 1.34 | 1.34 | 1.23 | 0.11 |
| 2-medium-boosted | h wait | ms | 30 | 283.5 | 387.7 | 396.6 | 405.2 | 408.5 | 350.6 | 47.7 |
| 2-medium-boosted | l delay | ms | 30 | 283.4 | 387.4 | 396.3 | 404.9 | 408.1 | 350.5 | 47.7 |
| 2-medium-boosted | h handoff | ms | 30 | 0.099 | 0.19 | 0.27 | 0.37 | 0.41 | 0.19 | 0.0743 |
| 2-medium-boosted | l stretch | x | 30 | 1.19 | 1.31 | 1.34 | 1.36 | 1.37 | 1.30 | 0.036 |
| 1-medium-boost-mid | h wait | ms | 30 | 314.3 | 389.6 | 397.1 | 401.2 | 402.7 | 373.7 | 29.2 |
| 1-medium-boost-mid | l delay | ms | 30 | 312.8 | 389.3 | 396.8 | 401.0 | 402.4 | 372.7 | 30.3 |
| 1-medium-boost-mid | h handoff | ms | 30 | 0.17 | 0.24 | 2.98 | 3.97 | 4.03 | 0.98 | 1.27 |
| 1-medium-boost-mid | l stretch | x | 30 | 1.04 | 1.30 | 1.32 | 1.34 | 1.34 | 1.25 | 0.10 |
| 2-medium-boost-mid | h wait | ms | 30 | 351.8 | 363.7 | 372.1 | 376.8 | 377.8 | 364.9 | 5.22 |
| 2-medium-boost-mid | l delay | ms | 30 | 351.7 | 363.4 | 371.8 | 376.5 | 377.5 | 364.7 | 5.21 |
| 2-medium-boost-mid | h handoff | ms | 30 | 0.16 | 0.24 | 0.34 | 0.35 | 0.35 | 0.25 | 0.0497 |
| 2-medium-boost-mid | l stretch | x | 30 | 1.15 | 1.22 | 1.25 | 1.26 | 1.26 | 1.22 | 0.0231 |
| 1-medium-elsewhere | h wait | ms | 30 | 284.4 | 316.6 | 342.0 | 382.2 | 395.6 | 317.1 | 23.2 |
| 1-medium-elsewhere | l delay | ms | 30 | 284.1 | 316.3 | 341.7 | 382.0 | 395.3 | 316.8 | 23.2 |
| 1-medium-elsewhere | h handoff | ms | 30 | 0.15 | 0.22 | 0.30 | 0.35 | 0.36 | 0.24 | 0.0559 |
| 1-medium-elsewhere | l stretch | x | 30 | 1.19 | 1.36 | 1.45 | 1.56 | 1.58 | 1.34 | 0.0913 |
| 1-medium-elsewhere | l resume | ms | 30 | 0.20 | 0.25 | 5.53 | 12.8 | 13.4 | 1.56 | 3.33 |
| 1-medium-elsewhere | l stopped | ms | 30 | 5.51 | 132.7 | 237.0 | 264.0 | 264.4 | 132.7 | 84.3 |
| 2-medium-elsewhere | h wait | ms | 30 | 327.3 | 360.9 | 381.9 | 387.1 | 387.6 | 359.2 | 18.8 |
| 2-medium-elsewhere | l delay | ms | 30 | 327.1 | 360.6 | 381.7 | 386.8 | 387.3 | 359.0 | 18.8 |
| 2-medium-elsewhere | h handoff | ms | 30 | 0.15 | 0.21 | 0.33 | 0.42 | 0.42 | 0.24 | 0.0768 |
| 2-medium-elsewhere | l stretch | x | 30 | 1.39 | 1.54 | 1.62 | 1.71 | 1.73 | 1.53 | 0.0861 |
| 2-medium-elsewhere | l resume | ms | 30 | 0.23 | 0.27 | 1.72 | 14.7 | 15.0 | 1.67 | 4.26 |
| 2-medium-elsewhere | l stopped | ms | 30 | 5.50 | 263.2 | 472.9 | 523.6 | 523.8 | 263.3 | 168.9 |

**Gain over the stage before** (`perf_stats.py --compare`, against `stage-8-before-fair.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| alone | h wait | ms | 296.9 | 297.8 | 1.00x (within noise) | +0.3% |
| alone | l delay | ms | 296.6 | 297.6 | 1.00x (within noise) | +0.3% |
| alone | h handoff | ms | 0.12 | 0.13 | 0.91x (within noise) | +10.0% |
| alone | chunk | ns | 845.5 | 851.0 | 0.99x (within noise) | +0.7% |
| 1-medium | h wait | ms | 389.9 | 393.0 | 0.99x (within noise) | +0.8% |
| 1-medium | l delay | ms | 389.7 | 392.8 | 0.99x (within noise) | +0.8% |
| 1-medium | h handoff | ms | 0.17 | 0.23 | 0.74x (within noise) | +35.2% |
| 1-medium | l stretch | x | 1.32 | 1.32 | 1.00x (within noise) | -0.3% |
| 2-medium | h wait | ms | 428.2 | 430.4 | 0.99x (within noise) | +0.5% |
| 2-medium | l delay | ms | 427.9 | 430.3 | 0.99x (within noise) | +0.6% |
| 2-medium | h handoff | ms | 0.16 | 0.14 | 1.14x (within noise) | -12.1% |
| 2-medium | l stretch | x | 1.45 | 1.44 | 1.00x (within noise) | -0.3% |
| 1-medium-boosted | h wait | ms | 384.2 | 388.9 | 0.99x (within noise) | +1.2% |
| 1-medium-boosted | l delay | ms | 384.0 | 388.7 | 0.99x (within noise) | +1.2% |
| 1-medium-boosted | h handoff | ms | 0.26 | 0.25 | 1.05x (within noise) | -4.6% |
| 1-medium-boosted | l stretch | x | 1.31 | 1.30 | 1.00x (within noise) | -0.5% |
| 2-medium-boosted | h wait | ms | 385.3 | 387.7 | 0.99x (within noise) | +0.6% |
| 2-medium-boosted | l delay | ms | 385.0 | 387.4 | 0.99x (within noise) | +0.6% |
| 2-medium-boosted | h handoff | ms | 0.21 | 0.19 | 1.11x (within noise) | -10.1% |
| 2-medium-boosted | l stretch | x | 1.31 | 1.31 | 1.00x (within noise) | +0.1% |
| 1-medium-boost-mid | h wait | ms | 390.2 | 389.6 | 1.00x (within noise) | -0.1% |
| 1-medium-boost-mid | l delay | ms | 389.9 | 389.3 | 1.00x (within noise) | -0.2% |
| 1-medium-boost-mid | h handoff | ms | 0.22 | 0.24 | 0.94x (within noise) | +6.3% |
| 1-medium-boost-mid | l stretch | x | 1.32 | 1.30 | 1.01x (within noise) | -0.9% |
| 2-medium-boost-mid | h wait | ms | 362.9 | 363.7 | 1.00x (within noise) | +0.2% |
| 2-medium-boost-mid | l delay | ms | 362.7 | 363.4 | 1.00x (within noise) | +0.2% |
| 2-medium-boost-mid | h handoff | ms | 0.23 | 0.24 | 0.96x (within noise) | +3.7% |
| 2-medium-boost-mid | l stretch | x | 1.23 | 1.22 | 1.00x (within noise) | -0.2% |
| 1-medium-elsewhere | h wait | ms | 331.1 | 316.6 | 1.05x (within noise) | -4.4% |
| 1-medium-elsewhere | l delay | ms | 330.8 | 316.3 | 1.05x (within noise) | -4.4% |
| 1-medium-elsewhere | h handoff | ms | 0.28 | 0.22 | 1.27x (within noise) | -21.1% |
| 1-medium-elsewhere | l stretch | x | 1.40 | 1.36 | 1.03x (within noise) | -2.9% |
| 1-medium-elsewhere | l resume | ms | 37.7 | 0.25 | 149.26x | -99.3% |
| 1-medium-elsewhere | l stopped | ms | 132.9 | 132.7 | 1.00x (within noise) | -0.2% |
| 2-medium-elsewhere | h wait | ms | 377.0 | 360.9 | 1.04x (within noise) | -4.3% |
| 2-medium-elsewhere | l delay | ms | 376.7 | 360.6 | 1.04x (within noise) | -4.3% |
| 2-medium-elsewhere | h handoff | ms | 0.26 | 0.21 | 1.28x (within noise) | -21.8% |
| 2-medium-elsewhere | l stretch | x | 1.61 | 1.54 | 1.05x (within noise) | -4.6% |
| 2-medium-elsewhere | l resume | ms | 55.3 | 0.27 | 204.04x | -99.5% |
| 2-medium-elsewhere | l stopped | ms | 262.5 | 263.2 | 1.00x (within noise) | +0.3% |

Round-robin, `1-medium` and the new cases (against `stage-8-before-rr.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-medium | h wait | ms | 621.6 | 621.9 | 1.00x (within noise) | +0.1% |
| 1-medium | l delay | ms | 556.1 | 555.8 | 1.00x (within noise) | -0.1% |
| 1-medium | h handoff | ms | 65.8 | 65.8 | 1.00x (within noise) | +0.0% |
| 1-medium | l stretch | x | 1.87 | 1.88 | 1.00x (within noise) | +0.5% |
| 1-medium-elsewhere | h wait | ms | 361.1 | 358.1 | 1.01x (within noise) | -0.8% |
| 1-medium-elsewhere | l delay | ms | 360.8 | 357.8 | 1.01x (within noise) | -0.8% |
| 1-medium-elsewhere | h handoff | ms | 0.24 | 0.26 | 0.92x (within noise) | +8.8% |
| 1-medium-elsewhere | l stretch | x | 1.97 | 1.97 | 1.00x (within noise) | +0.3% |
| 1-medium-elsewhere | l resume | ms | 7.14 | 5.28 | 1.35x (within noise) | -26.1% |
| 1-medium-elsewhere | l stopped | ms | 132.1 | 132.7 | 1.00x (within noise) | +0.5% |
| 2-medium-elsewhere | h wait | ms | 494.9 | 517.6 | 0.96x (within noise) | +4.6% |
| 2-medium-elsewhere | l delay | ms | 494.6 | 517.3 | 0.96x (within noise) | +4.6% |
| 2-medium-elsewhere | h handoff | ms | 0.23 | 0.23 | 1.01x (within noise) | -0.9% |
| 2-medium-elsewhere | l stretch | x | 2.95 | 2.92 | 1.01x (within noise) | -1.2% |
| 2-medium-elsewhere | l resume | ms | 36.3 | 48.1 | 0.75x (within noise) | +32.6% |
| 2-medium-elsewhere | l stopped | ms | 263.1 | 262.7 | 1.00x (within noise) | -0.1% |

**What it says.**

- **The holder runs at once.** `l resume` falls from 37.7 to 0.25 ms at the median with one medium thread, and from 55.3 to 0.27 with two. The worst of 30 falls from 65.5 to 13.4, and from 127 to 15.0.
- **8 of 60 rounds still took 4 to 15 ms.** The pick was then another thread that was owed service and had the earlier deadline, as the rule allows; that is from reading and was not traced (item 2 of `docs/repairs/261222/kernel-task-sched.md`).
- **What the high thread waits falls less, 4 percent**, 330.8 to 316.3 ms and 376.7 to 360.6, within the spread. That is 14 to 16 ms, where the holder starts 37 to 55 ms sooner. Where the rest goes was not looked into: a holder that starts later may lose the CPU less often afterwards.
- **Nothing moves where every thread shares a CPU**, nor under round-robin, which answers no.
- **What it costs** is a clock update at every change of weight, and under Fair a pick. `waitkey.bench` has it: 1.6 us more a hand-off under round-robin and 2.7 under Fair, within the spread (`docs/perf/261218/wait-queue-key.md`).

## Conclusion

The problem exists and is measurable, but only under Fair. There the high thread waits 5.5 to 11 times as long as the critical section needs, by the weights' own arithmetic about 5.07 times longer for each medium thread added. Under round-robin priority is not read at all, so a thread that inherits a higher one's priority changes nothing, and the `boosted` cases show it: round-robin has no inversion to fix, only the equal sharing and the handoff behind it, which inheritance does not reach.

Stage 2 cut it. The `Mutex` lends its waiters' weight to its holder, and under Fair `l stretch` falls at the median from 5.52 and 11.1 in the baseline to 1.23 and 1.54 (the same boots' control, without the `Mutex` taking part, measured 5.72 and 11.3, so the control's was 4.65 and 7.33 times as high). What the high thread waits falls from 5.5 and 11.1 times what the critical section takes alone to 1.21 and 1.62 times. That is within the spread of what stage 1 reached by raising the holder by hand (the control's `boost-mid`, 1.19 and 1.43), and a little above what the weights give (1.19 and 1.38), as the baseline's `boosted` cases were (3 and 9 percent above their 1.20 and 1.39, against 3 and 12). It came with a wide tail under Fair, listed below, and a slice-sized handoff in the `boosted` cases, which stage 3 removed. Under round-robin nothing moved, as it must: it reads no priority, so there was no inversion to fix there, only the equal sharing and the handoff behind it.

Not explained, and not done:
- What sets a figure near 1.2 with one medium thread (stage 4 answers a part: one turn of the medium thread fits the window), where a second weight of the high thread's lowers it less than the weights say (`boosted`: 1.22 against 1.10 expected), and the margin above the weights (with two, 1.44 against 1.20, as the control's 1.62 against 1.39).
- The wide tail of the after build under Fair, and the drift of its `chunk` in two of three boots.
- A holder that is asked for from another CPU and is not the pick at once: it waits for the end of the running turn, 4 to 15 ms in 8 of 60 rounds (stage 8). Under round-robin, whose discipline answers no to every change of weight, it waits for its turn as before: 5.28 ms at the median with one medium thread, 48.1 with two, up to 153.
- The cost of the transaction the slow path now takes on each contended acquire and release is not separated. The `alone` rows of `h handoff` are the only place it could show (0.0695 to 0.086 ms under round-robin, 0.081 to 0.10 under Fair), and this report does not attribute them.
- A run on hardware; a smaller gap between the priorities (a gap of one level is 1.225, and the stretch with it); a holder on another CPU than the medium threads, where there is nothing to be outweighed by and no inversion; a lock of another kind than `Mutex`.
