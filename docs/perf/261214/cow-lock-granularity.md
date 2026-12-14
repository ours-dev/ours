# cow-lock-granularity: performance report

**Date**: 2026-12-14
**Status**: Optimizing

## Question

Every node of a copy-on-write tree shares one mutex, so CPUs faulting on different clones of one origin serialize (`docs/perf/261207/cow-per-node-lock.md`). Decision 3 of `.agents/tasks/cow-per-node-lock/DESIGN.md` is what replaces it: a mutex per node, or a reader-writer lock per tree and the leaf's mutex. On 2026-12-14 the user asked for both to be built, on separate branches, and measured.

## Method

- **Machine and build**: QEMU `x86-64` (`tcg`) on a 15-core macOS host, `dbg.1` image, `lockdep_enable=false`, 4 CPUs and 8 CPUs. Not hardware numbers: vCPU scheduling, wake-up latency and `memcpy` speed are QEMU's.
- **Builds**: baseline is `17332b7d3`; the tree lock is `perf/cow-rwlock` at `46710c549`; the node lock is `perf/cow-per-node` at `eeba464d9`.
- **Command**: `SMP=<n> python3 scripts/kshell_run.py --out <out> "log verb=level level=info" "cowclone.bench csv samples=25"`, three times for each build and CPU count, the three builds taking turns.
- **Metrics**: `n = 75` rounds per case. A `single-*` case is one CPU doing the work. A `smp-*` case is the wall time of a round in which every CPU does that work, divided by the number of CPUs: perfect scaling reads `single-*` over the CPU count. `smp-private-tree-fault-64` gives each CPU a tree of its own, so it is the floor for any lock of the shared tree.
- **Raw samples**: `docs/perf/261214/cow-lock-granularity/`, one file per build and CPU count.

## Baseline

### 4 CPUs (`baseline-smp4.csv`)

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 5.00 | 10.0 | 15.0 | 38.0 | 10.4 | 4.90 |
| sparse-16m-destroy | us/op | us | 75 | 6.00 | 11.0 | 14.0 | 29.0 | 11.3 | 4.14 |
| sparse-64m-destroy | us/op | us | 75 | 6.00 | 8.00 | 13.0 | 16.0 | 8.88 | 2.72 |
| dense-256-destroy | us/op | us | 75 | 27.0 | 32.0 | 37.6 | 48.0 | 32.1 | 4.82 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 597000 | 630875 | 666575 | 687625 | 632992 | 24888 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 688000 | 805656 | 846600 | 982062 | 798317 | 56240 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 384000 | 416000 | 451200 | 551000 | 422360 | 27989 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 456750 | 1841500 | 2880150 | 3541000 | 1591480 | 964044 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 128750 | 152500 | 202850 | 215500 | 161273 | 28222 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10500 | 10750 | 12250 | 18000 | 11157 | 1066 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 12375 | 16312 | 23175 | 216500 | 19884 | 23687 |

### 8 CPUs (`baseline-smp8.csv`)

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 8.00 | 11.0 | 17.6 | 45.0 | 12.4 | 5.35 |
| sparse-16m-destroy | us/op | us | 75 | 11.0 | 14.0 | 16.0 | 26.0 | 13.9 | 2.58 |
| sparse-64m-destroy | us/op | us | 75 | 10.0 | 12.0 | 14.0 | 20.0 | 12.6 | 1.75 |
| dense-256-destroy | us/op | us | 75 | 29.0 | 33.0 | 36.0 | 44.0 | 33.1 | 2.63 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 619750 | 632750 | 658675 | 695875 | 638360 | 14247 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 691078 | 744796 | 760825 | 801609 | 739578 | 23845 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 426000 | 440000 | 452600 | 475000 | 440800 | 10227 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 1998375 | 2200625 | 2264800 | 3960750 | 2211078 | 218773 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 77125 | 94500 | 109400 | 122625 | 96278 | 9983 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10500 | 11500 | 13900 | 16500 | 12077 | 1425 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 148468 | 196437 | 213299 | 228718 | 194678 | 15569 |

The shared-tree fault does not scale: about 2,200,000 ns at 8 CPUs against 440,000 ns on one, five times worse than one CPU. At 4 CPUs it has two modes, round medians of 470,000, 1,864,000 and 2,658,000 ns, so a single run of it says little. The private read does not scale either.

## Stages

The two stages are alternatives, each built on the baseline, not one on the other.

### Stage 1: a reader-writer lock per tree, a mutex per node

- **Commit**: `46710c549` on `perf/cow-rwlock`.
- **The user's decision**: build and measure it (2026-12-14). No prediction.

#### 4 CPUs

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 4.00 | 9.00 | 14.2 | 21.0 | 9.40 | 3.93 |
| sparse-16m-destroy | us/op | us | 75 | 6.00 | 12.0 | 13.0 | 24.0 | 11.5 | 3.60 |
| sparse-64m-destroy | us/op | us | 75 | 5.00 | 11.0 | 13.0 | 24.0 | 10.2 | 3.48 |
| dense-256-destroy | us/op | us | 75 | 25.0 | 27.0 | 30.0 | 64.0 | 27.8 | 4.65 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 572750 | 613875 | 659100 | 690625 | 620272 | 32539 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 165968 | 181687 | 218350 | 228406 | 188881 | 21208 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 381000 | 418000 | 442600 | 549000 | 423827 | 28142 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 127500 | 159250 | 184800 | 199000 | 155177 | 23122 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 126750 | 145250 | 179050 | 222750 | 152030 | 23619 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10250 | 10750 | 12400 | 19250 | 11277 | 1452 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 20500 | 31500 | 49512 | 63625 | 34546 | 10092 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 10.0 | 9.00 | 1.11x (within noise) | -10.0% |
| sparse-16m-destroy | us/op | us | 11.0 | 12.0 | 0.92x (within noise) | +9.1% |
| sparse-64m-destroy | us/op | us | 8.00 | 11.0 | 0.73x (within noise) | +37.5% |
| dense-256-destroy | us/op | us | 32.0 | 27.0 | 1.19x (within noise) | -15.6% |
| single-clone-private-read-256 | ns/256pages | ns | 630875 | 613875 | 1.03x (within noise) | -2.7% |
| smp-clone-private-read-256 | ns/256pages | ns | 805656 | 181687 | 4.43x | -77.4% |
| single-clone-shared-fault-64 | ns/64pages | ns | 416000 | 418000 | 1.00x (within noise) | +0.5% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 1841500 | 159250 | 11.56x | -91.4% |
| smp-private-tree-fault-64 | ns/64pages | ns | 152500 | 145250 | 1.05x (within noise) | -4.8% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 10750 | 1.00x (within noise) | +0.0% |
| smp-clone-lifecycle | ns/pair | ns | 16312 | 31500 | 0.52x (within noise) | +93.1% |

#### 8 CPUs

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 7.00 | 11.0 | 19.0 | 66.0 | 13.5 | 9.28 |
| sparse-16m-destroy | us/op | us | 75 | 12.0 | 13.0 | 16.6 | 25.0 | 14.2 | 2.79 |
| sparse-64m-destroy | us/op | us | 75 | 10.0 | 13.0 | 15.0 | 18.0 | 13.0 | 1.48 |
| dense-256-destroy | us/op | us | 75 | 28.0 | 31.0 | 35.0 | 105.0 | 32.4 | 8.89 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 601625 | 623625 | 634650 | 703000 | 624467 | 14176 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 83078 | 88109 | 110184 | 116484 | 94729 | 10819 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 436000 | 447000 | 458600 | 472000 | 448307 | 6744 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 80625 | 94125 | 116875 | 131875 | 98038 | 13519 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 74875 | 89375 | 112025 | 118875 | 92507 | 11085 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10250 | 10750 | 11750 | 12750 | 10900 | 551.4 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 29531 | 45500 | 58431 | 63437 | 45691 | 8291 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 11.0 | 11.0 | 1.00x (within noise) | +0.0% |
| sparse-16m-destroy | us/op | us | 14.0 | 13.0 | 1.08x (within noise) | -7.1% |
| sparse-64m-destroy | us/op | us | 12.0 | 13.0 | 0.92x (within noise) | +8.3% |
| dense-256-destroy | us/op | us | 33.0 | 31.0 | 1.06x (within noise) | -6.1% |
| single-clone-private-read-256 | ns/256pages | ns | 632750 | 623625 | 1.01x (within noise) | -1.4% |
| smp-clone-private-read-256 | ns/256pages | ns | 744796 | 88109 | 8.45x | -88.2% |
| single-clone-shared-fault-64 | ns/64pages | ns | 440000 | 447000 | 0.98x (within noise) | +1.6% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 2200625 | 94125 | 23.38x | -95.7% |
| smp-private-tree-fault-64 | ns/64pages | ns | 94500 | 89375 | 1.06x (within noise) | -5.4% |
| single-clone-lifecycle | ns/pair | ns | 11500 | 10750 | 1.07x (within noise) | -6.5% |
| smp-clone-lifecycle | ns/pair | ns | 196437 | 45500 | 4.32x | -76.8% |

The shared-tree fault is at the floor at both CPU counts (159,250 against 145,250 ns at 4, 94,125 against 89,375 ns at 8), with no second mode. `smp-clone-lifecycle` at 4 CPUs is about twice the baseline's: clone and destroy take the tree exclusively, against readers.

### Stage 2: a mutex per node

- **Commit**: `eeba464d9` on `perf/cow-per-node`.
- **The user's decision**: build and measure it (2026-12-14). No prediction.

#### 4 CPUs

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 8.00 | 11.0 | 17.0 | 24.0 | 11.7 | 3.43 |
| sparse-16m-destroy | us/op | us | 75 | 7.00 | 16.0 | 21.0 | 30.0 | 15.9 | 4.57 |
| sparse-64m-destroy | us/op | us | 75 | 7.00 | 13.0 | 17.6 | 26.0 | 12.7 | 4.14 |
| dense-256-destroy | us/op | us | 75 | 34.0 | 43.0 | 46.6 | 50.0 | 41.5 | 4.77 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 576875 | 616250 | 663375 | 669625 | 622687 | 30600 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 170937 | 205937 | 242981 | 246156 | 209126 | 26972 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 424000 | 452000 | 471000 | 501000 | 455387 | 11608 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 263000 | 278000 | 296850 | 2616500 | 339743 | 351612 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 133250 | 139250 | 157500 | 272000 | 148527 | 23869 |
| single-clone-lifecycle | ns/pair | ns | 75 | 11750 | 12250 | 13400 | 14500 | 12420 | 593.0 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 11937 | 13250 | 14162 | 18062 | 13424 | 987.6 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 10.0 | 11.0 | 0.91x (within noise) | +10.0% |
| sparse-16m-destroy | us/op | us | 11.0 | 16.0 | 0.69x (within noise) | +45.5% |
| sparse-64m-destroy | us/op | us | 8.00 | 13.0 | 0.62x (within noise) | +62.5% |
| dense-256-destroy | us/op | us | 32.0 | 43.0 | 0.74x | +34.4% |
| single-clone-private-read-256 | ns/256pages | ns | 630875 | 616250 | 1.02x (within noise) | -2.3% |
| smp-clone-private-read-256 | ns/256pages | ns | 805656 | 205937 | 3.91x | -74.4% |
| single-clone-shared-fault-64 | ns/64pages | ns | 416000 | 452000 | 0.92x | +8.7% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 1841500 | 278000 | 6.62x | -84.9% |
| smp-private-tree-fault-64 | ns/64pages | ns | 152500 | 139250 | 1.10x (within noise) | -8.7% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 12250 | 0.88x (within noise) | +14.0% |
| smp-clone-lifecycle | ns/pair | ns | 16312 | 13250 | 1.23x (within noise) | -18.8% |

#### 8 CPUs

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 6.00 | 10.0 | 16.6 | 65.0 | 11.1 | 7.28 |
| sparse-16m-destroy | us/op | us | 75 | 9.00 | 15.0 | 19.0 | 30.0 | 14.9 | 4.07 |
| sparse-64m-destroy | us/op | us | 75 | 9.00 | 14.0 | 17.6 | 20.0 | 14.0 | 2.60 |
| dense-256-destroy | us/op | us | 75 | 38.0 | 44.0 | 50.0 | 63.0 | 44.4 | 4.84 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 613250 | 635250 | 649675 | 696750 | 636750 | 12045 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 84062 | 109796 | 117446 | 121203 | 104111 | 12275 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 472000 | 480000 | 497800 | 516000 | 484040 | 9907 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 2619250 | 4203625 | 4880575 | 9634125 | 4252397 | 931179 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 75500 | 98750 | 115750 | 129000 | 100715 | 11589 |
| single-clone-lifecycle | ns/pair | ns | 75 | 11750 | 12250 | 13500 | 14250 | 12477 | 675.6 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 46281 | 66125 | 73700 | 79718 | 66391 | 6042 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 11.0 | 10.0 | 1.10x (within noise) | -9.1% |
| sparse-16m-destroy | us/op | us | 14.0 | 15.0 | 0.93x (within noise) | +7.1% |
| sparse-64m-destroy | us/op | us | 12.0 | 14.0 | 0.86x (within noise) | +16.7% |
| dense-256-destroy | us/op | us | 33.0 | 44.0 | 0.75x | +33.3% |
| single-clone-private-read-256 | ns/256pages | ns | 632750 | 635250 | 1.00x (within noise) | +0.4% |
| smp-clone-private-read-256 | ns/256pages | ns | 744796 | 109796 | 6.78x | -85.3% |
| single-clone-shared-fault-64 | ns/64pages | ns | 440000 | 480000 | 0.92x | +9.1% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 2200625 | 4203625 | 0.52x | +91.0% |
| smp-private-tree-fault-64 | ns/64pages | ns | 94500 | 98750 | 0.96x (within noise) | +4.5% |
| single-clone-lifecycle | ns/pair | ns | 11500 | 12250 | 0.94x (within noise) | +6.5% |
| smp-clone-lifecycle | ns/pair | ns | 196437 | 66125 | 2.97x | -66.3% |

At 4 CPUs the shared-tree fault is 278,000 ns, twice the floor. At 8 it is 4,200,000 ns, about twice as slow as the baseline and 45 times the tree lock's. A fault takes the hidden node's mutex twice, once to find the page and once to copy it. The likely cause, read from `Mutex::acquire_slowpath()` and not measured: once one waiter has parked, later ones park without spinning and the release hands the mutex to a sleeping thread, so each turn waits for a wake-up.

The estimate of 2026-12-13, that a node lock held for the copy only would not bind at 4 CPUs, was wrong: it counted the time the lock is held and not what a waiter pays to get it.

## Conclusion

On these samples the reader-writer lock per tree is the better of the two: it reaches the floor at 4 and 8 CPUs, costs one CPU nothing (418,000 against 416,000 ns for `single-clone-shared-fault-64`, where the node lock costs 452,000), and `dense-256-destroy` is not slower (the node lock's is about a third slower). The node lock does better at `smp-clone-lifecycle` at 4 CPUs and worse at 8.

Not done: a run on hardware; a count of parks and hand-offs, which would confirm the cause given for stage 2; a change to the mutex's hand-off; a stress test that makes two clones of one origin fault and die at once on purpose. The tree lock has no priority inheritance, and lockdep does not see its shared hold.
