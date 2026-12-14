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

## Conclusion

Not decided. Under the load meant to test it, each build loses through a fault of its implementation that hides what the design itself costs.

| load | tree reader-writer lock | mutex per node |
|---|---|---|
| every CPU faulting the same tree (first runs) | at the floor | behind, partly from the repeated locking |
| own pages, a writer in the tree | median unaffected, p99 in milliseconds (`sync::RwLock` starves readers) | unaffected |
| shared pages, a writer in the tree | median unaffected, the same tail | milliseconds (locks the hidden node once a page) |
| one CPU | no cost | about 9% on the shared fault |

The comparison needs both mended and both measured again: a released `sync::RwLock` handed to the readers it wakes, and the node lock kept across a run of pages of one owner.

`cowclone.bench mixed` with `lockdep_enable=true` ran on both branches at 4 CPUs with no report. Not done: deep chains, the death of a node with many pages, a randomised stress of fault, clone and death, a run on hardware. The tree lock has no priority inheritance, and lockdep does not see its shared hold.
