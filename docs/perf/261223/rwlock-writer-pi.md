# rwlock-writer-pi: performance report

**Date**: 2026-12-23
**Status**: Optimizing

## Question

`sync::RwLock` passes no priority to the writer that holds it: its two wait queues are plain `WaitQueue`s, so a writer of low priority runs at its own weight however important the threads waiting for it are. The user chose on 2026-12-23 to give the writer priority inheritance, and to measure the lock as it is first, so that the change is compared against numbers rather than against expectations.

The design that follows keeps one owned wait queue in place of the two (readers, writers). That changes the order waiters are woken in, so the baseline records not only what inheritance should win (the wait behind a low-priority writer) but also what one queue could lose: how many readers get in together, and how much work a contended lock gets done.

`docs/repairs/261214/kernel-sync.md` item 1 (a woken writer can be overtaken) is not what this answers and is not expected to change.

## Method

- **Machine and build**: QEMU `x86-64` (`tcg`), 4 CPUs, `dbg` image, Fair discipline, lockdep off: `python3 tools/set.py bringup.x86 --out out/rwlock-fair --args 'sched_normal_discipline="fair" lockdep_enable=false'`. The lock is as of `4da916d58`, plus `rwlock.bench` (`benches/kernel/sync/rwlock_bench.cpp`). Not hardware numbers.
- **The writers-only case** (`0r-2w`) was added for stage 1; the data below is a run with it, of the lock still unchanged.
- **Command**: `SMP=4 python3 scripts/kshell_run.py --out out/rwlock-fair --command-timeout 900 "log verb=level level=info" "rwlock.bench csv rounds=11"`, three boots, each started once the host was quiet. The first round of a boot is a warm-up, so each case has 30 samples, in `rwlock-writer-pi/baseline.csv`. `rwlock-writer-pi/predictions.py` sets every sample against its prediction.
- **Cases and metrics**: described at the top of the benchmark's source.

### Predicted before measuring

Written before any sample was read. A two-round trial of an earlier version (holds of 20 us) had been seen. A figure outside its tolerance is not a result until it is explained: by the model, by the benchmark or by the lock. The predicted figures and tolerances below have not been changed since; how two of them are measured has (see Baseline, "The first run").

**Inversion.** Under Fair the holder shares its CPU with `n` medium threads by weight, and a medium thread outweighs it 1.225^8 = 5.07 times, as the high priority outweighs the medium one. With `T_alone` the wait of the same round's control:

| case | wait | tolerance |
|---|---|---|
| 1-medium | 6.07 `T_alone` (607 ms) | 8% |
| 2-medium | 11.14 `T_alone` (1114 ms) | 8% |
| 2-medium-boosted | 1.39 `T_alone` (139 ms) | 8% |

The tolerance is one slice: the discipline keeps a thread's service within one request (8 ms, of the 100 ms of the critical section) of its share. A writer asking and a reader asking have the same figures, the lock as it is telling them apart nowhere on this path.

**Load.** `H` = 500 us a hold, `P` = 20 us a pause, `L` the wake-up latency (in the first run, what a `hand-off` case calibrated before each round; now the window's own, 2`L` = `r wake` + `w wake`). From `rwlock.cpp`: a writer's release gives the lock to every waiting reader at once; the last reader's release wakes one writer, which has to take it, and readers are kept out meanwhile. A woken thread does not preempt a running one of its discipline. `P < L`, both short against `H`, so whoever releases is waiting again before the other side is done. `T` is the time from one writer's hold to the next:

| case | `T` | reads / writes | together | reader's wait | writer's wait |
|---|---|---|---|---|---|
| 3r-1w | 2H + 2L | 3 | 3 | H + 2L - P | H + 2L - P |
| 2r-2w | 2H + 2L | 2 | 2 | H + 2L - P | 3H + 4L - P |
| 6r-2w | 3H + P + 2L | 6 | 4 | 2H + 2L | 5H + P + 4L |

Writes a second are 1 / `T`. 6r-2w has two threads a CPU, so its batch of readers runs in two halves, and four is the most that can be inside. With `L` = 50 us, for scale, `T` is 1100, 1100 and 1620 us.

| figure | tolerance | why |
|---|---|---|
| reads / writes | 3% | the order of wake-ups alone; no time enters it |
| together | 0.2 readers | `H` is long against the spread of the wake-ups |
| writes a second, mean waits | 10% | `L` is a tenth of `T`; parking and the spread of wake-ups are not in the model |
| longest waits | none | one sample a window, set by the host's noise |

## Baseline

`rwlock-writer-pi/baseline.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| read-alone | h wait | ms | 30 | 98.1 | 105.7 | 108.9 | 109.6 | 109.8 | 104.6 | 3.64 |
| read-1-medium | h wait | ms | 30 | 541.6 | 592.5 | 601.9 | 604.2 | 604.9 | 578.2 | 23.7 |
| read-1-medium | stretch | x | 30 | 5.74 | 5.98 | 6.10 | 6.15 | 6.16 | 5.96 | 0.12 |
| read-2-medium | h wait | ms | 30 | 999.1 | 1094 | 1142 | 1151 | 1152 | 1078 | 53.2 |
| read-2-medium | stretch | x | 30 | 10.4 | 11.1 | 11.4 | 11.7 | 11.7 | 11.0 | 0.34 |
| read-2-medium-boosted | h wait | ms | 30 | 129.2 | 142.2 | 148.8 | 152.7 | 153.7 | 141.6 | 6.07 |
| read-2-medium-boosted | stretch | x | 30 | 1.40 | 1.45 | 1.48 | 1.50 | 1.50 | 1.45 | 0.0296 |
| write-alone | h wait | ms | 30 | 98.4 | 104.8 | 108.5 | 109.4 | 109.6 | 104.5 | 3.31 |
| write-1-medium | h wait | ms | 30 | 542.9 | 589.2 | 600.4 | 615.7 | 618.5 | 576.7 | 25.3 |
| write-1-medium | stretch | x | 30 | 5.70 | 5.95 | 6.09 | 6.23 | 6.28 | 5.95 | 0.14 |
| write-2-medium | h wait | ms | 30 | 990.9 | 1088 | 1145 | 1187 | 1198 | 1080 | 55.5 |
| write-2-medium | stretch | x | 30 | 10.4 | 11.0 | 11.5 | 11.9 | 12.0 | 11.1 | 0.35 |
| write-2-medium-boosted | h wait | ms | 30 | 130.6 | 141.1 | 149.8 | 150.0 | 150.0 | 141.5 | 6.09 |
| write-2-medium-boosted | stretch | x | 30 | 1.40 | 1.44 | 1.48 | 1.49 | 1.49 | 1.45 | 0.027 |
| 3r-1w | writes | 1/s | 30 | 855.4 | 894.1 | 924.9 | 927.0 | 927.6 | 897.8 | 18.6 |
| 3r-1w | w wait mean | us | 30 | 539.7 | 567.7 | 582.1 | 595.9 | 599.9 | 563.9 | 16.0 |
| 3r-1w | w wait longest | us | 30 | 566.0 | 886.5 | 1945 | 3299 | 3465 | 1120 | 680.0 |
| 3r-1w | w release | us | 30 | 15.5 | 20.9 | 24.2 | 31.8 | 33.4 | 20.8 | 3.87 |
| 3r-1w | w wake | us | 30 | 31.4 | 45.2 | 53.1 | 64.9 | 67.8 | 44.0 | 8.84 |
| 3r-1w | reads | 1/s | 30 | 2566 | 2681 | 2777 | 2780 | 2781 | 2694 | 56.3 |
| 3r-1w | together | readers | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0.00116 |
| 3r-1w | r wait mean | us | 30 | 549.2 | 582.2 | 601.9 | 620.4 | 625.1 | 578.3 | 19.7 |
| 3r-1w | r wait longest | us | 30 | 586.0 | 955.0 | 1717 | 3590 | 3702 | 1208 | 752.6 |
| 3r-1w | r wake | us | 30 | 37.6 | 48.3 | 57.4 | 67.8 | 69.4 | 48.6 | 7.83 |
| 2r-2w | writes | 1/s | 30 | 878.1 | 914.7 | 934.7 | 937.8 | 938.1 | 916.2 | 14.5 |
| 2r-2w | w wait mean | us | 30 | 1599 | 1641 | 1677 | 1714 | 1728 | 1641 | 30.6 |
| 2r-2w | w wait longest | us | 30 | 1633 | 2014 | 2761 | 7965 | 9033 | 2357 | 1433 |
| 2r-2w | w release | us | 30 | 12.4 | 18.1 | 21.4 | 23.8 | 24.6 | 17.7 | 3.25 |
| 2r-2w | least | % | 30 | 49.9 | 49.9 | 50.0 | 50.0 | 50.0 | 49.9 | 0.0556 |
| 2r-2w | w wake | us | 30 | 27.5 | 39.9 | 48.3 | 59.1 | 63.2 | 39.3 | 8.36 |
| 2r-2w | reads | 1/s | 30 | 1752 | 1833 | 1872 | 1874 | 1874 | 1832 | 29.5 |
| 2r-2w | together | readers | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0.000548 |
| 2r-2w | r wait mean | us | 30 | 537.3 | 556.9 | 571.9 | 588.8 | 593.0 | 557.1 | 14.1 |
| 2r-2w | r wait longest | us | 30 | 573.0 | 862.5 | 1341 | 6134 | 7490 | 1164 | 1269 |
| 2r-2w | r wake | us | 30 | 34.8 | 42.9 | 48.3 | 54.4 | 54.5 | 42.6 | 5.71 |
| 6r-2w | writes | 1/s | 30 | 558.6 | 597.7 | 613.9 | 615.2 | 615.5 | 597.8 | 13.1 |
| 6r-2w | w wait mean | us | 30 | 2704 | 2789 | 2849 | 2953 | 2988 | 2785 | 63.3 |
| 6r-2w | w wait longest | us | 30 | 2760 | 3300 | 4109 | 6396 | 6482 | 3541 | 869.3 |
| 6r-2w | w release | us | 30 | 22.6 | 33.2 | 39.8 | 52.4 | 55.7 | 33.0 | 7.47 |
| 6r-2w | least | % | 30 | 49.8 | 50.0 | 50.0 | 50.0 | 50.0 | 49.9 | 0.0849 |
| 6r-2w | w wake | us | 30 | 27.3 | 37.7 | 45.4 | 67.6 | 73.4 | 38.5 | 9.48 |
| 6r-2w | reads | 1/s | 30 | 3351 | 3581 | 3685 | 3694 | 3695 | 3587 | 77.3 |
| 6r-2w | together | readers | 30 | 3.99 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 0.00261 |
| 6r-2w | r wait mean | us | 30 | 1098 | 1140 | 1171 | 1227 | 1245 | 1140 | 32.4 |
| 6r-2w | r wait longest | us | 30 | 1156 | 1659 | 2431 | 4692 | 4827 | 1868 | 831.7 |
| 6r-2w | r wake | us | 30 | 45.0 | 58.8 | 70.7 | 89.7 | 95.7 | 59.4 | 11.1 |
| 0r-2w | writes | 1/s | 30 | 1846 | 1936 | 1947 | 1948 | 1948 | 1932 | 18.8 |
| 0r-2w | w wait mean | us | 30 | 2.07 | 411.8 | 538.3 | 571.6 | 572.9 | 334.5 | 189.4 |
| 0r-2w | w wait longest | us | 30 | 9.00 | 260106 | 464594 | 519448 | 522905 | 257665 | 174332 |
| 0r-2w | w release | us | 30 | 8.37 | 11.1 | 13.6 | 26.8 | 31.4 | 11.7 | 4.13 |
| 0r-2w | least | % | 30 | 0 | 19.7 | 36.4 | 41.7 | 42.8 | 19.3 | 13.1 |
| 0r-2w | w wake | us | 25 | 26.0 | 45.0 | 69.8 | 76.7 | 77.0 | 47.5 | 15.3 |

### Against the predictions

| figure | median error | within | range |
|---|---|---|---|
| read-1-medium stretch | -1.4% | 30/30 | -5.5% +1.5% |
| read-2-medium stretch | -0.4% | 30/30 | -6.4% +5.3% |
| read-2-medium-boosted stretch | +3.8% | 30/30 | +0.6% +7.7% |
| write-1-medium stretch | -1.9% | 30/30 | -6.1% +3.5% |
| write-2-medium stretch | -1.0% | 30/30 | -6.7% +7.4% |
| write-2-medium-boosted stretch | +3.6% | 30/30 | +0.3% +7.2% |
| 3r-1w reads/writes | +0.0% | 30/30 | -0.2% +0.2% |
| 3r-1w together | worst 0.00 readers | 30/30 | |
| 3r-1w writes/s | -2.1% | 30/30 | -2.7% -0.8% |
| 3r-1w r wait mean | +1.2% | 30/30 | -0.1% +2.0% |
| 3r-1w w wait mean | -1.6% | 30/30 | -2.8% -0.6% |
| 2r-2w reads/writes | +0.0% | 30/30 | -0.2% +0.2% |
| 2r-2w together | worst 0.00 readers | 30/30 | |
| 2r-2w writes/s | -0.8% | 30/30 | -1.9% -0.3% |
| 2r-2w r wait mean | -0.8% | 30/30 | -1.2% -0.5% |
| 2r-2w w wait mean | -0.2% | 30/30 | -0.5% +0.7% |
| 6r-2w reads/writes | +0.0% | 30/30 | -0.3% +0.3% |
| 6r-2w together | worst 0.01 readers | 30/30 | |
| 6r-2w writes/s | -3.4% | 30/30 | -5.7% -2.0% |
| 6r-2w r wait mean | +4.0% | 30/30 | +2.3% +6.5% |
| 6r-2w w wait mean | +2.6% | 30/30 | +1.4% +4.6% |

All 630 figures are within tolerance. The run before this one (the same lock, before the writers-only case was added) had two stretches outside (`read-2-medium` -8.1%, `write-2-medium-boosted` +8.4% against 8%), and their tolerance was derived wrongly: one slice bounds how far the holder is from its share at one moment, but the wait runs between two moments, and the high thread asks after the holder has had part of a slice ahead of its share. The bound over an interval is two slices. That those two samples are cases of it has not been shown.

The structure of the lock's wake-up order is as read from the code: reads for each write are 3, 2 and 6 and the readers inside together 3, 2 and 4 in every sample.

### The first run

`rwlock-writer-pi/baseline-first.csv`, on `d419648e5`. The structural figures were already exact and the medians within tolerance, but single rounds were not: 133 of 180 inversion waits within 8%, and reader's and writer's waits out by up to 41%. Both measured a figure against something taken at another moment, an emulated CPU's speed following its host's load: the inversion wait against the round's control (which took 90 to 140 ms where 100 was calibrated), the load's waits against a latency calibrated before the round. Changed for the second run: the inversion part counts the chunks done during the wait, and the load part measures the wake-up latency inside its window.

The second run, of the same method as the table above, also had a quieter host (5-minute load 5 to 7, against 9 to 12). By the old method its inversion waits are 158 of 180 within 8%, so both changes count: the quieter host from 133 to 158, the method from 158 to 178.

### What the next stage is compared against

- Inheritance should win: with two medium threads a high thread waits 1.09 s for a 100 ms critical section (median), and 0.142 s when the holder is raised by hand.
- One queue could lose: readers inside together 3, 2 and 4; writes a second 894, 915 and 598; reads a second 2681, 1833 and 3581 (3r-1w, 2r-2w, 6r-2w, medians).

## Stages

### Stage 1: one owned wait queue

- Commit: the one that adds these results. Design: `.agents/tasks/archive/2612/rwlock-writer-pi/DESIGN.md`.
- The user's decision: single queue, measured by the same program; today's wake order and hand-off, as recommended (implementation asked for on 2026-12-23 without naming either). Prediction: None.

#### Predicted before implementing

**Inversion**, either wake order. The holder's weight becomes its own plus its waiter's: with a medium thread weighing 1, a low one is 0.197 and a high one 5.07.

| case | stretch now | predicted | wait now | predicted | tolerance |
|---|---|---|---|---|---|
| 1-medium | 6.07 | 1.19 | 592 ms | 121 ms | 16% |
| 2-medium | 11.14 | 1.38 | 1094 ms | 141 ms | 16% |
| 2-medium-boosted | 1.39 | 1.20 | 142 ms | 122 ms | 16% |

The tolerance is the two-slice bound over an interval, 16 ms of 100. It does not tell a summed weight (1.20 boosted) from the larger of the two (1.39) for certain: a deterministic kernel test checks the sum.

**Load, the recommended design** (today's order, the writer handed the lock): the baseline's formulas and tolerances, unchanged. A change outside them is a defect, not a trade.

**Load, Zircon's order**, with `L` = 35 us for scale; the formulas are what is checked. Threads are started writers first, and a queue served in order keeps them so.

| case | `T` | writes in `T` | reads in `T` | reads / writes | together | each wait | writes/s | reads/s |
|---|---|---|---|---|---|---|---|---|
| 3r-1w | 2H + 2L | 1 | 3 | 3 | 3 | H + 2L - P | as now | as now |
| 2r-2w | 3H + 3L | 2 | 2 | 1 | 2 | 2H + 3L - P | 1250 (now 932) | 1250 (now 1861) |
| 6r-2w | 4H + P + 3L | 2 | 6 | 3 | 4 | 3H + 3L | 940 (now 608) | 2820 (now 3648) |

Tolerances as the baseline's. If a stall once puts a writer between 2r-2w's two readers, together reads 1 from then on; that too is a prediction about this order.

**Writers only** (`0r-2w`, added to the benchmark for this stage and measured on the lock as it is, before any change).

Two predictions of this case were wrong before the third figure held. The first, with the pause of the other cases, said one writer gets everything: the releaser asks again `P` = 20 us after it let go, and the woken writer takes `L` = 30 us. A two-round trial gave the writers 48% and 52%. The model had left out the release itself, which takes `R` = 11 us with its wake-up, so the releaser asked again as the woken writer arrived. The case therefore runs with no pause, and was predicted again before its runs:

| figure | predicted | measured, 30 samples | |
|---|---|---|---|
| less-served writer's share of holds | 0% | median 20%, 0 to 43%; 0 in 5 samples | wrong |
| writes/s | 1 / (H + R), 1960 | median 1936 | within 10% |
| writer's wait | only the served one's | mean 412 us; longest in a window median 260 ms, at most 523 ms | wrong |

What was wrong: "the releaser always wins". The lock does change hands now and then, so each writer has it for a long run, and the share depends on how many runs a window holds. The starvation itself is there: a writer waits up to 523 ms for a lock held 0.5 ms at a time, about a thousand holds, and in 5 of 30 windows it got nothing. That is repair item 1 (`docs/repairs/261214/kernel-sync.md`), reproduced. Why the lock changes hands when it does is not established.

**Handed the lock**, predicted before it is implemented, `L` = 45 us:

| figure | predicted | tolerance |
|---|---|---|
| less-served writer's share of holds | 50% | 5 points |
| writes/s | 1 / (H + L), 1835 | 10% |
| writer's mean wait | H + 2L - R, 580 us | 10% |
| longest writer's wait in a window | one hold ahead of each request | at most 10 ms (now 260 ms median) |

#### Measured

`rwlock-writer-pi/stage1.csv`, 2026-12-24: the same benchmark, command and three boots as the baseline, on the implemented lock. `predictions.py --stage1` (the figures above, written into it before the samples were taken) says 660 of 750 samples are within tolerance. All 90 that are not are in 6r-2w.

| figure | before | predicted | measured (median) | |
|---|---|---|---|---|
| high thread's wait, 1 medium | 592 ms | 121 ms | 123 ms | within |
| 2 medium | 1094 ms | 141 ms | 137 ms | within |
| 2 medium, holder raised by hand | 142 ms | 122 ms | 123 ms | within |
| 3r-1w, 2r-2w: ratio, together, writes/s, mean waits | | baseline's | medians -3.6% to +0.7% from them | within |
| writers only: less-served share | 20% | 50% | 49.9% | within |
| longest writer's wait in a window, median and worst | 260 ms, 523 ms | at most 10 ms | 0.6 ms, 1.7 ms | within |
| writer's mean wait | 412 us | 580 us | 566 us | within |
| writes/s | 1936 | 1835 | 1853 | within |
| 6r-2w: readers inside together | 4.00 | 4 | 5.05 | **out, 0/30** |
| writes/s | 598 | the formula's | 8% over it | out, 27/30 within |
| reader's mean wait | 1140 us | the formula's | 14% under | **out, 3/30** |
| writer's mean wait | 2789 us | the formula's | 32% under | **out, 0/30** |

**What inheritance won**: the wait behind a low writer is 4.8 and 8 times shorter. The stretches are 1.27, 1.39 and 1.27 against 1.19, 1.38 and 1.20.

**What hand-off cost**: two writers alone get 4% fewer writes and wait 37% longer on average, every turn now being a wake. In exchange neither is starved.

**6r-2w is not a gain.** It is the only case with woken readers on a writer's CPU, and there `w release` went from 33 us to 611 us, about one hold. The model said a woken thread does not preempt. That is wrong for the CPU it is put on: `Scheduler::reschedule_mask()` asks the CPU to pick again for any wake, whatever `Fair::unpark_preempt()` answers. The old lock happened to have no preemption point after its wake. Two effects follow, told apart by holding `task::AutoEagerReschedDisabler` over `serve_waiters()` for one boot (`stage1-experiment.csv`, 3 samples):

| | stage 1 | with the disabler | predicted |
|---|---|---|---|
| together | 5.05 | 4.00 | 4 |
| writes/s | 678 | 604 | 625 |
| reader's mean wait | 932 us | 1127 us | 1080 us |
| writer's mean wait | 1814 us | 2197 us | 2680 us |
| `w release` | 611 us | 592 us | |

1. Each waiter is now woken by itself, with a reschedule interrupt of its own, where the old code woke a list and then interrupted once. A second reader arriving on a CPU preempts the first while it holds, so more are inside than there are CPUs. The benchmark's holds are timed by the clock, so a preempted hold passes anyway and the throughput is inflated: no work was gained. The disabler removes this.
2. The transaction turns preemption back on as `release()` ends, and the request is paid there: the writer is switched out for the reader on its CPU, asks again about 590 us later, and so waits that much less. 2680 - 560 = 2120 us against 2197 measured. This stays with the disabler.

The first is a defect, fixed below. The second is a preemption point where the kernel has asked for one; the model is what was wrong.

#### With each CPU asked once

`OwnedWaitQueue::wake_threads_locked()` holds `task::AutoEagerReschedDisabler` over the wake, so every wake of an owned queue does, not the RwLock's alone. `PiWake.AWakeOfSeveralThreadsAsksTheirCpuOnce` failed before the change and passes with it. `rwlock-writer-pi/stage1-fix.csv`, 2026-12-24, same command, three boots: 719 of 750 samples are within tolerance.

| 6r-2w, median | before | predicted | stage 1 | fixed |
|---|---|---|---|---|
| readers inside together | 4.00 | 4 | 5.05 | 4.00 (30/30) |
| writes/s | 598 | 625 | 678 | 609 (29/30) |
| reader's mean wait | 1140 us | 1080 us | 932 us | 1113 us (29/30) |
| writer's mean wait | 2789 us | 2680 us | 1814 us | 2173 us (**1/30**) |
| `w release` | 33 us | | 611 us | 585 us |

- The writer's mean wait is the second effect above, which stays: 2120 us is what it gives, 2173 us was measured.
- The other two samples that are out are one window each of the second boot, during which another session's QEMU ran on the host: 428 writes/s there, 610 to 612 in every window of the third boot.
- The other cases are within tolerance in every sample, as in stage 1; the high thread's wait is 120 to 137 ms.

## Conclusion

Against the baseline, from `stage1-fix.csv` (`python3 scripts/perf_stats.py --compare` of the two files gives every case):

- A high thread's wait behind a low writer: 592 and 1094 ms to 120 to 137 ms, which is what a holder raised by hand gets.
- Two writers alone: the less-served one's share from 20% to 50%, its longest wait from 260 ms to 0.8 ms (median; 9 ms in the window another QEMU disturbed). Their price is 4% fewer writes and a mean wait 37% longer, every turn being a wake.
- Mixed loads: as before, but a writer of 6r-2w waits 22% less on average, being switched out at the end of `release()`.
- `docs/repairs/261214/kernel-sync.md` item 1 is closed by the hand-off.

Not done: readers that hold the lock are not boosted; a hold shorter than a wake and the cost on real cache lines are not measured. The first is where to look next, the price of hand-off being one wake a turn.
