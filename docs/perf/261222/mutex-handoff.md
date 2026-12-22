# mutex-handoff: performance report

**Date**: 2026-12-22
**Status**: Done

## Question

What a hand-off of a contended `Mutex` costs beyond the critical section, when the threads that take it in turn share a CPU. Item 1 of `docs/repairs/261222/kernel-sync.md` said 150 us of it was a spin that could not succeed, found in `waitkey.bench` while its tail was looked at (`docs/perf/261218/wait-queue-key.md`). The user chose to fix it on 2026-12-22.

## Method

- **Machine and build**: QEMU `tcg` on the development Mac, `SMP=4`, the dbg image, with round-robin and with Fair. The host's load changes from boot to boot, so every boot of one build ran beside one of the other.
- **Command**: `waitkey.bench csv rounds=11`, the first round a warm-up. Ten rounds a boot, 500 hand-offs a thread in a round. Three boots of each build under Fair (`n` = 30), nine under round-robin (`n` = 90): three at first, and six more, with the order of the two builds changed every time, because the first three had `h after release` of `best-k4-c1ms` 22 us up.
- **Metric**: `hand-off` is the time of a round over the number of hand-offs in it, less the section. In each section the holder gives up the CPU once, so that somebody asks while it holds the `Mutex`. A time made by the scheduler's decisions and a spin measured by the clock, so it needs no hardware for the cases on one CPU.
- **Cases**: `k` threads wait ahead of the one that asks, `c` is the section. `typical-`: every thread on one CPU. `own-`: each on a CPU of its own. `free-`: allowed on every CPU. The last two are where the spin is worth something, and are here to see that it is still made. They were added for this measurement and are not in the tree: what a cache line costs between CPUs under `tcg` says nothing about hardware, so they compare the two builds and are not figures.
- **Raw samples**: `mutex-handoff/baseline-rr.csv`, `baseline-fair.csv`, `stage-1-rr.csv` and `stage-1-fair.csv`, every case of the bench but `key-cost`, which takes no `Mutex`. The tables here leave out rows as each says.

## Baseline

`c13b82591`, round-robin, the `hand-off` rows of `baseline-rr.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 90 | 168.9 | 170.4 | 174.9 | 189.2 | 190.1 | 171.7 | 3.74 |
| typical-k1-c100us | hand-off | us | 90 | 19.0 | 21.0 | 23.4 | 31.1 | 31.3 | 21.6 | 2.03 |
| own-k0-c10us | hand-off | us | 90 | 4.47 | 11.4 | 22.4 | 29.1 | 29.4 | 13.4 | 5.57 |
| own-k0-c100us | hand-off | us | 90 | 15.4 | 20.1 | 34.1 | 71.7 | 73.7 | 24.0 | 10.2 |
| own-k1-c10us | hand-off | us | 90 | 24.8 | 32.3 | 41.0 | 54.2 | 54.5 | 34.1 | 5.86 |
| own-k1-c100us | hand-off | us | 90 | 28.3 | 33.2 | 44.4 | 78.4 | 82.6 | 36.5 | 8.93 |
| free-k0-c10us | hand-off | us | 90 | 4.66 | 10.6 | 19.8 | 30.3 | 32.6 | 12.6 | 5.46 |
| free-k0-c100us | hand-off | us | 90 | 16.4 | 21.3 | 45.6 | 80.6 | 82.3 | 26.7 | 12.9 |
| free-k1-c10us | hand-off | us | 90 | 26.8 | 31.9 | 44.6 | 51.5 | 52.2 | 34.6 | 6.35 |
| free-k1-c100us | hand-off | us | 90 | 29.2 | 33.3 | 44.2 | 53.1 | 57.9 | 36.0 | 6.41 |

Fair, `baseline-fair.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 98.7 | 110.4 | 125.6 | 131.5 | 131.8 | 112.3 | 8.63 |
| typical-k1-c100us | hand-off | us | 30 | 80.6 | 85.2 | 92.0 | 106.3 | 109.6 | 86.5 | 5.79 |
| own-k0-c10us | hand-off | us | 30 | 5.54 | 13.1 | 25.4 | 42.5 | 43.4 | 16.8 | 8.82 |
| own-k0-c100us | hand-off | us | 30 | 18.0 | 23.5 | 56.2 | 118.4 | 131.4 | 35.0 | 24.3 |
| own-k1-c10us | hand-off | us | 30 | 29.6 | 39.1 | 58.1 | 77.7 | 83.8 | 43.8 | 11.7 |
| own-k1-c100us | hand-off | us | 30 | 34.1 | 39.4 | 57.1 | 63.6 | 64.1 | 43.4 | 9.19 |
| free-k0-c10us | hand-off | us | 30 | 9.06 | 12.9 | 24.4 | 31.5 | 31.8 | 15.6 | 6.38 |
| free-k0-c100us | hand-off | us | 30 | 18.1 | 25.9 | 63.2 | 72.7 | 73.8 | 33.0 | 16.8 |
| free-k1-c10us | hand-off | us | 30 | 29.1 | 35.8 | 60.2 | 90.9 | 101.6 | 42.2 | 15.9 |
| free-k1-c100us | hand-off | us | 30 | 30.6 | 38.3 | 64.9 | 90.8 | 93.7 | 44.3 | 15.6 |

**What it says.** `typical-k0-c100us` has a hand-off of 171 us under round-robin where `typical-k1-c100us`, a thread more, has 21. The difference is the 150 us of `Mutex::SPIN_MAX_DURATION`. With two threads the new owner was the last in the queue, so `Contended` is clear, and the thread that asks next has only the owner's CPU to tell it not to spin, which the hand-off did not write. With three, somebody is still queued, `Contended` is set and nobody spins. Under Fair the two are 110 and 85: which thread runs after a release varies there, so the spin is in a part of the hand-offs, with three threads too. One spin has preemption off, so nothing else runs on that CPU either.

## Stages

### Stage 1: the release records the CPU the new owner was put on

- **Commit**: `35b5f4f31` (`docs/changes/261222/kernel-sync.md`).
- **Decision and prediction**: the user chose this item on 2026-12-22. No prediction: the user has paused them. The repair item expected about 24 us, from a scratch build that recorded the releaser's CPU, and asked for less than 50.
- **Samples**: `stage-1-rr.csv` and `stage-1-fair.csv`.

Round-robin, the `hand-off` rows:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 90 | 18.6 | 21.2 | 23.8 | 44.6 | 46.5 | 22.1 | 3.98 |
| typical-k1-c100us | hand-off | us | 90 | 19.5 | 21.5 | 23.8 | 39.2 | 40.5 | 22.3 | 3.19 |
| own-k0-c10us | hand-off | us | 90 | 4.23 | 10.8 | 21.9 | 27.1 | 27.4 | 12.6 | 5.23 |
| own-k0-c100us | hand-off | us | 90 | 15.0 | 19.8 | 35.7 | 62.2 | 65.3 | 24.0 | 10.1 |
| own-k1-c10us | hand-off | us | 90 | 26.9 | 33.4 | 45.8 | 55.7 | 56.1 | 35.8 | 6.61 |
| own-k1-c100us | hand-off | us | 90 | 30.6 | 34.6 | 52.2 | 63.7 | 86.0 | 38.3 | 9.17 |
| free-k0-c10us | hand-off | us | 90 | 4.39 | 10.4 | 21.5 | 30.5 | 30.7 | 12.5 | 5.65 |
| free-k0-c100us | hand-off | us | 90 | 15.7 | 21.6 | 39.2 | 79.4 | 81.2 | 25.9 | 11.7 |
| free-k1-c10us | hand-off | us | 90 | 25.6 | 32.7 | 46.5 | 53.7 | 59.5 | 35.2 | 6.89 |
| free-k1-c100us | hand-off | us | 90 | 27.7 | 35.3 | 49.5 | 59.7 | 62.7 | 38.0 | 7.61 |

Fair:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 19.4 | 20.9 | 27.2 | 41.2 | 45.5 | 22.9 | 5.22 |
| typical-k1-c100us | hand-off | us | 30 | 26.6 | 29.0 | 42.6 | 49.6 | 51.0 | 31.8 | 6.71 |
| own-k0-c10us | hand-off | us | 30 | 6.34 | 13.3 | 32.1 | 63.0 | 73.1 | 18.2 | 13.3 |
| own-k0-c100us | hand-off | us | 30 | 18.8 | 23.3 | 54.5 | 82.4 | 87.9 | 32.6 | 17.9 |
| own-k1-c10us | hand-off | us | 30 | 31.6 | 36.9 | 54.2 | 65.0 | 67.2 | 41.1 | 9.68 |
| own-k1-c100us | hand-off | us | 30 | 32.7 | 38.1 | 57.4 | 124.1 | 148.1 | 45.1 | 21.3 |
| free-k0-c10us | hand-off | us | 30 | 10.6 | 14.3 | 35.0 | 52.3 | 57.9 | 19.8 | 11.3 |
| free-k0-c100us | hand-off | us | 30 | 17.9 | 25.0 | 79.9 | 116.3 | 129.5 | 37.6 | 26.2 |
| free-k1-c10us | hand-off | us | 30 | 28.2 | 36.6 | 56.4 | 88.3 | 96.5 | 42.3 | 14.3 |
| free-k1-c100us | hand-off | us | 30 | 30.8 | 39.0 | 56.5 | 102.3 | 110.5 | 44.2 | 16.5 |

**Gain over the baseline** (`perf_stats.py --compare`), round-robin:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 170.4 | 21.2 | 8.04x | -87.6% |
| typical-k1-c100us | hand-off | us | 21.0 | 21.5 | 0.98x (within noise) | +2.4% |
| own-k0-c10us | hand-off | us | 11.4 | 10.8 | 1.06x (within noise) | -5.4% |
| own-k0-c100us | hand-off | us | 20.1 | 19.8 | 1.02x (within noise) | -1.6% |
| own-k1-c10us | hand-off | us | 32.3 | 33.4 | 0.97x (within noise) | +3.5% |
| own-k1-c100us | hand-off | us | 33.2 | 34.6 | 0.96x (within noise) | +4.1% |
| free-k0-c10us | hand-off | us | 10.6 | 10.4 | 1.02x (within noise) | -2.0% |
| free-k0-c100us | hand-off | us | 21.3 | 21.6 | 0.99x (within noise) | +1.4% |
| free-k1-c10us | hand-off | us | 31.9 | 32.7 | 0.97x (within noise) | +2.6% |
| free-k1-c100us | hand-off | us | 33.3 | 35.3 | 0.94x (within noise) | +6.2% |
| best-k0 | h after release | ms | 0.045 | 0.048 | 0.94x (within noise) | +6.7% |
| best-k4-c100us | h after release | ms | 0.047 | 0.052 | 0.90x (within noise) | +10.6% |
| best-k4-c1ms | h after release | ms | 0.0455 | 0.0475 | 0.96x (within noise) | +4.4% |
| best-k4-c10ms | h after release | ms | 0.0435 | 0.0525 | 0.83x (within noise) | +20.7% |
| best-k16-c100us | h after release | ms | 0.0645 | 0.0675 | 0.96x (within noise) | +4.7% |
| best-k16-c1ms | h after release | ms | 0.068 | 0.0695 | 0.98x (within noise) | +2.2% |
| best-k16-c10ms | h after release | ms | 0.065 | 0.07 | 0.93x (within noise) | +7.7% |
| worst-k16-c100us | light after release | ms | 2.03 | 2.05 | 0.99x (within noise) | +1.1% |
| worst-k16-c10ms | light after release | ms | 160.7 | 160.8 | 1.00x (within noise) | +0.1% |

Fair:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 110.4 | 20.9 | 5.27x | -81.0% |
| typical-k1-c100us | hand-off | us | 85.2 | 29.0 | 2.94x | -65.9% |
| own-k0-c10us | hand-off | us | 13.1 | 13.3 | 0.98x (within noise) | +1.9% |
| own-k0-c100us | hand-off | us | 23.5 | 23.3 | 1.01x (within noise) | -0.8% |
| own-k1-c10us | hand-off | us | 39.1 | 36.9 | 1.06x (within noise) | -5.8% |
| own-k1-c100us | hand-off | us | 39.4 | 38.1 | 1.03x (within noise) | -3.3% |
| free-k0-c10us | hand-off | us | 12.9 | 14.3 | 0.90x (within noise) | +10.7% |
| free-k0-c100us | hand-off | us | 25.9 | 25.0 | 1.04x (within noise) | -3.5% |
| free-k1-c10us | hand-off | us | 35.8 | 36.6 | 0.98x (within noise) | +2.1% |
| free-k1-c100us | hand-off | us | 38.3 | 39.0 | 0.98x (within noise) | +1.9% |
| best-k0 | h after release | ms | 0.096 | 0.11 | 0.88x (within noise) | +13.0% |
| best-k4-c100us | h after release | ms | 0.15 | 0.15 | 1.00x (within noise) | +0.0% |
| best-k4-c1ms | h after release | ms | 0.15 | 0.19 | 0.79x (within noise) | +26.9% |
| best-k4-c10ms | h after release | ms | 0.19 | 0.15 | 1.25x (within noise) | -20.2% |
| best-k16-c100us | h after release | ms | 0.21 | 0.21 | 1.00x (within noise) | +0.5% |
| best-k16-c1ms | h after release | ms | 0.78 | 1.16 | 0.67x (within noise) | +48.3% |
| best-k16-c10ms | h after release | ms | 0.22 | 0.26 | 0.85x (within noise) | +17.0% |
| worst-k16-c100us | light after release | ms | 2.46 | 2.50 | 0.99x (within noise) | +1.2% |
| worst-k16-c10ms | light after release | ms | 161.0 | 161.2 | 1.00x (within noise) | +0.2% |

**What it says.**

- **The spin is gone where it could not succeed**: 171 to 21 us under round-robin, 110 to 21 and 85 to 29 under Fair.
- **It is still made between CPUs.** No `own-` or `free-` row moves by more than its spread.
- **The rest of the bench does not move** beyond its spread. Under round-robin all seven `best-` medians are 1 to 9 us up, which is less than one boot differs from the next and is not explained. The 22 us of `best-k4-c1ms` in the first three boots did not come back in the six after them (48 us before and 46 after).

## Conclusion

A hand-off on one CPU costs 21 us, 8 times less than it did under round-robin and 5 times less under Fair, and it is now the same with a queue behind the new owner or without. What is left is a wake, two switches and a yield under `tcg`; this bench does not split it.

Not measured: hardware, where the length of the spin itself should be looked at, since 150 us was chosen and not measured; and a new owner that another CPU steals before it runs, for which the recorded CPU is wrong until the next hand-off.
