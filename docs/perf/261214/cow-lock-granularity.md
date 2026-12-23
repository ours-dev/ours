# cow-lock-granularity: performance report

**Date**: 2026-12-14
**Status**: Done

## Question

Every node of a copy-on-write tree shares one mutex, so CPUs faulting on different clones of one origin serialize (`docs/perf/261207/cow-per-node-lock.md`). Decision 3 of `.agents/tasks/archive/2612/cow-per-node-lock/DESIGN.md` is what replaces it: a mutex per node, or a reader-writer lock per tree and the leaf's mutex. On 2026-12-14 the user asked for both to be built, on separate branches, and measured.

## Method

- **Machine and build**: QEMU `x86-64` (`tcg`) on a 15-core macOS host, `dbg.1` image, `lockdep_enable=false`, 4 CPUs and 8 CPUs. Not hardware numbers: vCPU scheduling, wake-up latency and `memcpy` speed are QEMU's.
- **Builds**: baseline is `17332b7d3`; the tree lock is `perf/cow-rwlock` at `46710c549`; the node lock is `perf/cow-per-node` at `eeba464d9`.
- **Command**: `SMP=<n> python3 scripts/kshell_run.py --out <out> "log verb=level level=info" "cowclone.bench csv samples=25"`, three times for each build and CPU count, the three builds taking turns.
- **Metrics**: `n = 75` rounds per case. A `single-*` case is one CPU doing the work. A `smp-*` case is the wall time of a round in which every CPU does that work, divided by the number of CPUs: perfect scaling reads `single-*` over the CPU count. `smp-private-tree-fault-64` gives each CPU a tree of its own, so it is the floor for any lock of the shared tree.
- **Raw samples**: `docs/perf/261214/cow-lock-granularity/`, one file per build and CPU count.

### Mixed load

Added on 2026-12-14, after the user asked whether the weak side of each design had been measured. The runs above have every CPU doing the same thing.

- **Command**: `SMP=<n> python3 scripts/kshell_run.py --out <out> "log verb=level level=info" "cowclone.bench csv mixed samples=2"`, three runs for each build and CPU count, the builds taking turns (`docs/changes/261214/benches-mm.md`).
- **Cases**: one CPU clones and destroys a branch without a pause; every other CPU times each of its faults. `private` is a write fault on a page the clone already copied, `shared` a read fault on a page in the hidden node. A fault maps up to 16 pages around it. In `churn-same` the branch is in the faulting CPUs' tree; in `churn-other`, the control, in another tree.
- **Samples**: `ns/fault` has 1152 a case at 4 CPUs and 2688 at 8; `ns/pair` is one clone and destroy, the first 256 of each round.
- **Builds**: baseline `6a50ef338`, tree lock `602d9306f`, node lock `94052f71b`, each the build above plus the bench.
- **Raw samples**: `mixed-<build>-smp<n>.csv`.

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

### Mixed load, 4 CPUs (`mixed-baseline-smp4.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 1152 | 4000 | 8000 | 17000 | 29490 | 44000 | 9827 | 5140 |
| mixed-private-fault-churn-other | ns/pair | ns | 81 | 67000 | 68000 | 70000 | 118200 | 119000 | 69481 | 8444 |
| mixed-private-fault-churn-same | ns/fault | ns | 1152 | 4000 | 93000 | 134000 | 164000 | 252000 | 78701 | 47369 |
| mixed-private-fault-churn-same | ns/pair | ns | 106 | 68000 | 113000 | 1005500 | 1142000 | 1147000 | 346028 | 389949 |
| mixed-shared-fault-churn-other | ns/fault | ns | 1152 | 4000 | 9000 | 18000 | 32000 | 77000 | 11061 | 5673 |
| mixed-shared-fault-churn-other | ns/pair | ns | 86 | 67000 | 68000 | 70500 | 103900 | 126000 | 69953 | 7702 |
| mixed-shared-fault-churn-same | ns/fault | ns | 1152 | 4000 | 107000 | 147000 | 169000 | 271000 | 98501 | 42907 |
| mixed-shared-fault-churn-same | ns/pair | ns | 98 | 68000 | 123500 | 1071400 | 1145210 | 1152000 | 452694 | 444262 |

### Mixed load, 8 CPUs (`mixed-baseline-smp8.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 2688 | 2000 | 178000 | 192000 | 296780 | 505000 | 175159 | 38906 |
| mixed-private-fault-churn-other | ns/pair | ns | 1089 | 63000 | 69000 | 76000 | 104000 | 132000 | 70932 | 6473 |
| mixed-private-fault-churn-same | ns/fault | ns | 2688 | 8000 | 212000 | 257000 | 300000 | 590000 | 217641 | 33302 |
| mixed-private-fault-churn-same | ns/pair | ns | 65 | 69000 | 1811000 | 2059200 | 2398720 | 2432000 | 1465892 | 787418 |
| mixed-shared-fault-churn-other | ns/fault | ns | 2688 | 6000 | 186000 | 197000 | 272130 | 431000 | 182820 | 31066 |
| mixed-shared-fault-churn-other | ns/pair | ns | 1131 | 65000 | 69000 | 75000 | 99800 | 197000 | 70838 | 7319 |
| mixed-shared-fault-churn-same | ns/fault | ns | 2688 | 5000 | 228000 | 266000 | 310260 | 549000 | 231631 | 32303 |
| mixed-shared-fault-churn-same | ns/pair | ns | 69 | 70000 | 1963000 | 2173000 | 2368120 | 2447000 | 1472565 | 872825 |

A writer in the same tree takes the median fault from 8,000 to 93,000 ns at 4 CPUs. At 8 CPUs the faults already queue for the tree mutex among themselves (178,000 ns in the control), and it is the writer that waits: 1,800,000 ns a pair against 69,000 in another tree.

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

#### Mixed load, 4 CPUs

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 1152 | 0 | 5000 | 6000 | 22430 | 88000 | 5562 | 4293 |
| mixed-private-fault-churn-other | ns/pair | ns | 51 | 63000 | 75000 | 90000 | 154500 | 155000 | 77549 | 18799 |
| mixed-private-fault-churn-same | ns/fault | ns | 1152 | 2000 | 6000 | 336300 | 9612000 | 31292000 | 465557 | 2263832 |
| mixed-private-fault-churn-same | ns/pair | ns | 1216 | 66000 | 94000 | 110000 | 251600 | 608000 | 100404 | 32411 |
| mixed-shared-fault-churn-other | ns/fault | ns | 1152 | 3000 | 5000 | 6000 | 7490 | 19000 | 4951 | 1038 |
| mixed-shared-fault-churn-other | ns/pair | ns | 49 | 63000 | 64000 | 70200 | 111280 | 142000 | 66469 | 11507 |
| mixed-shared-fault-churn-same | ns/fault | ns | 1152 | 2000 | 7000 | 114700 | 5820450 | 14060000 | 247906 | 1188446 |
| mixed-shared-fault-churn-same | ns/pair | ns | 1129 | 66000 | 95000 | 116000 | 338800 | 751000 | 105415 | 52190 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 8000 | 5000 | 1.60x (within noise) | -37.5% |
| mixed-private-fault-churn-other | ns/pair | ns | 68000 | 75000 | 0.91x (within noise) | +10.3% |
| mixed-private-fault-churn-same | ns/fault | ns | 93000 | 6000 | 15.50x (within noise) | -93.5% |
| mixed-private-fault-churn-same | ns/pair | ns | 113000 | 94000 | 1.20x (within noise) | -16.8% |
| mixed-shared-fault-churn-other | ns/fault | ns | 9000 | 5000 | 1.80x (within noise) | -44.4% |
| mixed-shared-fault-churn-other | ns/pair | ns | 68000 | 64000 | 1.06x (within noise) | -5.9% |
| mixed-shared-fault-churn-same | ns/fault | ns | 107000 | 7000 | 15.29x (within noise) | -93.5% |
| mixed-shared-fault-churn-same | ns/pair | ns | 123500 | 95000 | 1.30x (within noise) | -23.1% |

#### Mixed load, 8 CPUs

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 2688 | 0 | 5000 | 7000 | 23000 | 99000 | 6175 | 4064 |
| mixed-private-fault-churn-other | ns/pair | ns | 68 | 55000 | 66000 | 110300 | 152660 | 154000 | 73941 | 20440 |
| mixed-private-fault-churn-same | ns/fault | ns | 2688 | 1000 | 7000 | 129000 | 486000 | 1985000 | 45204 | 114323 |
| mixed-private-fault-churn-same | ns/pair | ns | 175 | 54000 | 145000 | 450800 | 1592160 | 1999000 | 226789 | 268223 |
| mixed-shared-fault-churn-other | ns/fault | ns | 2688 | 0 | 6000 | 7000 | 24000 | 53000 | 6251 | 3653 |
| mixed-shared-fault-churn-other | ns/pair | ns | 69 | 63000 | 67000 | 88800 | 129320 | 130000 | 74493 | 15619 |
| mixed-shared-fault-churn-same | ns/fault | ns | 2688 | 1000 | 8000 | 171000 | 584300 | 1792000 | 54566 | 129365 |
| mixed-shared-fault-churn-same | ns/pair | ns | 141 | 68000 | 187000 | 584000 | 1681200 | 2023000 | 293943 | 317734 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 178000 | 5000 | 35.60x | -97.2% |
| mixed-private-fault-churn-other | ns/pair | ns | 69000 | 66000 | 1.05x (within noise) | -4.3% |
| mixed-private-fault-churn-same | ns/fault | ns | 212000 | 7000 | 30.29x | -96.7% |
| mixed-private-fault-churn-same | ns/pair | ns | 1811000 | 145000 | 12.49x | -92.0% |
| mixed-shared-fault-churn-other | ns/fault | ns | 186000 | 6000 | 31.00x | -96.8% |
| mixed-shared-fault-churn-other | ns/pair | ns | 69000 | 67000 | 1.03x (within noise) | -2.9% |
| mixed-shared-fault-churn-same | ns/fault | ns | 228000 | 8000 | 28.50x | -96.5% |
| mixed-shared-fault-churn-same | ns/pair | ns | 1963000 | 187000 | 10.50x | -90.5% |

The median fault does not notice the writer (5,000 to 7,000 ns). The tail does: at 4 CPUs p99 is 9,612,000 ns on private pages and 5,820,450 ns on shared ones, with a worst fault of 31 ms, where the control has 22,430 and 7,490. At 8 CPUs it is 486,000 and 584,300 ns against 23,000 and 24,000; why 8 CPUs starve less was not investigated.

The cause is `sync::RwLock`, not the tree lock design. A writer's `release()` wakes the waiting readers without giving them the lock, so its next `acquire()` can take it before they run, and they park again. A probe that counts parks (`probe-reader-parks.patch`, not committed to any branch) saw readers wait like this:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| reader-wait-over-3ms | us | us | 51 | 3009 | 5462 | 14417 | 20470 | 24630 | 7576 | 4688 |
| reader-wait-over-3ms | parks | parks | 51 | 59.0 | 107.0 | 291.0 | 417.5 | 501.0 | 152.5 | 95.6 |

The address space lock is the same type, so this is filed as `docs/repairs/261214/kernel-sync.md`.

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

#### Mixed load, 4 CPUs

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 1152 | 3000 | 5000 | 6000 | 8000 | 24000 | 4919 | 1294 |
| mixed-private-fault-churn-other | ns/pair | ns | 45 | 71000 | 72000 | 78200 | 134720 | 162000 | 75911 | 14278 |
| mixed-private-fault-churn-same | ns/fault | ns | 1152 | 2000 | 5000 | 6000 | 15980 | 47000 | 5143 | 2689 |
| mixed-private-fault-churn-same | ns/pair | ns | 47 | 71000 | 73000 | 83800 | 115860 | 120000 | 76128 | 9541 |
| mixed-shared-fault-churn-other | ns/fault | ns | 1152 | 4000 | 14000 | 21000 | 92450 | 254000 | 15732 | 14140 |
| mixed-shared-fault-churn-other | ns/pair | ns | 100 | 68000 | 72000 | 89200 | 176200 | 196000 | 78870 | 22653 |
| mixed-shared-fault-churn-same | ns/fault | ns | 1152 | 6000 | 1983000 | 2093900 | 2177490 | 2386000 | 1280974 | 927781 |
| mixed-shared-fault-churn-same | ns/pair | ns | 1501 | 71000 | 248000 | 269000 | 286000 | 351000 | 219322 | 69883 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 8000 | 5000 | 1.60x (within noise) | -37.5% |
| mixed-private-fault-churn-other | ns/pair | ns | 68000 | 72000 | 0.94x (within noise) | +5.9% |
| mixed-private-fault-churn-same | ns/fault | ns | 93000 | 5000 | 18.60x | -94.6% |
| mixed-private-fault-churn-same | ns/pair | ns | 113000 | 73000 | 1.55x (within noise) | -35.4% |
| mixed-shared-fault-churn-other | ns/fault | ns | 9000 | 14000 | 0.64x (within noise) | +55.6% |
| mixed-shared-fault-churn-other | ns/pair | ns | 68000 | 72000 | 0.94x (within noise) | +5.9% |
| mixed-shared-fault-churn-same | ns/fault | ns | 107000 | 1983000 | 0.05x | +1753.3% |
| mixed-shared-fault-churn-same | ns/pair | ns | 123500 | 248000 | 0.50x (within noise) | +100.8% |

#### Mixed load, 8 CPUs

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 2688 | 0 | 6000 | 8000 | 29000 | 199000 | 6612 | 6615 |
| mixed-private-fault-churn-other | ns/pair | ns | 67 | 69000 | 74000 | 113800 | 183340 | 217000 | 84239 | 27338 |
| mixed-private-fault-churn-same | ns/fault | ns | 2688 | 0 | 5000 | 7000 | 24130 | 47000 | 5936 | 3475 |
| mixed-private-fault-churn-same | ns/pair | ns | 63 | 71000 | 74000 | 88000 | 191640 | 209000 | 83238 | 26639 |
| mixed-shared-fault-churn-other | ns/fault | ns | 2688 | 6000 | 2358000 | 2421000 | 3036040 | 3445000 | 2279301 | 492949 |
| mixed-shared-fault-churn-other | ns/pair | ns | 1536 | 68000 | 74000 | 80000 | 106300 | 781000 | 76112 | 24259 |
| mixed-shared-fault-churn-same | ns/fault | ns | 2688 | 18000 | 3386000 | 3498000 | 4031080 | 4881000 | 3383662 | 289691 |
| mixed-shared-fault-churn-same | ns/pair | ns | 1536 | 74000 | 422000 | 446000 | 485300 | 594000 | 421122 | 35242 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 178000 | 6000 | 29.67x | -96.6% |
| mixed-private-fault-churn-other | ns/pair | ns | 69000 | 74000 | 0.93x (within noise) | +7.2% |
| mixed-private-fault-churn-same | ns/fault | ns | 212000 | 5000 | 42.40x | -97.6% |
| mixed-private-fault-churn-same | ns/pair | ns | 1811000 | 74000 | 24.47x | -95.9% |
| mixed-shared-fault-churn-other | ns/fault | ns | 186000 | 2358000 | 0.08x | +1167.7% |
| mixed-shared-fault-churn-other | ns/pair | ns | 69000 | 74000 | 0.93x (within noise) | +7.2% |
| mixed-shared-fault-churn-same | ns/fault | ns | 228000 | 3386000 | 0.07x | +1385.1% |
| mixed-shared-fault-churn-same | ns/pair | ns | 1963000 | 422000 | 4.65x | -78.5% |

Faults on private pages do not notice the writer: p99 is 15,980 ns at 4 CPUs and 24,130 at 8, the same order as the control. Reads of shared pages are slow: a median of 1,983,000 ns at 4 CPUs with the writer, and 2,358,000 ns at 8 even without it, the readers queueing among themselves.

Most of that is this branch's implementation. `maybe_pages_matching()` calls `find_content()` for every neighbouring page, and each call locks and unlocks the hidden node: about 17 acquisitions a fault where one would do. A probe that maps one page instead above a hidden node (`probe-one-page.patch`, not committed to any branch) measured at 4 CPUs:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 384 | 1000 | 3000 | 4000 | 9000 | 17000 | 2794 | 1347 |
| mixed-private-fault-churn-other | ns/pair | ns | 12 | 71000 | 73500 | 91100 | 93780 | 94000 | 77583 | 7994 |
| mixed-private-fault-churn-same | ns/fault | ns | 384 | 2000 | 3000 | 3000 | 9170 | 14000 | 2690 | 1117 |
| mixed-private-fault-churn-same | ns/pair | ns | 10 | 70000 | 72500 | 81600 | 86460 | 87000 | 74500 | 5318 |
| mixed-shared-fault-churn-other | ns/fault | ns | 384 | 2000 | 3000 | 4000 | 5170 | 10000 | 3021 | 936.4 |
| mixed-shared-fault-churn-other | ns/pair | ns | 12 | 69000 | 72000 | 74900 | 87460 | 89000 | 73500 | 5143 |
| mixed-shared-fault-churn-same | ns/fault | ns | 384 | 2000 | 42000 | 73000 | 145000 | 146000 | 44747 | 24408 |
| mixed-shared-fault-churn-same | ns/pair | ns | 92 | 70000 | 73000 | 85300 | 101850 | 161000 | 75641 | 10373 |

The shared read under the writer is 42,000 ns where it was 1,983,000. The probe also maps fewer pages, so it shows where the time goes and is not a result for the design.

**Correction** to the two paragraphs above on `smp-clone-shared-fault-64`: its read faults take the same path, so its number on this branch includes the repeated locking, by an amount not measured. "Worse than the baseline at 8 CPUs" holds for this implementation and is not shown for a lock per node.

### Stage 3: the two faults of the implementations mended

- **Commit**: `44cb40ae7`, the reader-writer lock (`d304236ed` on `perf/cow-rwlock`); `44fc9535f` on `perf/cow-per-node`, one lock of each ancestor for a run of lookups.
- **The user's decision**: mend both and measure again (2026-12-14). No prediction.
- **Method**: the two commands above, the same samples a case, three runs for each build and CPU count, the builds taking turns. Files `fixed-<build>-smp<n>.csv` and `mixed-fixed-<build>-smp<n>.csv`.

The reader-writer lock now bounds the wait of readers and starves writers instead. The last reader's release wakes the writer and clears `WRITER_WAITING`, so new readers get in before the writer runs, and it parks again. With the tree lock the writer finished 12 to 17 clones in the sampled window where it had finished 141 to 1216 (the `n` of `ns/pair` below, out of 1536), and the parked readers waited with it: the median fault at 8 CPUs went from 7,000 to 145,000 ns. The stress test that the fix was judged by did not show this.

The run of lookups did what it was for: a read of a shared page beside a writer went from 1,983,000 to 220,000 ns at 4 CPUs and from 3,386,000 to 417,000 ns at 8. It is still slower than one mutex for the tree at 8 CPUs, because every faulting CPU takes the one hidden node's mutex twice a fault.

#### One mutex per tree, 4 CPUs, first load (`fixed-baseline-smp4.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 4.00 | 11.0 | 17.0 | 27.1 | 36.0 | 11.1 | 4.97 |
| sparse-16m-destroy | us/op | us | 75 | 5.00 | 8.00 | 13.0 | 24.4 | 34.0 | 9.09 | 4.58 |
| sparse-64m-destroy | us/op | us | 75 | 5.00 | 8.00 | 9.00 | 15.0 | 18.0 | 7.84 | 2.14 |
| dense-256-destroy | us/op | us | 75 | 24.0 | 36.0 | 42.0 | 48.6 | 56.0 | 36.1 | 4.84 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 584500 | 644125 | 787650 | 803220 | 810250 | 675433 | 73938 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 685812 | 727187 | 775481 | 1171380 | 1454500 | 749219 | 97784 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 387000 | 430000 | 473000 | 509140 | 538000 | 434667 | 27981 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 441750 | 1048250 | 1936800 | 2079280 | 2118500 | 1116600 | 627819 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 130500 | 141750 | 179450 | 213100 | 220500 | 149253 | 18347 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10250 | 10750 | 11900 | 12315 | 12500 | 10897 | 581.4 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 11500 | 12625 | 15237 | 39399 | 65437 | 14153 | 6545 |

Against `baseline-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 10.0 | 11.0 | 0.91x (within noise) | +10.0% |
| sparse-16m-destroy | us/op | us | 11.0 | 8.00 | 1.38x (within noise) | -27.3% |
| sparse-64m-destroy | us/op | us | 8.00 | 8.00 | 1.00x (within noise) | +0.0% |
| dense-256-destroy | us/op | us | 32.0 | 36.0 | 0.89x (within noise) | +12.5% |
| single-clone-private-read-256 | ns/256pages | ns | 630875 | 644125 | 0.98x (within noise) | +2.1% |
| smp-clone-private-read-256 | ns/256pages | ns | 805656 | 727187 | 1.11x | -9.7% |
| single-clone-shared-fault-64 | ns/64pages | ns | 416000 | 430000 | 0.97x (within noise) | +3.4% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 1841500 | 1048250 | 1.76x (within noise) | -43.1% |
| smp-private-tree-fault-64 | ns/64pages | ns | 152500 | 141750 | 1.08x (within noise) | -7.0% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 10750 | 1.00x (within noise) | +0.0% |
| smp-clone-lifecycle | ns/pair | ns | 16312 | 12625 | 1.29x (within noise) | -22.6% |

#### One mutex per tree, 4 CPUs, mixed load (`mixed-fixed-baseline-smp4.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 1152 | 4000 | 8000 | 16000 | 27000 | 45000 | 10145 | 4814 |
| mixed-private-fault-churn-other | ns/pair | ns | 79 | 65000 | 67000 | 79000 | 132620 | 149000 | 72177 | 14157 |
| mixed-private-fault-churn-same | ns/fault | ns | 1152 | 4000 | 45000 | 121900 | 170940 | 264000 | 56780 | 46856 |
| mixed-private-fault-churn-same | ns/pair | ns | 141 | 64000 | 99000 | 519000 | 1046000 | 1064000 | 190496 | 261330 |
| mixed-shared-fault-churn-other | ns/fault | ns | 1152 | 2000 | 9000 | 17000 | 29000 | 44000 | 10822 | 4957 |
| mixed-shared-fault-churn-other | ns/pair | ns | 83 | 66000 | 67000 | 73000 | 120960 | 139000 | 70012 | 10147 |
| mixed-shared-fault-churn-same | ns/fault | ns | 1152 | 4000 | 91000 | 133000 | 161450 | 267000 | 75929 | 46404 |
| mixed-shared-fault-churn-same | ns/pair | ns | 130 | 67000 | 102500 | 958300 | 1116100 | 1158000 | 276154 | 341577 |

Against `mixed-baseline-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 8000 | 8000 | 1.00x (within noise) | +0.0% |
| mixed-private-fault-churn-other | ns/pair | ns | 68000 | 67000 | 1.01x (within noise) | -1.5% |
| mixed-private-fault-churn-same | ns/fault | ns | 93000 | 45000 | 2.07x (within noise) | -51.6% |
| mixed-private-fault-churn-same | ns/pair | ns | 113000 | 99000 | 1.14x (within noise) | -12.4% |
| mixed-shared-fault-churn-other | ns/fault | ns | 9000 | 9000 | 1.00x (within noise) | +0.0% |
| mixed-shared-fault-churn-other | ns/pair | ns | 68000 | 67000 | 1.01x (within noise) | -1.5% |
| mixed-shared-fault-churn-same | ns/fault | ns | 107000 | 91000 | 1.18x (within noise) | -15.0% |
| mixed-shared-fault-churn-same | ns/pair | ns | 123500 | 102500 | 1.20x (within noise) | -17.0% |

#### One mutex per tree, 8 CPUs, first load (`fixed-baseline-smp8.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 5.00 | 10.0 | 18.0 | 73.3 | 111.0 | 12.4 | 13.5 |
| sparse-16m-destroy | us/op | us | 75 | 8.00 | 10.0 | 13.0 | 19.0 | 19.0 | 10.7 | 2.53 |
| sparse-64m-destroy | us/op | us | 75 | 8.00 | 9.00 | 11.6 | 19.7 | 33.0 | 10.1 | 3.10 |
| dense-256-destroy | us/op | us | 75 | 30.0 | 34.0 | 38.0 | 42.8 | 45.0 | 34.3 | 2.86 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 594625 | 647500 | 672100 | 684598 | 689500 | 647863 | 20100 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 700609 | 735781 | 827612 | 834138 | 839468 | 762382 | 46047 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 424000 | 457000 | 485600 | 515980 | 533000 | 461467 | 19234 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 1982250 | 2186125 | 2260675 | 2409728 | 2526000 | 2181300 | 84630 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 74250 | 91375 | 118375 | 130248 | 132375 | 95342 | 14385 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10250 | 10750 | 12000 | 13010 | 13750 | 10927 | 676.3 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 157687 | 201187 | 213856 | 220357 | 223062 | 198182 | 14540 |

Against `baseline-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 11.0 | 10.0 | 1.10x (within noise) | -9.1% |
| sparse-16m-destroy | us/op | us | 14.0 | 10.0 | 1.40x | -28.6% |
| sparse-64m-destroy | us/op | us | 12.0 | 9.00 | 1.33x | -25.0% |
| dense-256-destroy | us/op | us | 33.0 | 34.0 | 0.97x (within noise) | +3.0% |
| single-clone-private-read-256 | ns/256pages | ns | 632750 | 647500 | 0.98x (within noise) | +2.3% |
| smp-clone-private-read-256 | ns/256pages | ns | 744796 | 735781 | 1.01x (within noise) | -1.2% |
| single-clone-shared-fault-64 | ns/64pages | ns | 440000 | 457000 | 0.96x (within noise) | +3.9% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 2200625 | 2186125 | 1.01x (within noise) | -0.7% |
| smp-private-tree-fault-64 | ns/64pages | ns | 94500 | 91375 | 1.03x (within noise) | -3.3% |
| single-clone-lifecycle | ns/pair | ns | 11500 | 10750 | 1.07x (within noise) | -6.5% |
| smp-clone-lifecycle | ns/pair | ns | 196437 | 201187 | 0.98x (within noise) | +2.4% |

#### One mutex per tree, 8 CPUs, mixed load (`mixed-fixed-baseline-smp8.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 2688 | 5000 | 181000 | 203300 | 328130 | 531000 | 183368 | 35911 |
| mixed-private-fault-churn-other | ns/pair | ns | 1120 | 60000 | 68000 | 77000 | 134430 | 284000 | 71781 | 13563 |
| mixed-private-fault-churn-same | ns/fault | ns | 2688 | 1000 | 219000 | 263000 | 319130 | 527000 | 224992 | 33468 |
| mixed-private-fault-churn-same | ns/pair | ns | 69 | 69000 | 1920000 | 2147800 | 2479040 | 2511000 | 1451130 | 870316 |
| mixed-shared-fault-churn-other | ns/fault | ns | 2688 | 4000 | 188000 | 214000 | 363650 | 596000 | 192016 | 39444 |
| mixed-shared-fault-churn-other | ns/pair | ns | 1175 | 56000 | 69000 | 78000 | 123260 | 314000 | 71813 | 13069 |
| mixed-shared-fault-churn-same | ns/fault | ns | 2688 | 8000 | 224000 | 267000 | 306000 | 619000 | 228548 | 33769 |
| mixed-shared-fault-churn-same | ns/pair | ns | 67 | 67000 | 1972000 | 2164600 | 2447880 | 2502000 | 1506687 | 871385 |

Against `mixed-baseline-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 178000 | 181000 | 0.98x (within noise) | +1.7% |
| mixed-private-fault-churn-other | ns/pair | ns | 69000 | 68000 | 1.01x (within noise) | -1.4% |
| mixed-private-fault-churn-same | ns/fault | ns | 212000 | 219000 | 0.97x (within noise) | +3.3% |
| mixed-private-fault-churn-same | ns/pair | ns | 1811000 | 1920000 | 0.94x (within noise) | +6.0% |
| mixed-shared-fault-churn-other | ns/fault | ns | 186000 | 188000 | 0.99x (within noise) | +1.1% |
| mixed-shared-fault-churn-other | ns/pair | ns | 69000 | 69000 | 1.00x (within noise) | +0.0% |
| mixed-shared-fault-churn-same | ns/fault | ns | 228000 | 224000 | 1.02x (within noise) | -1.8% |
| mixed-shared-fault-churn-same | ns/pair | ns | 1963000 | 1972000 | 1.00x (within noise) | +0.5% |

#### Tree reader-writer lock, 4 CPUs, first load (`fixed-rwlock-smp4.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 5.00 | 10.0 | 18.0 | 39.9 | 54.0 | 11.0 | 7.09 |
| sparse-16m-destroy | us/op | us | 75 | 8.00 | 12.0 | 18.6 | 32.9 | 41.0 | 13.4 | 5.56 |
| sparse-64m-destroy | us/op | us | 75 | 7.00 | 9.00 | 12.0 | 51.9 | 60.0 | 10.8 | 7.54 |
| dense-256-destroy | us/op | us | 75 | 28.0 | 33.0 | 38.0 | 42.3 | 43.0 | 33.0 | 3.86 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 586750 | 616875 | 634250 | 638085 | 639750 | 616372 | 12845 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 210125 | 215031 | 222143 | 233177 | 236437 | 216116 | 4949 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 405000 | 425000 | 453200 | 465560 | 470000 | 430267 | 14890 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 139750 | 148000 | 158000 | 193150 | 241250 | 150213 | 12663 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 132500 | 140250 | 150950 | 171365 | 175250 | 141950 | 7597 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10250 | 10750 | 12000 | 12565 | 12750 | 11027 | 599.2 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 36625 | 61437 | 75112 | 89572 | 90312 | 60438 | 12092 |

Against `rwlock-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 9.00 | 10.0 | 0.90x (within noise) | +11.1% |
| sparse-16m-destroy | us/op | us | 12.0 | 12.0 | 1.00x (within noise) | +0.0% |
| sparse-64m-destroy | us/op | us | 11.0 | 9.00 | 1.22x (within noise) | -18.2% |
| dense-256-destroy | us/op | us | 27.0 | 33.0 | 0.82x | +22.2% |
| single-clone-private-read-256 | ns/256pages | ns | 613875 | 616875 | 1.00x (within noise) | +0.5% |
| smp-clone-private-read-256 | ns/256pages | ns | 181687 | 215031 | 0.84x (within noise) | +18.4% |
| single-clone-shared-fault-64 | ns/64pages | ns | 418000 | 425000 | 0.98x (within noise) | +1.7% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 159250 | 148000 | 1.08x (within noise) | -7.1% |
| smp-private-tree-fault-64 | ns/64pages | ns | 145250 | 140250 | 1.04x (within noise) | -3.4% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 10750 | 1.00x (within noise) | +0.0% |
| smp-clone-lifecycle | ns/pair | ns | 31500 | 61437 | 0.51x | +95.0% |

Against `fixed-baseline-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 11.0 | 10.0 | 1.10x (within noise) | -9.1% |
| sparse-16m-destroy | us/op | us | 8.00 | 12.0 | 0.67x (within noise) | +50.0% |
| sparse-64m-destroy | us/op | us | 8.00 | 9.00 | 0.89x (within noise) | +12.5% |
| dense-256-destroy | us/op | us | 36.0 | 33.0 | 1.09x (within noise) | -8.3% |
| single-clone-private-read-256 | ns/256pages | ns | 644125 | 616875 | 1.04x (within noise) | -4.2% |
| smp-clone-private-read-256 | ns/256pages | ns | 727187 | 215031 | 3.38x | -70.4% |
| single-clone-shared-fault-64 | ns/64pages | ns | 430000 | 425000 | 1.01x (within noise) | -1.2% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 1048250 | 148000 | 7.08x | -85.9% |
| smp-private-tree-fault-64 | ns/64pages | ns | 141750 | 140250 | 1.01x (within noise) | -1.1% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 10750 | 1.00x (within noise) | +0.0% |
| smp-clone-lifecycle | ns/pair | ns | 12625 | 61437 | 0.21x | +386.6% |

#### Tree reader-writer lock, 4 CPUs, mixed load (`mixed-fixed-rwlock-smp4.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 1152 | 0 | 5000 | 6000 | 15000 | 33000 | 5530 | 2191 |
| mixed-private-fault-churn-other | ns/pair | ns | 54 | 62000 | 65000 | 76400 | 154880 | 157000 | 71370 | 20052 |
| mixed-private-fault-churn-same | ns/fault | ns | 1152 | 3000 | 17000 | 75000 | 104490 | 152000 | 29533 | 29164 |
| mixed-private-fault-churn-same | ns/pair | ns | 15 | 67000 | 147000 | 2409600 | 2579120 | 2606000 | 1026800 | 1138387 |
| mixed-shared-fault-churn-other | ns/fault | ns | 1152 | 3000 | 6000 | 7000 | 17490 | 25000 | 5799 | 2027 |
| mixed-shared-fault-churn-other | ns/pair | ns | 54 | 63000 | 68000 | 77400 | 133170 | 139000 | 72852 | 15237 |
| mixed-shared-fault-churn-same | ns/fault | ns | 1152 | 0 | 20000 | 87000 | 119490 | 140000 | 34908 | 33896 |
| mixed-shared-fault-churn-same | ns/pair | ns | 17 | 78000 | 346000 | 2744200 | 2983360 | 2996000 | 1069824 | 1165522 |

Against `mixed-rwlock-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 5000 | 5000 | 1.00x (within noise) | +0.0% |
| mixed-private-fault-churn-other | ns/pair | ns | 75000 | 65000 | 1.15x (within noise) | -13.3% |
| mixed-private-fault-churn-same | ns/fault | ns | 6000 | 17000 | 0.35x (within noise) | +183.3% |
| mixed-private-fault-churn-same | ns/pair | ns | 94000 | 147000 | 0.64x (within noise) | +56.4% |
| mixed-shared-fault-churn-other | ns/fault | ns | 5000 | 6000 | 0.83x (within noise) | +20.0% |
| mixed-shared-fault-churn-other | ns/pair | ns | 64000 | 68000 | 0.94x (within noise) | +6.2% |
| mixed-shared-fault-churn-same | ns/fault | ns | 7000 | 20000 | 0.35x (within noise) | +185.7% |
| mixed-shared-fault-churn-same | ns/pair | ns | 95000 | 346000 | 0.27x (within noise) | +264.2% |

Against `mixed-fixed-baseline-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 8000 | 5000 | 1.60x (within noise) | -37.5% |
| mixed-private-fault-churn-other | ns/pair | ns | 67000 | 65000 | 1.03x (within noise) | -3.0% |
| mixed-private-fault-churn-same | ns/fault | ns | 45000 | 17000 | 2.65x (within noise) | -62.2% |
| mixed-private-fault-churn-same | ns/pair | ns | 99000 | 147000 | 0.67x (within noise) | +48.5% |
| mixed-shared-fault-churn-other | ns/fault | ns | 9000 | 6000 | 1.50x (within noise) | -33.3% |
| mixed-shared-fault-churn-other | ns/pair | ns | 67000 | 68000 | 0.99x (within noise) | +1.5% |
| mixed-shared-fault-churn-same | ns/fault | ns | 91000 | 20000 | 4.55x | -78.0% |
| mixed-shared-fault-churn-same | ns/pair | ns | 102500 | 346000 | 0.30x (within noise) | +237.6% |

#### Tree reader-writer lock, 8 CPUs, first load (`fixed-rwlock-smp8.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 7.00 | 10.0 | 19.0 | 37.3 | 41.0 | 12.3 | 6.41 |
| sparse-16m-destroy | us/op | us | 75 | 6.00 | 11.0 | 16.6 | 23.0 | 23.0 | 11.5 | 4.28 |
| sparse-64m-destroy | us/op | us | 75 | 6.00 | 10.0 | 11.6 | 13.5 | 15.0 | 9.24 | 2.17 |
| dense-256-destroy | us/op | us | 75 | 27.0 | 33.0 | 43.2 | 62.3 | 63.0 | 35.9 | 6.98 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 620875 | 651500 | 679075 | 721045 | 729000 | 654755 | 23139 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 83671 | 88656 | 113181 | 117271 | 120312 | 95929 | 11831 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 445000 | 475000 | 528800 | 606200 | 621000 | 485747 | 36660 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 80875 | 93625 | 106350 | 121400 | 123250 | 95060 | 9061 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 77250 | 87750 | 104600 | 118032 | 118125 | 89847 | 9565 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10500 | 11000 | 13250 | 16385 | 21750 | 11603 | 1567 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 63812 | 134750 | 197918 | 234459 | 236656 | 141335 | 39095 |

Against `rwlock-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 11.0 | 10.0 | 1.10x (within noise) | -9.1% |
| sparse-16m-destroy | us/op | us | 13.0 | 11.0 | 1.18x (within noise) | -15.4% |
| sparse-64m-destroy | us/op | us | 13.0 | 10.0 | 1.30x | -23.1% |
| dense-256-destroy | us/op | us | 31.0 | 33.0 | 0.94x (within noise) | +6.5% |
| single-clone-private-read-256 | ns/256pages | ns | 623625 | 651500 | 0.96x | +4.5% |
| smp-clone-private-read-256 | ns/256pages | ns | 88109 | 88656 | 0.99x (within noise) | +0.6% |
| single-clone-shared-fault-64 | ns/64pages | ns | 447000 | 475000 | 0.94x (within noise) | +6.3% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 94125 | 93625 | 1.01x (within noise) | -0.5% |
| smp-private-tree-fault-64 | ns/64pages | ns | 89375 | 87750 | 1.02x (within noise) | -1.8% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 11000 | 0.98x (within noise) | +2.3% |
| smp-clone-lifecycle | ns/pair | ns | 45500 | 134750 | 0.34x | +196.2% |

Against `fixed-baseline-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 10.0 | 10.0 | 1.00x (within noise) | +0.0% |
| sparse-16m-destroy | us/op | us | 10.0 | 11.0 | 0.91x (within noise) | +10.0% |
| sparse-64m-destroy | us/op | us | 9.00 | 10.0 | 0.90x (within noise) | +11.1% |
| dense-256-destroy | us/op | us | 34.0 | 33.0 | 1.03x (within noise) | -2.9% |
| single-clone-private-read-256 | ns/256pages | ns | 647500 | 651500 | 0.99x (within noise) | +0.6% |
| smp-clone-private-read-256 | ns/256pages | ns | 735781 | 88656 | 8.30x | -88.0% |
| single-clone-shared-fault-64 | ns/64pages | ns | 457000 | 475000 | 0.96x (within noise) | +3.9% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 2186125 | 93625 | 23.35x | -95.7% |
| smp-private-tree-fault-64 | ns/64pages | ns | 91375 | 87750 | 1.04x (within noise) | -4.0% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 11000 | 0.98x (within noise) | +2.3% |
| smp-clone-lifecycle | ns/pair | ns | 201187 | 134750 | 1.49x | -33.0% |

#### Tree reader-writer lock, 8 CPUs, mixed load (`mixed-fixed-rwlock-smp8.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 2688 | 1000 | 6000 | 7000 | 30000 | 67000 | 6455 | 4013 |
| mixed-private-fault-churn-other | ns/pair | ns | 69 | 61000 | 66000 | 88200 | 155840 | 164000 | 73246 | 20592 |
| mixed-private-fault-churn-same | ns/fault | ns | 2688 | 2000 | 145000 | 272300 | 451260 | 725000 | 139535 | 111030 |
| mixed-private-fault-churn-same | ns/pair | ns | 13 | 113000 | 481000 | 11561800 | 12033120 | 12096000 | 5242000 | 5703318 |
| mixed-shared-fault-churn-other | ns/fault | ns | 2688 | 0 | 6000 | 8000 | 30130 | 117000 | 7099 | 6142 |
| mixed-shared-fault-churn-other | ns/pair | ns | 76 | 62000 | 67000 | 87500 | 156250 | 178000 | 75276 | 20699 |
| mixed-shared-fault-churn-same | ns/fault | ns | 2688 | 2000 | 140000 | 269000 | 447260 | 1323000 | 136034 | 120454 |
| mixed-shared-fault-churn-same | ns/pair | ns | 12 | 77000 | 4832000 | 11429900 | 11638610 | 11655000 | 5417083 | 5548997 |

Against `mixed-rwlock-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 5000 | 6000 | 0.83x (within noise) | +20.0% |
| mixed-private-fault-churn-other | ns/pair | ns | 66000 | 66000 | 1.00x (within noise) | +0.0% |
| mixed-private-fault-churn-same | ns/fault | ns | 7000 | 145000 | 0.05x | +1971.4% |
| mixed-private-fault-churn-same | ns/pair | ns | 145000 | 481000 | 0.30x (within noise) | +231.7% |
| mixed-shared-fault-churn-other | ns/fault | ns | 6000 | 6000 | 1.00x (within noise) | +0.0% |
| mixed-shared-fault-churn-other | ns/pair | ns | 67000 | 67000 | 1.00x (within noise) | +0.0% |
| mixed-shared-fault-churn-same | ns/fault | ns | 8000 | 140000 | 0.06x (within noise) | +1650.0% |
| mixed-shared-fault-churn-same | ns/pair | ns | 187000 | 4832000 | 0.04x (within noise) | +2484.0% |

Against `mixed-fixed-baseline-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 181000 | 6000 | 30.17x | -96.7% |
| mixed-private-fault-churn-other | ns/pair | ns | 68000 | 66000 | 1.03x (within noise) | -2.9% |
| mixed-private-fault-churn-same | ns/fault | ns | 219000 | 145000 | 1.51x (within noise) | -33.8% |
| mixed-private-fault-churn-same | ns/pair | ns | 1920000 | 481000 | 3.99x (within noise) | -74.9% |
| mixed-shared-fault-churn-other | ns/fault | ns | 188000 | 6000 | 31.33x | -96.8% |
| mixed-shared-fault-churn-other | ns/pair | ns | 69000 | 67000 | 1.03x (within noise) | -2.9% |
| mixed-shared-fault-churn-same | ns/fault | ns | 224000 | 140000 | 1.60x (within noise) | -37.5% |
| mixed-shared-fault-churn-same | ns/pair | ns | 1972000 | 4832000 | 0.41x (within noise) | +145.0% |

#### Mutex per node, 4 CPUs, first load (`fixed-per-node-smp4.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 7.00 | 10.0 | 16.6 | 21.5 | 23.0 | 10.7 | 3.33 |
| sparse-16m-destroy | us/op | us | 75 | 8.00 | 11.0 | 15.0 | 21.3 | 25.0 | 11.8 | 3.02 |
| sparse-64m-destroy | us/op | us | 75 | 7.00 | 11.0 | 14.0 | 17.8 | 20.0 | 11.1 | 2.48 |
| dense-256-destroy | us/op | us | 75 | 25.0 | 31.0 | 34.6 | 37.5 | 39.0 | 30.9 | 3.28 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 567375 | 609500 | 636700 | 648430 | 652500 | 609115 | 22292 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 206156 | 211843 | 224481 | 233734 | 234937 | 213649 | 6248 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 426000 | 456000 | 484000 | 535000 | 535000 | 460320 | 20946 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 259750 | 275500 | 293750 | 371910 | 383750 | 280287 | 21256 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 131750 | 140750 | 153250 | 210365 | 214250 | 144383 | 14665 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10500 | 11000 | 12250 | 13065 | 13250 | 11200 | 653.7 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 10312 | 11750 | 13850 | 19297 | 32062 | 12184 | 2522 |

Against `per-node-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 11.0 | 10.0 | 1.10x (within noise) | -9.1% |
| sparse-16m-destroy | us/op | us | 16.0 | 11.0 | 1.45x (within noise) | -31.2% |
| sparse-64m-destroy | us/op | us | 13.0 | 11.0 | 1.18x (within noise) | -15.4% |
| dense-256-destroy | us/op | us | 43.0 | 31.0 | 1.39x | -27.9% |
| single-clone-private-read-256 | ns/256pages | ns | 616250 | 609500 | 1.01x (within noise) | -1.1% |
| smp-clone-private-read-256 | ns/256pages | ns | 205937 | 211843 | 0.97x (within noise) | +2.9% |
| single-clone-shared-fault-64 | ns/64pages | ns | 452000 | 456000 | 0.99x (within noise) | +0.9% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 278000 | 275500 | 1.01x (within noise) | -0.9% |
| smp-private-tree-fault-64 | ns/64pages | ns | 139250 | 140750 | 0.99x (within noise) | +1.1% |
| single-clone-lifecycle | ns/pair | ns | 12250 | 11000 | 1.11x (within noise) | -10.2% |
| smp-clone-lifecycle | ns/pair | ns | 13250 | 11750 | 1.13x (within noise) | -11.3% |

Against `fixed-baseline-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 11.0 | 10.0 | 1.10x (within noise) | -9.1% |
| sparse-16m-destroy | us/op | us | 8.00 | 11.0 | 0.73x (within noise) | +37.5% |
| sparse-64m-destroy | us/op | us | 8.00 | 11.0 | 0.73x (within noise) | +37.5% |
| dense-256-destroy | us/op | us | 36.0 | 31.0 | 1.16x (within noise) | -13.9% |
| single-clone-private-read-256 | ns/256pages | ns | 644125 | 609500 | 1.06x (within noise) | -5.4% |
| smp-clone-private-read-256 | ns/256pages | ns | 727187 | 211843 | 3.43x | -70.9% |
| single-clone-shared-fault-64 | ns/64pages | ns | 430000 | 456000 | 0.94x (within noise) | +6.0% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 1048250 | 275500 | 3.80x (within noise) | -73.7% |
| smp-private-tree-fault-64 | ns/64pages | ns | 141750 | 140750 | 1.01x (within noise) | -0.7% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 11000 | 0.98x (within noise) | +2.3% |
| smp-clone-lifecycle | ns/pair | ns | 12625 | 11750 | 1.07x (within noise) | -6.9% |

#### Mutex per node, 4 CPUs, mixed load (`mixed-fixed-per-node-smp4.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 1152 | 0 | 5000 | 7000 | 20490 | 88000 | 5989 | 4146 |
| mixed-private-fault-churn-other | ns/pair | ns | 57 | 61000 | 66000 | 84000 | 164880 | 194000 | 72246 | 21954 |
| mixed-private-fault-churn-same | ns/fault | ns | 1152 | 0 | 5000 | 7000 | 19000 | 49000 | 6049 | 3066 |
| mixed-private-fault-churn-same | ns/pair | ns | 63 | 60000 | 64000 | 75400 | 149040 | 154000 | 69254 | 17907 |
| mixed-shared-fault-churn-other | ns/fault | ns | 1152 | 3000 | 8000 | 14000 | 31980 | 78000 | 9439 | 5342 |
| mixed-shared-fault-churn-other | ns/pair | ns | 92 | 59000 | 63000 | 72900 | 141450 | 146000 | 67598 | 15689 |
| mixed-shared-fault-churn-same | ns/fault | ns | 1152 | 5000 | 220000 | 266000 | 297980 | 357000 | 155181 | 102170 |
| mixed-shared-fault-churn-same | ns/pair | ns | 375 | 61000 | 224000 | 266000 | 292260 | 425000 | 167960 | 89078 |

Against `mixed-per-node-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 5000 | 5000 | 1.00x (within noise) | +0.0% |
| mixed-private-fault-churn-other | ns/pair | ns | 72000 | 66000 | 1.09x (within noise) | -8.3% |
| mixed-private-fault-churn-same | ns/fault | ns | 5000 | 5000 | 1.00x (within noise) | +0.0% |
| mixed-private-fault-churn-same | ns/pair | ns | 73000 | 64000 | 1.14x (within noise) | -12.3% |
| mixed-shared-fault-churn-other | ns/fault | ns | 14000 | 8000 | 1.75x (within noise) | -42.9% |
| mixed-shared-fault-churn-other | ns/pair | ns | 72000 | 63000 | 1.14x (within noise) | -12.5% |
| mixed-shared-fault-churn-same | ns/fault | ns | 1983000 | 220000 | 9.01x | -88.9% |
| mixed-shared-fault-churn-same | ns/pair | ns | 248000 | 224000 | 1.11x (within noise) | -9.7% |

Against `mixed-fixed-baseline-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 8000 | 5000 | 1.60x (within noise) | -37.5% |
| mixed-private-fault-churn-other | ns/pair | ns | 67000 | 66000 | 1.02x (within noise) | -1.5% |
| mixed-private-fault-churn-same | ns/fault | ns | 45000 | 5000 | 9.00x (within noise) | -88.9% |
| mixed-private-fault-churn-same | ns/pair | ns | 99000 | 64000 | 1.55x (within noise) | -35.4% |
| mixed-shared-fault-churn-other | ns/fault | ns | 9000 | 8000 | 1.12x (within noise) | -11.1% |
| mixed-shared-fault-churn-other | ns/pair | ns | 67000 | 63000 | 1.06x (within noise) | -6.0% |
| mixed-shared-fault-churn-same | ns/fault | ns | 91000 | 220000 | 0.41x | +141.8% |
| mixed-shared-fault-churn-same | ns/pair | ns | 102500 | 224000 | 0.46x (within noise) | +118.5% |

#### Mutex per node, 8 CPUs, first load (`fixed-per-node-smp8.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 5.00 | 10.0 | 17.0 | 27.3 | 31.0 | 10.8 | 4.47 |
| sparse-16m-destroy | us/op | us | 75 | 6.00 | 10.0 | 17.6 | 42.3 | 49.0 | 12.4 | 6.34 |
| sparse-64m-destroy | us/op | us | 75 | 6.00 | 9.00 | 13.0 | 20.1 | 26.0 | 9.95 | 3.33 |
| dense-256-destroy | us/op | us | 75 | 27.0 | 31.0 | 37.6 | 55.4 | 65.0 | 32.7 | 6.30 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 630625 | 651375 | 672050 | 696048 | 701875 | 653668 | 14175 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 103656 | 108125 | 143871 | 280908 | 534890 | 120725 | 51304 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 472000 | 492000 | 702400 | 1263140 | 1292000 | 547240 | 154263 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 2526500 | 2962625 | 3070325 | 3243958 | 3303250 | 2948713 | 138842 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 83125 | 96250 | 109500 | 130598 | 130875 | 97758 | 9571 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10750 | 11250 | 12750 | 14890 | 16000 | 11523 | 941.0 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 52812 | 68843 | 79112 | 93462 | 100562 | 69614 | 8516 |

Against `per-node-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 10.0 | 10.0 | 1.00x (within noise) | +0.0% |
| sparse-16m-destroy | us/op | us | 15.0 | 10.0 | 1.50x (within noise) | -33.3% |
| sparse-64m-destroy | us/op | us | 14.0 | 9.00 | 1.56x | -35.7% |
| dense-256-destroy | us/op | us | 44.0 | 31.0 | 1.42x | -29.5% |
| single-clone-private-read-256 | ns/256pages | ns | 635250 | 651375 | 0.98x (within noise) | +2.5% |
| smp-clone-private-read-256 | ns/256pages | ns | 109796 | 108125 | 1.02x (within noise) | -1.5% |
| single-clone-shared-fault-64 | ns/64pages | ns | 480000 | 492000 | 0.98x (within noise) | +2.5% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 4203625 | 2962625 | 1.42x | -29.5% |
| smp-private-tree-fault-64 | ns/64pages | ns | 98750 | 96250 | 1.03x (within noise) | -2.5% |
| single-clone-lifecycle | ns/pair | ns | 12250 | 11250 | 1.09x (within noise) | -8.2% |
| smp-clone-lifecycle | ns/pair | ns | 66125 | 68843 | 0.96x (within noise) | +4.1% |

Against `fixed-baseline-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 10.0 | 10.0 | 1.00x (within noise) | +0.0% |
| sparse-16m-destroy | us/op | us | 10.0 | 10.0 | 1.00x (within noise) | +0.0% |
| sparse-64m-destroy | us/op | us | 9.00 | 9.00 | 1.00x (within noise) | +0.0% |
| dense-256-destroy | us/op | us | 34.0 | 31.0 | 1.10x (within noise) | -8.8% |
| single-clone-private-read-256 | ns/256pages | ns | 647500 | 651375 | 0.99x (within noise) | +0.6% |
| smp-clone-private-read-256 | ns/256pages | ns | 735781 | 108125 | 6.80x | -85.3% |
| single-clone-shared-fault-64 | ns/64pages | ns | 457000 | 492000 | 0.93x (within noise) | +7.7% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 2186125 | 2962625 | 0.74x | +35.5% |
| smp-private-tree-fault-64 | ns/64pages | ns | 91375 | 96250 | 0.95x (within noise) | +5.3% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 11250 | 0.96x (within noise) | +4.7% |
| smp-clone-lifecycle | ns/pair | ns | 201187 | 68843 | 2.92x | -65.8% |

#### Mutex per node, 8 CPUs, mixed load (`mixed-fixed-per-node-smp8.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 2688 | 0 | 5000 | 7000 | 30260 | 99000 | 6358 | 5483 |
| mixed-private-fault-churn-other | ns/pair | ns | 74 | 36000 | 63000 | 100400 | 184130 | 198000 | 74541 | 28271 |
| mixed-private-fault-churn-same | ns/fault | ns | 2688 | 1000 | 5000 | 7000 | 31000 | 61000 | 6397 | 4684 |
| mixed-private-fault-churn-same | ns/pair | ns | 77 | 55000 | 65000 | 94600 | 178080 | 210000 | 73364 | 22941 |
| mixed-shared-fault-churn-other | ns/fault | ns | 2688 | 5000 | 311000 | 358300 | 580520 | 796000 | 309701 | 84697 |
| mixed-shared-fault-churn-other | ns/pair | ns | 1536 | 59000 | 63000 | 71500 | 102000 | 262000 | 65402 | 10647 |
| mixed-shared-fault-churn-same | ns/fault | ns | 2688 | 6000 | 417000 | 459000 | 583130 | 721000 | 418432 | 55495 |
| mixed-shared-fault-churn-same | ns/pair | ns | 401 | 63000 | 415000 | 458000 | 562000 | 799000 | 411055 | 72363 |

Against `mixed-per-node-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 6000 | 5000 | 1.20x (within noise) | -16.7% |
| mixed-private-fault-churn-other | ns/pair | ns | 74000 | 63000 | 1.17x (within noise) | -14.9% |
| mixed-private-fault-churn-same | ns/fault | ns | 5000 | 5000 | 1.00x (within noise) | +0.0% |
| mixed-private-fault-churn-same | ns/pair | ns | 74000 | 65000 | 1.14x (within noise) | -12.2% |
| mixed-shared-fault-churn-other | ns/fault | ns | 2358000 | 311000 | 7.58x | -86.8% |
| mixed-shared-fault-churn-other | ns/pair | ns | 74000 | 63000 | 1.17x | -14.9% |
| mixed-shared-fault-churn-same | ns/fault | ns | 3386000 | 417000 | 8.12x | -87.7% |
| mixed-shared-fault-churn-same | ns/pair | ns | 422000 | 415000 | 1.02x (within noise) | -1.7% |

Against `mixed-fixed-baseline-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 181000 | 5000 | 36.20x | -97.2% |
| mixed-private-fault-churn-other | ns/pair | ns | 68000 | 63000 | 1.08x (within noise) | -7.4% |
| mixed-private-fault-churn-same | ns/fault | ns | 219000 | 5000 | 43.80x | -97.7% |
| mixed-private-fault-churn-same | ns/pair | ns | 1920000 | 65000 | 29.54x | -96.6% |
| mixed-shared-fault-churn-other | ns/fault | ns | 188000 | 311000 | 0.60x | +65.4% |
| mixed-shared-fault-churn-other | ns/pair | ns | 69000 | 63000 | 1.10x (within noise) | -8.7% |
| mixed-shared-fault-churn-same | ns/fault | ns | 224000 | 417000 | 0.54x | +86.2% |
| mixed-shared-fault-churn-same | ns/pair | ns | 1972000 | 415000 | 4.75x | -79.0% |

#### A variant of the lock that bounds both sides

Not committed to any branch (`rwlock-keep-waiting.patch`, on top of `d304236ed`): when a writer is woken, `WRITER_WAITING` stays set until it has the lock, so no new reader gets in ahead of it. Files `keep-waiting-rwlock-smp<n>.csv` and `mixed-keep-waiting-rwlock-smp<n>.csv`.

#### Variant, 4 CPUs, first load (`keep-waiting-rwlock-smp4.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 8.00 | 10.0 | 19.0 | 83.8 | 86.0 | 13.2 | 12.5 |
| sparse-16m-destroy | us/op | us | 75 | 10.0 | 13.0 | 22.0 | 63.1 | 72.0 | 15.8 | 9.04 |
| sparse-64m-destroy | us/op | us | 75 | 11.0 | 13.0 | 15.0 | 18.8 | 21.0 | 13.4 | 1.60 |
| dense-256-destroy | us/op | us | 75 | 28.0 | 31.0 | 35.0 | 35.5 | 37.0 | 31.4 | 2.03 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 565375 | 581875 | 720850 | 725538 | 726000 | 623998 | 67391 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 206562 | 207625 | 209512 | 215642 | 215781 | 208123 | 1607 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 391000 | 405000 | 419600 | 428040 | 431000 | 404187 | 9970 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 130000 | 137000 | 143250 | 149040 | 152000 | 137580 | 4129 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 127250 | 132750 | 136850 | 158735 | 180750 | 133517 | 6912 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10250 | 10750 | 12000 | 12815 | 13000 | 10953 | 653.3 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 45125 | 84812 | 100275 | 106422 | 114562 | 85231 | 12573 |

Against the committed lock, `fixed-rwlock-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 10.0 | 10.0 | 1.00x (within noise) | +0.0% |
| sparse-16m-destroy | us/op | us | 12.0 | 13.0 | 0.92x (within noise) | +8.3% |
| sparse-64m-destroy | us/op | us | 9.00 | 13.0 | 0.69x | +44.4% |
| dense-256-destroy | us/op | us | 33.0 | 31.0 | 1.06x (within noise) | -6.1% |
| single-clone-private-read-256 | ns/256pages | ns | 616875 | 581875 | 1.06x (within noise) | -5.7% |
| smp-clone-private-read-256 | ns/256pages | ns | 215031 | 207625 | 1.04x | -3.4% |
| single-clone-shared-fault-64 | ns/64pages | ns | 425000 | 405000 | 1.05x (within noise) | -4.7% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 148000 | 137000 | 1.08x | -7.4% |
| smp-private-tree-fault-64 | ns/64pages | ns | 140250 | 132750 | 1.06x (within noise) | -5.3% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 10750 | 1.00x (within noise) | +0.0% |
| smp-clone-lifecycle | ns/pair | ns | 61437 | 84812 | 0.72x | +38.0% |

#### Variant, 4 CPUs, mixed load (`mixed-keep-waiting-rwlock-smp4.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 1152 | 3000 | 5000 | 6000 | 11000 | 20000 | 5147 | 1471 |
| mixed-private-fault-churn-other | ns/pair | ns | 55 | 60000 | 64000 | 76000 | 117360 | 153000 | 67218 | 13150 |
| mixed-private-fault-churn-same | ns/fault | ns | 1152 | 16000 | 78000 | 109000 | 131490 | 170000 | 80832 | 20475 |
| mixed-private-fault-churn-same | ns/pair | ns | 72 | 68000 | 555000 | 589900 | 621900 | 629000 | 498306 | 151012 |
| mixed-shared-fault-churn-other | ns/fault | ns | 1152 | 4000 | 5000 | 6000 | 11000 | 17000 | 5362 | 1310 |
| mixed-shared-fault-churn-other | ns/pair | ns | 55 | 61000 | 64000 | 76000 | 103920 | 132000 | 68800 | 10418 |
| mixed-shared-fault-churn-same | ns/fault | ns | 1152 | 34000 | 74000 | 107000 | 132000 | 180000 | 76932 | 21979 |
| mixed-shared-fault-churn-same | ns/pair | ns | 72 | 67000 | 529000 | 587800 | 623250 | 641000 | 472389 | 148330 |

Against the committed lock, `mixed-fixed-rwlock-smp4.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 5000 | 5000 | 1.00x (within noise) | +0.0% |
| mixed-private-fault-churn-other | ns/pair | ns | 65000 | 64000 | 1.02x (within noise) | -1.5% |
| mixed-private-fault-churn-same | ns/fault | ns | 17000 | 78000 | 0.22x | +358.8% |
| mixed-private-fault-churn-same | ns/pair | ns | 147000 | 555000 | 0.26x (within noise) | +277.6% |
| mixed-shared-fault-churn-other | ns/fault | ns | 6000 | 5000 | 1.20x (within noise) | -16.7% |
| mixed-shared-fault-churn-other | ns/pair | ns | 68000 | 64000 | 1.06x (within noise) | -5.9% |
| mixed-shared-fault-churn-same | ns/fault | ns | 20000 | 74000 | 0.27x (within noise) | +270.0% |
| mixed-shared-fault-churn-same | ns/pair | ns | 346000 | 529000 | 0.65x (within noise) | +52.9% |

#### Variant, 8 CPUs, first load (`keep-waiting-rwlock-smp8.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 75 | 8.00 | 10.0 | 17.6 | 39.3 | 80.0 | 12.3 | 8.92 |
| sparse-16m-destroy | us/op | us | 75 | 7.00 | 13.0 | 17.0 | 25.5 | 27.0 | 14.0 | 3.68 |
| sparse-64m-destroy | us/op | us | 75 | 7.00 | 13.0 | 16.0 | 22.0 | 25.0 | 13.0 | 2.92 |
| dense-256-destroy | us/op | us | 75 | 32.0 | 35.0 | 38.0 | 41.3 | 42.0 | 35.0 | 2.24 |
| single-clone-private-read-256 | ns/256pages | ns | 75 | 586000 | 594875 | 603250 | 631263 | 662250 | 596282 | 9712 |
| smp-clone-private-read-256 | ns/256pages | ns | 75 | 84140 | 105875 | 109119 | 114001 | 119921 | 100957 | 10024 |
| single-clone-shared-fault-64 | ns/64pages | ns | 75 | 426000 | 450000 | 461600 | 475780 | 478000 | 448933 | 11035 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 75 | 79500 | 92250 | 102450 | 120225 | 127625 | 93445 | 8318 |
| smp-private-tree-fault-64 | ns/64pages | ns | 75 | 72375 | 86375 | 97150 | 112080 | 113375 | 87402 | 7988 |
| single-clone-lifecycle | ns/pair | ns | 75 | 10500 | 10750 | 11650 | 13315 | 13500 | 10920 | 618.1 |
| smp-clone-lifecycle | ns/pair | ns | 75 | 94843 | 128906 | 154581 | 165275 | 167750 | 132288 | 15500 |

Against the committed lock, `fixed-rwlock-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 10.0 | 10.0 | 1.00x (within noise) | +0.0% |
| sparse-16m-destroy | us/op | us | 11.0 | 13.0 | 0.85x (within noise) | +18.2% |
| sparse-64m-destroy | us/op | us | 10.0 | 13.0 | 0.77x (within noise) | +30.0% |
| dense-256-destroy | us/op | us | 33.0 | 35.0 | 0.94x (within noise) | +6.1% |
| single-clone-private-read-256 | ns/256pages | ns | 651500 | 594875 | 1.10x | -8.7% |
| smp-clone-private-read-256 | ns/256pages | ns | 88656 | 105875 | 0.84x (within noise) | +19.4% |
| single-clone-shared-fault-64 | ns/64pages | ns | 475000 | 450000 | 1.06x (within noise) | -5.3% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 93625 | 92250 | 1.01x (within noise) | -1.5% |
| smp-private-tree-fault-64 | ns/64pages | ns | 87750 | 86375 | 1.02x (within noise) | -1.6% |
| single-clone-lifecycle | ns/pair | ns | 11000 | 10750 | 1.02x (within noise) | -2.3% |
| smp-clone-lifecycle | ns/pair | ns | 134750 | 128906 | 1.05x (within noise) | -4.3% |

#### Variant, 8 CPUs, mixed load (`mixed-keep-waiting-rwlock-smp8.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 2688 | 2000 | 6000 | 8000 | 30260 | 100000 | 6932 | 6080 |
| mixed-private-fault-churn-other | ns/pair | ns | 83 | 56000 | 65000 | 88400 | 160620 | 168000 | 72795 | 21865 |
| mixed-private-fault-churn-same | ns/fault | ns | 2688 | 4000 | 212000 | 322000 | 440520 | 767000 | 212340 | 97162 |
| mixed-private-fault-churn-same | ns/pair | ns | 72 | 77000 | 1527500 | 1948900 | 2281970 | 2348000 | 1419000 | 541941 |
| mixed-shared-fault-churn-other | ns/fault | ns | 2688 | 2000 | 6000 | 8000 | 28000 | 50000 | 6799 | 3750 |
| mixed-shared-fault-churn-other | ns/pair | ns | 74 | 52000 | 66000 | 90800 | 247980 | 375000 | 78230 | 42017 |
| mixed-shared-fault-churn-same | ns/fault | ns | 2688 | 3000 | 198000 | 293000 | 414130 | 719000 | 190552 | 93913 |
| mixed-shared-fault-churn-same | ns/pair | ns | 70 | 78000 | 1477000 | 1674300 | 1946210 | 2078000 | 1332900 | 472959 |

Against the committed lock, `mixed-fixed-rwlock-smp8.csv`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 6000 | 6000 | 1.00x (within noise) | +0.0% |
| mixed-private-fault-churn-other | ns/pair | ns | 66000 | 65000 | 1.02x (within noise) | -1.5% |
| mixed-private-fault-churn-same | ns/fault | ns | 145000 | 212000 | 0.68x (within noise) | +46.2% |
| mixed-private-fault-churn-same | ns/pair | ns | 481000 | 1527500 | 0.31x (within noise) | +217.6% |
| mixed-shared-fault-churn-other | ns/fault | ns | 6000 | 6000 | 1.00x (within noise) | +0.0% |
| mixed-shared-fault-churn-other | ns/pair | ns | 67000 | 66000 | 1.02x (within noise) | -1.5% |
| mixed-shared-fault-churn-same | ns/fault | ns | 140000 | 198000 | 0.71x (within noise) | +41.4% |
| mixed-shared-fault-churn-same | ns/pair | ns | 4832000 | 1477000 | 3.27x (within noise) | -69.4% |

The writer finishes 70 or more clones again, and both sides pay a wake-up in every turn: the median fault beside a writer is 74,000 to 212,000 ns and a clone 529,000 to 1,528,000 ns, where one mutex for the tree has 45,000 to 224,000 and 99,000 to 1,972,000. The lock stress test takes 520 to 555 ms on it, 211 to 233 ms on the committed lock and 187 ms on the lock before.

### Stage 4: the variant of the lock committed

- **Commit**: `884246f5c` (`82cc00876` on `perf/cow-rwlock`, `5d61781c1` on `perf/cow-per-node`).
- **The user's decision**: keep `WRITER_WAITING` set until the woken writer has the lock, rather than revert `44cb40ae7` (2026-12-14). No prediction.
- **Samples**: the variant's above, `keep-waiting-rwlock-smp<n>.csv` and `mixed-keep-waiting-rwlock-smp<n>.csv`; the change to `rwlock.cpp` in the commit is the patch that was measured. Their gain over the stage before is shown there. The other two builds were not measured again; their tree lock is not an `sync::RwLock`.

#### Tree lock against one mutex, 4 CPUs, first load

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 11.0 | 10.0 | 1.10x (within noise) | -9.1% |
| sparse-16m-destroy | us/op | us | 8.00 | 13.0 | 0.62x (within noise) | +62.5% |
| sparse-64m-destroy | us/op | us | 8.00 | 13.0 | 0.62x | +62.5% |
| dense-256-destroy | us/op | us | 36.0 | 31.0 | 1.16x (within noise) | -13.9% |
| single-clone-private-read-256 | ns/256pages | ns | 644125 | 581875 | 1.11x (within noise) | -9.7% |
| smp-clone-private-read-256 | ns/256pages | ns | 727187 | 207625 | 3.50x | -71.4% |
| single-clone-shared-fault-64 | ns/64pages | ns | 430000 | 405000 | 1.06x (within noise) | -5.8% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 1048250 | 137000 | 7.65x | -86.9% |
| smp-private-tree-fault-64 | ns/64pages | ns | 141750 | 132750 | 1.07x (within noise) | -6.3% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 10750 | 1.00x (within noise) | +0.0% |
| smp-clone-lifecycle | ns/pair | ns | 12625 | 84812 | 0.15x | +571.8% |

#### Tree lock against one mutex, 4 CPUs, mixed load

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 8000 | 5000 | 1.60x (within noise) | -37.5% |
| mixed-private-fault-churn-other | ns/pair | ns | 67000 | 64000 | 1.05x (within noise) | -4.5% |
| mixed-private-fault-churn-same | ns/fault | ns | 45000 | 78000 | 0.58x (within noise) | +73.3% |
| mixed-private-fault-churn-same | ns/pair | ns | 99000 | 555000 | 0.18x | +460.6% |
| mixed-shared-fault-churn-other | ns/fault | ns | 9000 | 5000 | 1.80x (within noise) | -44.4% |
| mixed-shared-fault-churn-other | ns/pair | ns | 67000 | 64000 | 1.05x (within noise) | -4.5% |
| mixed-shared-fault-churn-same | ns/fault | ns | 91000 | 74000 | 1.23x (within noise) | -18.7% |
| mixed-shared-fault-churn-same | ns/pair | ns | 102500 | 529000 | 0.19x (within noise) | +416.1% |

#### Tree lock against one mutex, 8 CPUs, first load

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 10.0 | 10.0 | 1.00x (within noise) | +0.0% |
| sparse-16m-destroy | us/op | us | 10.0 | 13.0 | 0.77x (within noise) | +30.0% |
| sparse-64m-destroy | us/op | us | 9.00 | 13.0 | 0.69x | +44.4% |
| dense-256-destroy | us/op | us | 34.0 | 35.0 | 0.97x (within noise) | +2.9% |
| single-clone-private-read-256 | ns/256pages | ns | 647500 | 594875 | 1.09x | -8.1% |
| smp-clone-private-read-256 | ns/256pages | ns | 735781 | 105875 | 6.95x | -85.6% |
| single-clone-shared-fault-64 | ns/64pages | ns | 457000 | 450000 | 1.02x (within noise) | -1.5% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 2186125 | 92250 | 23.70x | -95.8% |
| smp-private-tree-fault-64 | ns/64pages | ns | 91375 | 86375 | 1.06x (within noise) | -5.5% |
| single-clone-lifecycle | ns/pair | ns | 10750 | 10750 | 1.00x (within noise) | +0.0% |
| smp-clone-lifecycle | ns/pair | ns | 201187 | 128906 | 1.56x | -35.9% |

#### Tree lock against one mutex, 8 CPUs, mixed load

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| mixed-private-fault-churn-other | ns/fault | ns | 181000 | 6000 | 30.17x | -96.7% |
| mixed-private-fault-churn-other | ns/pair | ns | 68000 | 65000 | 1.05x (within noise) | -4.4% |
| mixed-private-fault-churn-same | ns/fault | ns | 219000 | 212000 | 1.03x (within noise) | -3.2% |
| mixed-private-fault-churn-same | ns/pair | ns | 1920000 | 1527500 | 1.26x (within noise) | -20.4% |
| mixed-shared-fault-churn-other | ns/fault | ns | 188000 | 6000 | 31.33x | -96.8% |
| mixed-shared-fault-churn-other | ns/pair | ns | 69000 | 66000 | 1.05x (within noise) | -4.3% |
| mixed-shared-fault-churn-same | ns/fault | ns | 224000 | 198000 | 1.13x (within noise) | -11.6% |
| mixed-shared-fault-churn-same | ns/pair | ns | 1972000 | 1477000 | 1.34x | -25.1% |

## Conclusion

Decided: a mutex per node (the user, 2026-12-14), merged into the baseline as `882d89721`. Medians, 4 / 8 CPUs:

| load | one mutex per tree | tree reader-writer lock | mutex per node |
|---|---|---|---|
| every CPU reading shared pages of one tree, ns/64pages | 1,048,250 / 2,186,125 | 137,000 / 92,250 | 275,500 / 2,962,625 |
| write fault on own pages beside a writer, ns | 45,000 / 219,000 | 78,000 / 212,000 | 5,000 / 5,000 |
| read fault on shared pages beside a writer, ns | 91,000 / 224,000 | 74,000 / 198,000 | 220,000 / 417,000 |
| clone and destroy beside write faults, ns | 99,000 / 1,920,000 | 555,000 / 1,527,500 | 64,000 / 65,000 |
| shared fault on one CPU, ns/64pages | 430,000 / 457,000 | 405,000 / 450,000 | 456,000 / 492,000 |

A mutex per node wins wherever the CPUs work on pages of their own, and loses where all of them read the pages of one hidden node, whose mutex every fault takes twice. The tree reader-writer lock is the best at shared reads and, with a writer in the tree, is about one mutex.

`cowclone.bench mixed` with `lockdep_enable=true` ran on both branches at 4 CPUs with no report. Not done: deep chains, the death of a node with many pages, a randomised stress of fault, clone and death, a run on hardware. The tree lock has no priority inheritance, and lockdep does not see its shared hold.
