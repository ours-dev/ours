# mutex-convoy: performance report

**Date**: 2026-12-22
**Status**: Done

## Question

Threads that take one `Mutex` back to back fall into a convoy (`docs/repairs/261222/kernel-sync.md` item 1): nearly every acquire parks a thread and wakes a halted CPU, so a round of `handlelookup.bench` that takes 2 ms now and then takes hundreds. On a debug kernel a hand-off of the mutex cost about 114 us, most of it logging, and one line came from the reschedule IPI's handler. The user chose on 2026-12-22 to remove that line first and leave the convoy for a later decision.

## Method

The debug kernel (`kernel.dev.dbg_1.obi`, `bringup` product) under QEMU TCG with 4 CPUs: emulated, so none of this is a hardware number. Two images built from one tree, differing only in that line. Each boot ran:

```bash
python3 scripts/kshell_run.py --out <dir> 'handlelookup.bench all csv samples=30'
```

12 boots of each image, alternated so that both met the same load from other work on the host (load average 9 to 29).

| metric | what one sample is | samples per case and image |
|---|---|---|
| ns/lookup | a round's time over its 2000 lookups; a round over 20 ms reads above 10000 | 360 |
| slow rounds | the rounds over 20 ms in one boot | 12 |
| hand-offs | the releases of a slow round that gave the mutex to a queued thread while the first of its four threads was still in the round, from 8 alternated boots of each image with temporary counters added that are not committed | one per slow round |
| us/hand-off | that round's time over its hand-offs | one per slow round |

A slow round that read no hand-off (14 of the 414) is left out of the last two: that thread had finished before the convoy began. For the same reason a round it left early reads too few, which is the baseline's largest us/hand-off, a round that read 3.

Only the `table-` cases take the mutex. The others are controls. Raw samples: `mutex-convoy/baseline.csv`, `mutex-convoy/stage-1.csv`.

## Baseline

`mutex-convoy/baseline.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 360 | 7.50 | 8.00 | 11.5 | 17.5 | 21.0 | 9.34 | 2.79 |
| private-4t-own | ns/lookup | ns | 360 | 8.00 | 28.5 | 57.1 | 518.7 | 832.5 | 47.5 | 93.1 |
| private-4t-same | ns/lookup | ns | 360 | 8.50 | 21.2 | 49.6 | 246.0 | 489.0 | 30.4 | 44.0 |
| cap-1t | ns/lookup | ns | 360 | 26.5 | 27.5 | 28.5 | 45.3 | 210.5 | 28.6 | 12.7 |
| cap-4t-own | ns/lookup | ns | 360 | 27.0 | 34.0 | 86.7 | 546.2 | 830.5 | 61.8 | 95.3 |
| cap-4t-same | ns/lookup | ns | 360 | 27.0 | 33.5 | 90.2 | 1277 | 1737 | 82.3 | 208.0 |
| table-1t | ns/lookup | ns | 360 | 206.0 | 210.5 | 288.3 | 380.2 | 385.5 | 231.0 | 47.8 |
| table-4t-own | ns/lookup | ns | 360 | 956.5 | 1057 | 326981 | 627586 | 762136 | 79557 | 158328 |
| table-4t-same | ns/lookup | ns | 360 | 1002 | 1062 | 339443 | 663423 | 1643900 | 73793 | 184196 |
| pinned-1t | ns/lookup | ns | 360 | 87.0 | 90.5 | 120.0 | 178.3 | 241.5 | 99.2 | 18.9 |
| pinned-4t-own | ns/lookup | ns | 360 | 89.0 | 112.5 | 286.6 | 2495 | 2558 | 313.9 | 631.0 |
| pinned-4t-same | ns/lookup | ns | 360 | 429.5 | 453.2 | 804.2 | 979.4 | 14182 | 571.9 | 735.4 |
| table-4t-own | slow rounds | rounds | 12 | 1.00 | 6.50 | 20.7 | 26.5 | 27.0 | 8.00 | 8.20 |
| table-4t-same | slow rounds | rounds | 12 | 0 | 2.50 | 10.9 | 27.0 | 29.0 | 5.42 | 8.27 |
| table-4t-own | us/hand-off | us | 101 | 93.7 | 127.3 | 245.0 | 587.3 | 600.7 | 155.8 | 88.2 |
| table-4t-own | hand-offs | hand-offs | 101 | 400.0 | 4816 | 6663 | 7130 | 7942 | 4432 | 1977 |
| table-4t-same | us/hand-off | us | 109 | 93.1 | 137.6 | 233.3 | 516.1 | 10573 | 254.3 | 1000 |
| table-4t-same | hand-offs | hand-offs | 109 | 3.00 | 4298 | 6621 | 7248 | 7704 | 4027 | 2098 |

A round of the contended cases is one of two things. With no hand-off it costs about 1.06 us a lookup, which is the median; in a convoy it costs hundreds of times that, which is the p90 and everything above it. So the median says nothing about the convoy, and the p90, the mean and the count of slow rounds are what to read.

## Stages

### Stage 1: the reschedule IPI's handler logs nothing

- Commit: the one that adds this section (`docs/changes/261222/kernel-sync.md`).
- The user's decision: remove the line first. Prediction: None.

`mutex-convoy/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 360 | 7.50 | 8.00 | 9.00 | 11.0 | 12.5 | 8.34 | 0.89 |
| private-4t-own | ns/lookup | ns | 360 | 8.00 | 28.0 | 47.5 | 72.8 | 173.0 | 30.2 | 16.5 |
| private-4t-same | ns/lookup | ns | 360 | 8.00 | 36.8 | 57.6 | 1336 | 3544 | 74.5 | 266.1 |
| cap-1t | ns/lookup | ns | 360 | 26.5 | 27.5 | 29.0 | 32.4 | 40.5 | 27.7 | 1.34 |
| cap-4t-own | ns/lookup | ns | 360 | 27.0 | 36.5 | 63.1 | 294.9 | 681.5 | 49.8 | 56.3 |
| cap-4t-same | ns/lookup | ns | 360 | 27.0 | 35.0 | 64.1 | 4370 | 11994 | 237.8 | 972.8 |
| table-1t | ns/lookup | ns | 360 | 206.0 | 212.5 | 233.5 | 273.2 | 405.5 | 218.3 | 16.9 |
| table-4t-own | ns/lookup | ns | 360 | 967.0 | 1065 | 86559 | 294071 | 361784 | 24720 | 59063 |
| table-4t-same | ns/lookup | ns | 360 | 982.5 | 1080 | 64806 | 125026 | 172977 | 13951 | 31123 |
| pinned-1t | ns/lookup | ns | 360 | 87.5 | 90.5 | 93.6 | 110.9 | 172.0 | 91.3 | 5.96 |
| pinned-4t-own | ns/lookup | ns | 360 | 90.0 | 117.5 | 168.0 | 592.4 | 1458 | 138.1 | 104.1 |
| pinned-4t-same | ns/lookup | ns | 360 | 385.5 | 573.5 | 780.0 | 1131 | 1789 | 606.8 | 175.1 |
| table-4t-own | slow rounds | rounds | 12 | 0 | 6.00 | 14.5 | 23.9 | 25.0 | 7.58 | 6.73 |
| table-4t-same | slow rounds | rounds | 12 | 0 | 5.00 | 11.0 | 12.8 | 13.0 | 5.42 | 4.14 |
| table-4t-own | us/hand-off | us | 87 | 24.9 | 49.5 | 102.7 | 223.1 | 303.3 | 61.9 | 43.1 |
| table-4t-own | hand-offs | hand-offs | 87 | 169.0 | 3574 | 6435 | 7215 | 7805 | 3739 | 1977 |
| table-4t-same | us/hand-off | us | 103 | 26.0 | 54.3 | 90.0 | 279.4 | 328.3 | 60.7 | 41.3 |
| table-4t-same | hand-offs | hand-offs | 103 | 302.0 | 3889 | 6722 | 7436 | 7607 | 3793 | 2124 |

Gain over the baseline, which is also the stage before:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 8.00 | 8.00 | 1.00x (within noise) | +0.0% |
| private-4t-own | ns/lookup | ns | 28.5 | 28.0 | 1.02x (within noise) | -1.8% |
| private-4t-same | ns/lookup | ns | 21.2 | 36.8 | 0.58x (within noise) | +72.9% |
| cap-1t | ns/lookup | ns | 27.5 | 27.5 | 1.00x (within noise) | +0.0% |
| cap-4t-own | ns/lookup | ns | 34.0 | 36.5 | 0.93x (within noise) | +7.4% |
| cap-4t-same | ns/lookup | ns | 33.5 | 35.0 | 0.96x (within noise) | +4.5% |
| table-1t | ns/lookup | ns | 210.5 | 212.5 | 0.99x (within noise) | +1.0% |
| table-4t-own | ns/lookup | ns | 1057 | 1065 | 0.99x (within noise) | +0.8% |
| table-4t-same | ns/lookup | ns | 1062 | 1080 | 0.98x (within noise) | +1.7% |
| pinned-1t | ns/lookup | ns | 90.5 | 90.5 | 1.00x (within noise) | +0.0% |
| pinned-4t-own | ns/lookup | ns | 112.5 | 117.5 | 0.96x (within noise) | +4.4% |
| pinned-4t-same | ns/lookup | ns | 453.2 | 573.5 | 0.79x (within noise) | +26.5% |
| table-4t-own | slow rounds | rounds | 6.50 | 6.00 | 1.08x (within noise) | -7.7% |
| table-4t-same | slow rounds | rounds | 2.50 | 5.00 | 0.50x (within noise) | +100.0% |
| table-4t-own | us/hand-off | us | 127.3 | 49.5 | 2.57x (within noise) | -61.1% |
| table-4t-own | hand-offs | hand-offs | 4816 | 3574 | 1.35x (within noise) | -25.8% |
| table-4t-same | us/hand-off | us | 137.6 | 54.3 | 2.53x (within noise) | -60.5% |
| table-4t-same | hand-offs | hand-offs | 4298 | 3889 | 1.11x (within noise) | -9.5% |

What was expected held: a hand-off is cheaper and there are as many slow rounds as before.

- A hand-off's median falls from 127.3 to 49.5 us on a handle each and from 137.6 to 54.3 us on one handle, and its p90 from 245.0 to 102.7 and from 233.3 to 90.0. `--compare` marks the medians within noise because the slow rounds are widely spread; the minimum moves too, from about 93 to about 25 us.
- So the p90 of the contended cases falls from 327 to 87 us a lookup and from 339 to 65 us, and their means by 3.2 and 5.3 times. The median is the round with no hand-off and does not move.
- Slow rounds per boot: median 6.5 and 2.5 before, 6 and 5 after. Hand-offs in a slow round: about as many.
- The cases that take no mutex did not move beyond their spread. `private-4t-same` and `pinned-4t-same` read higher at the median; neither takes a lock or parks anyone, and why they moved is not known.

### Stage 2: a release leaves the mutex free and wakes the head waiter

- Commit: the one that adds this section (`docs/changes/261222/kernel-sync.md`).
- The user's decision: option (a) of the repair item, design in `.agents/tasks/mutex-convoy/DESIGN.md`; a woken waiter claims the first time it finds the mutex held. Prediction: None.
- Control: the same tree without this change, ten boots of each, in turns. It is not the stage 1 image: both sides here are on a newer baseline.

`mutex-convoy/stage-2-control.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 300 | 7.50 | 8.00 | 12.5 | 20.5 | 23.5 | 9.44 | 2.67 |
| private-4t-own | ns/lookup | ns | 300 | 11.5 | 38.0 | 49.0 | 62.1 | 91.5 | 35.9 | 11.7 |
| private-4t-same | ns/lookup | ns | 300 | 12.0 | 40.5 | 51.0 | 70.1 | 109.0 | 38.1 | 12.6 |
| cap-1t | ns/lookup | ns | 300 | 26.5 | 27.5 | 30.6 | 40.5 | 43.0 | 28.3 | 2.68 |
| cap-4t-own | ns/lookup | ns | 300 | 27.0 | 42.2 | 58.6 | 91.0 | 144.0 | 44.6 | 13.4 |
| cap-4t-same | ns/lookup | ns | 300 | 27.0 | 38.8 | 54.1 | 108.1 | 158.0 | 42.0 | 14.5 |
| table-1t | ns/lookup | ns | 300 | 207.0 | 223.0 | 254.0 | 286.1 | 434.5 | 228.3 | 22.7 |
| table-4t-own | ns/lookup | ns | 300 | 995.0 | 1134 | 93597 | 178948 | 240586 | 22738 | 44535 |
| table-4t-same | ns/lookup | ns | 300 | 1008 | 1181 | 102789 | 211137 | 242481 | 28827 | 48389 |
| pinned-1t | ns/lookup | ns | 300 | 88.5 | 95.0 | 121.6 | 158.0 | 240.5 | 103.1 | 17.8 |
| pinned-4t-own | ns/lookup | ns | 300 | 94.0 | 137.5 | 480.7 | 3994 | 4406 | 465.3 | 987.8 |
| pinned-4t-same | ns/lookup | ns | 300 | 349.0 | 746.0 | 937.1 | 2029 | 2136 | 822.7 | 341.4 |
| table-4t-own | slow rounds | rounds | 10 | 4.00 | 7.00 | 11.4 | 14.6 | 15.0 | 7.80 | 3.36 |
| table-4t-same | slow rounds | rounds | 10 | 6.00 | 10.0 | 13.0 | 13.0 | 13.0 | 10.2 | 2.49 |

`mutex-convoy/stage-2.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 300 | 7.50 | 8.00 | 12.5 | 23.0 | 32.5 | 9.89 | 3.66 |
| private-4t-own | ns/lookup | ns | 300 | 11.5 | 37.5 | 49.0 | 103.7 | 681.0 | 40.4 | 40.3 |
| private-4t-same | ns/lookup | ns | 300 | 11.0 | 43.0 | 62.8 | 203.3 | 873.0 | 50.7 | 62.5 |
| cap-1t | ns/lookup | ns | 300 | 26.5 | 27.5 | 30.6 | 64.5 | 82.0 | 29.1 | 5.99 |
| cap-4t-own | ns/lookup | ns | 300 | 27.5 | 44.2 | 90.5 | 395.6 | 1068 | 64.0 | 101.5 |
| cap-4t-same | ns/lookup | ns | 300 | 27.0 | 40.5 | 71.5 | 654.5 | 1378 | 65.2 | 126.2 |
| table-1t | ns/lookup | ns | 300 | 212.0 | 230.8 | 279.6 | 400.8 | 771.0 | 243.2 | 51.4 |
| table-4t-own | ns/lookup | ns | 300 | 991.0 | 1264 | 2507 | 14455 | 38964 | 2092 | 3457 |
| table-4t-same | ns/lookup | ns | 300 | 1022 | 1260 | 2271 | 9230 | 15352 | 1718 | 1618 |
| pinned-1t | ns/lookup | ns | 300 | 88.5 | 98.0 | 130.5 | 189.0 | 797.0 | 108.2 | 46.3 |
| pinned-4t-own | ns/lookup | ns | 300 | 103.5 | 149.0 | 201.5 | 628.0 | 3632 | 183.9 | 228.4 |
| pinned-4t-same | ns/lookup | ns | 300 | 352.0 | 760.8 | 875.0 | 1314 | 2217 | 759.0 | 164.2 |
| table-4t-own | slow rounds | rounds | 10 | 0 | 0 | 0.80 | 7.28 | 8.00 | 0.80 | 2.53 |
| table-4t-same | slow rounds | rounds | 10 | 0 | 0 | 0.30 | 2.73 | 3.00 | 0.30 | 0.95 |

Gain over the control, which stands for the stage before:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 8.00 | 8.00 | 1.00x (within noise) | +0.0% |
| private-4t-own | ns/lookup | ns | 38.0 | 37.5 | 1.01x (within noise) | -1.3% |
| private-4t-same | ns/lookup | ns | 40.5 | 43.0 | 0.94x (within noise) | +6.2% |
| cap-1t | ns/lookup | ns | 27.5 | 27.5 | 1.00x (within noise) | +0.0% |
| cap-4t-own | ns/lookup | ns | 42.2 | 44.2 | 0.95x (within noise) | +4.7% |
| cap-4t-same | ns/lookup | ns | 38.8 | 40.5 | 0.96x (within noise) | +4.5% |
| table-1t | ns/lookup | ns | 223.0 | 230.8 | 0.97x (within noise) | +3.5% |
| table-4t-own | ns/lookup | ns | 1134 | 1264 | 0.90x (within noise) | +11.4% |
| table-4t-same | ns/lookup | ns | 1181 | 1260 | 0.94x (within noise) | +6.6% |
| pinned-1t | ns/lookup | ns | 95.0 | 98.0 | 0.97x (within noise) | +3.2% |
| pinned-4t-own | ns/lookup | ns | 137.5 | 149.0 | 0.92x (within noise) | +8.4% |
| pinned-4t-same | ns/lookup | ns | 746.0 | 760.8 | 0.98x (within noise) | +2.0% |
| table-4t-own | slow rounds | rounds | 7.00 | 0 | - | - |
| table-4t-same | slow rounds | rounds | 10.0 | 0 | - | - |

Gain over the baseline (another base commit, so only the contended `table-` rows mean anything):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 8.00 | 8.00 | 1.00x (within noise) | +0.0% |
| private-4t-own | ns/lookup | ns | 28.5 | 37.5 | 0.76x (within noise) | +31.6% |
| private-4t-same | ns/lookup | ns | 21.2 | 43.0 | 0.49x (within noise) | +102.4% |
| cap-1t | ns/lookup | ns | 27.5 | 27.5 | 1.00x (within noise) | +0.0% |
| cap-4t-own | ns/lookup | ns | 34.0 | 44.2 | 0.77x (within noise) | +30.1% |
| cap-4t-same | ns/lookup | ns | 33.5 | 40.5 | 0.83x (within noise) | +20.9% |
| table-1t | ns/lookup | ns | 210.5 | 230.8 | 0.91x (within noise) | +9.6% |
| table-4t-own | ns/lookup | ns | 1057 | 1264 | 0.84x (within noise) | +19.5% |
| table-4t-same | ns/lookup | ns | 1062 | 1260 | 0.84x (within noise) | +18.6% |
| pinned-1t | ns/lookup | ns | 90.5 | 98.0 | 0.92x (within noise) | +8.3% |
| pinned-4t-own | ns/lookup | ns | 112.5 | 149.0 | 0.76x (within noise) | +32.4% |
| pinned-4t-same | ns/lookup | ns | 453.2 | 760.8 | 0.60x (within noise) | +67.8% |
| table-4t-own | slow rounds | rounds | 6.50 | 0 | - | - |
| table-4t-same | slow rounds | rounds | 2.50 | 0 | - | - |

- The convoy is gone. The p90 of the two contended cases falls from 94 and 103 us a lookup to 2.5 and 2.3, and nine of the ten boots had no round over 20 ms, against a median of 7 and 10 slow rounds a boot in the control, which had some in every boot.
- The median, a round that had no hand-off before, reads 11% and 7% higher, which `--compare` marks within noise. An ordinary contended round now parks and wakes a few times (4 in the one the counters saw) instead of none, and a free mutex with waiters is taken under the queue's lock.
- The cases that take no mutex did not move beyond their spread.

**Slow rounds are not wholly gone.** The repair item asked for no slow round in ten boots. A first set of ten had none (`mutex-convoy/stage-2-first.csv`), but in the ten above one boot had 11 slow rounds out of its 60 contended ones, and of 21 boots of an instrumented image three had some. Those three are `mutex-convoy/stage-2-slow-rounds.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| table-4t-own | round time | us | 31 | 21556 | 61270 | 148073 | 274874 | 293956 | 81069 | 62120 |
| table-4t-own | parks | parks | 31 | 0 | 17.0 | 37.0 | 58.7 | 59.0 | 18.6 | 15.8 |
| table-4t-own | hand-offs | hand-offs | 31 | 0 | 0 | 2.00 | 3.00 | 3.00 | 0.71 | 0.94 |
| table-4t-own | reservations | reservations | 31 | 0 | 11.0 | 22.0 | 35.2 | 37.0 | 10.5 | 9.61 |
| table-4t-own | reserved time | us | 31 | 0 | 741.0 | 15353 | 66548 | 71295 | 6527 | 15921 |
| table-4t-own | longest wake-to-run | us | 31 | 0 | 8122 | 44549 | 105580 | 125340 | 18605 | 25691 |
| table-4t-own | longest gap | us | 31 | 0 | 21558 | 55172 | 104000 | 120136 | 23267 | 25908 |
| table-4t-same | round time | us | 31 | 20101 | 55111 | 167948 | 209221 | 213637 | 78260 | 55452 |
| table-4t-same | parks | parks | 31 | 0 | 15.0 | 51.0 | 65.0 | 68.0 | 21.2 | 20.5 |
| table-4t-same | hand-offs | hand-offs | 31 | 0 | 0 | 2.00 | 4.10 | 5.00 | 0.61 | 1.09 |
| table-4t-same | reservations | reservations | 31 | 0 | 8.00 | 34.0 | 41.1 | 42.0 | 13.3 | 13.7 |
| table-4t-same | reserved time | us | 31 | 0 | 529.0 | 2682 | 43487 | 51398 | 3454 | 9996 |
| table-4t-same | longest wake-to-run | us | 31 | 0 | 3015 | 40209 | 88414 | 90446 | 17538 | 24110 |
| table-4t-same | longest gap | us | 31 | 0 | 3391 | 38051 | 88240 | 90301 | 17616 | 23841 |

- They are not the convoy: a slow round then parked a thread 115 to 7409 times and handed the mutex over about as often; these park a median of 17 and 15 times and hand over at most 5, and 9 of the 62 park nobody.
- The time is in threads that did not run: the longest wake-to-run is up to 125 ms, and the longest stretch with nothing happening to the mutex up to 120 ms. Each of the three boots ran as the host's load rose (the load average before it, then before the next: 8 to 37, 10 to 20, 20 and rising), and in the one of the ten, cases that take no mutex were 10 to 20 times their usual worst too. So the emulator's CPUs were not being run by the host. This is read from the pattern: the guest cannot see whether its CPU runs.
- The mutex can add to it. While it is reserved for a woken waiter nobody else takes it, so a waiter whose CPU does not run holds up all of them: in 3 of the 62 rounds the reservations were over a quarter of the round, up to 71 ms.

Two or three threads of one CPU taking a mutex in turn (`waitkey.bench csv rounds=11`, round-robin, three boots of each, `mutex-convoy/stage-2-turns-control.csv` and `stage-2-turns.csv`), where the release used to hand over and now wakes:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 19.0 | 21.5 | 24.3 | 40.3 | 45.4 | 22.6 | 4.67 |
| typical-k1-c100us | hand-off | us | 30 | 20.2 | 22.0 | 24.9 | 38.1 | 42.5 | 23.0 | 4.05 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 22.3 | 24.5 | 35.3 | 55.7 | 56.8 | 28.3 | 9.17 |
| typical-k1-c100us | hand-off | us | 30 | 23.4 | 26.5 | 33.4 | 51.5 | 53.6 | 28.8 | 6.58 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 21.5 | 24.5 | 0.88x (within noise) | +13.8% |
| typical-k1-c100us | hand-off | us | 22.0 | 26.5 | 0.83x (within noise) | +20.4% |
| best-k0 | h wait | ms | 1.42 | 1.42 | 1.00x (within noise) | +0.0% |
| best-k0 | h after release | ms | 0.12 | 0.12 | 1.05x (within noise) | -4.9% |
| best-k0 | threads before | threads | 0 | 0 | - | - |
| best-k4-c100us | h wait | ms | 1.42 | 1.43 | 0.99x (within noise) | +0.6% |
| best-k4-c100us | h after release | ms | 0.14 | 0.15 | 0.93x (within noise) | +7.3% |
| best-k4-c100us | threads before | threads | 0 | 0 | - | - |
| best-k4-c1ms | h wait | ms | 1.40 | 1.44 | 0.97x (within noise) | +2.9% |
| best-k4-c1ms | h after release | ms | 0.13 | 0.14 | 0.91x (within noise) | +10.2% |
| best-k4-c1ms | threads before | threads | 0 | 0 | - | - |
| best-k4-c10ms | h wait | ms | 1.41 | 1.42 | 1.00x (within noise) | +0.4% |
| best-k4-c10ms | h after release | ms | 0.13 | 0.15 | 0.84x (within noise) | +18.4% |
| best-k4-c10ms | threads before | threads | 0 | 0 | - | - |
| best-k16-c100us | h wait | ms | 1.42 | 1.44 | 0.99x (within noise) | +1.3% |
| best-k16-c100us | h after release | ms | 0.14 | 0.15 | 0.93x (within noise) | +7.0% |
| best-k16-c100us | threads before | threads | 0 | 0 | - | - |
| best-k16-c1ms | h wait | ms | 1.42 | 1.43 | 0.99x (within noise) | +1.0% |
| best-k16-c1ms | h after release | ms | 0.14 | 0.17 | 0.82x (within noise) | +21.6% |
| best-k16-c1ms | threads before | threads | 0 | 0 | - | - |
| best-k16-c10ms | h wait | ms | 1.44 | 1.44 | 1.00x (within noise) | -0.5% |
| best-k16-c10ms | h after release | ms | 0.15 | 0.15 | 0.96x (within noise) | +3.7% |
| best-k16-c10ms | threads before | threads | 0 | 0 | - | - |

A turn costs 3 and 4.5 us more at the median, and the minimum moved by as much. The order of the queue (`h wait`, `h after release`) is as it was.

## Conclusion

The convoy is gone: a release no longer gives the mutex to a thread that has yet to run, so a contended round is about 1.3 us a lookup and no longer, as a matter of course, now and then hundreds. What it costs: a few us more for each turn of two threads of one CPU, and a slightly slower ordinary contended round. What is left is slow rounds while the host does not run some CPU, seen with its load rising, which the reservation for a woken waiter can lengthen (`docs/repairs/261222/kernel-sync.md`). Nothing was measured on hardware, and the worst single wait of one thread has no benchmark.
