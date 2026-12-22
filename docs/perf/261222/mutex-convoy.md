# mutex-convoy: performance report

**Date**: 2026-12-22
**Status**: Optimizing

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

## Conclusion

A debug kernel's hand-off costs about 2.5 times less, so a slow round is 3 to 5 times shorter. The convoy is untouched. What a hand-off still costs, about 50 us under the emulator, is the park, the reschedule IPI and the switch, and only a release that does not hand the mutex over would remove them (option a of the repair item, the user's to decide). Nothing was measured on hardware. A release kernel never wrote the line, so it is as it was.
