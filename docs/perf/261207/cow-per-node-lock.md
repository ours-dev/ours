# cow-per-node-lock: performance report

**Date**: 2026-12-07
**Status**: Measuring

## Question

Every `VmCowPages` node of a COW clone tree takes one mutex, `HierarchyState::m_lock`, so four CPUs faulting on four different clones of one origin queue for the same lock (`.agents/tasks/cow-per-node-lock/PLAN.md`, driven by the review comment on `vm_cow_pages.hpp:426-427`). The user approved option B on 2026-12-07: a per-node `lockdep::Lock<sync::Mutex>` with a lock order. Step 3 of the plan is a large change, so on 2026-12-13 the user asked for the best a per-node lock could reach to be measured first. How much faster could `smp-clone-shared-fault-64` get, at most?

## Method

- **Machine and build**: QEMU `x86-64` (`tcg`), 4 CPUs, `out/cleanup` `dbg.1` image (`kernel.dev.dbg_1.obi`), tree at `ae73dff5c` plus the new case. Not a hardware number: QEMU's vCPU scheduling and TLB are not a real machine's.
- **Command**: `python3 scripts/kshell_run.py --out out/cleanup "log verb=level level=info" "cowclone.bench csv samples=25"`.
- **Metrics**: `n = 25` measured rounds per case after 3 warm-up rounds. A `single-*` case is one CPU doing the work. A `smp-*` case is the wall time of a round in which all four CPUs do that work, divided by four, so it is the cost per unit of work of the whole machine: four CPUs that scale perfectly read a quarter of the `single-*` number, and four CPUs that serialise read the same number.
- **The new case** `smp-private-tree-fault-64` is `smp-clone-shared-fault-64` with an origin, a permanent sibling clone and so a hidden node, a tree mutex and a set of pages for each CPU. Nothing is shared between the CPUs but the machine: the frame allocator, TLB shootdowns, the page queues. It is the floor under any redesign of the tree lock: a per-node lock cannot do better than a workload in which no two CPUs meet at a node.
- **Raw samples**:
  - `docs/perf/261207/cow-per-node-lock/baseline.csv`: 2026-12-07, before the new case existed, 10 cases.
  - `docs/perf/261207/cow-per-node-lock/baseline-rerun-1.csv` and `baseline-rerun-2.csv`: 2026-12-13, the same kernel code, the same command, with the new case, 11 cases each.

## Baseline

### As taken on 2026-12-07 (`baseline.csv`)

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 25 | 4.00 | 5.00 | 11.0 | 19.0 | 6.68 | 3.39 |
| sparse-16m-destroy | us/op | us | 25 | 5.00 | 6.00 | 10.2 | 14.0 | 6.88 | 2.42 |
| sparse-64m-destroy | us/op | us | 25 | 5.00 | 5.00 | 6.60 | 16.0 | 5.88 | 2.24 |
| dense-256-destroy | us/op | us | 25 | 25.0 | 29.0 | 38.8 | 48.0 | 30.6 | 5.82 |
| single-clone-private-read-256 | ns/256pages | ns | 25 | 633625 | 658375 | 709650 | 731500 | 665340 | 26810 |
| smp-clone-private-read-256 | ns/256pages | ns | 25 | 700656 | 776187 | 792212 | 798875 | 767032 | 29312 |
| single-clone-shared-fault-64 | ns/64pages | ns | 25 | 384000 | 413000 | 437600 | 477000 | 415720 | 19951 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 25 | 475500 | 1606000 | 2148600 | 2245250 | 1471640 | 592538 |
| single-clone-lifecycle | ns/pair | ns | 25 | 9500 | 10000 | 11650 | 13250 | 10380 | 895.9 |
| smp-clone-lifecycle | ns/pair | ns | 25 | 11687 | 13000 | 21625 | 67500 | 16350 | 11186 |

### Rerun 1, 2026-12-13 (`baseline-rerun-1.csv`)

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 25 | 7.00 | 9.00 | 17.4 | 91.0 | 13.4 | 16.6 |
| sparse-16m-destroy | us/op | us | 25 | 11.0 | 12.0 | 13.6 | 18.0 | 12.3 | 1.60 |
| sparse-64m-destroy | us/op | us | 25 | 10.0 | 11.0 | 12.6 | 17.0 | 11.6 | 1.42 |
| dense-256-destroy | us/op | us | 25 | 30.0 | 31.0 | 34.0 | 35.0 | 31.3 | 1.70 |
| single-clone-private-read-256 | ns/256pages | ns | 25 | 581625 | 590625 | 604550 | 619000 | 592725 | 9284 |
| smp-clone-private-read-256 | ns/256pages | ns | 25 | 631000 | 640218 | 684793 | 756343 | 650538 | 28348 |
| single-clone-shared-fault-64 | ns/64pages | ns | 25 | 389000 | 407000 | 446200 | 470000 | 411720 | 21855 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 25 | 457750 | 472000 | 1201150 | 1854250 | 668170 | 392281 |
| smp-private-tree-fault-64 | ns/64pages | ns | 25 | 141250 | 144500 | 147150 | 165750 | 145430 | 4590 |
| single-clone-lifecycle | ns/pair | ns | 25 | 9750 | 10250 | 11000 | 12500 | 10460 | 640.1 |
| smp-clone-lifecycle | ns/pair | ns | 25 | 10937 | 11937 | 13537 | 51312 | 13587 | 7904 |

### Rerun 2, 2026-12-13 (`baseline-rerun-2.csv`)

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 25 | 8.00 | 10.0 | 15.6 | 50.0 | 12.2 | 8.42 |
| sparse-16m-destroy | us/op | us | 25 | 11.0 | 11.0 | 12.0 | 19.0 | 11.5 | 1.61 |
| sparse-64m-destroy | us/op | us | 25 | 9.00 | 11.0 | 12.0 | 22.0 | 11.3 | 2.43 |
| dense-256-destroy | us/op | us | 25 | 33.0 | 34.0 | 35.0 | 39.0 | 34.1 | 1.33 |
| single-clone-private-read-256 | ns/256pages | ns | 25 | 571750 | 574250 | 582425 | 587000 | 575710 | 4360 |
| smp-clone-private-read-256 | ns/256pages | ns | 25 | 735875 | 739562 | 773956 | 793312 | 746372 | 16006 |
| single-clone-shared-fault-64 | ns/64pages | ns | 25 | 392000 | 396000 | 406600 | 410000 | 398600 | 5180 |
| smp-clone-shared-fault-64 | ns/64pages | ns | 25 | 451250 | 459250 | 473700 | 956000 | 480450 | 99362 |
| smp-private-tree-fault-64 | ns/64pages | ns | 25 | 140500 | 142250 | 145650 | 148750 | 142750 | 2032 |
| single-clone-lifecycle | ns/pair | ns | 25 | 9750 | 10500 | 11250 | 12250 | 10530 | 685.9 |
| smp-clone-lifecycle | ns/pair | ns | 25 | 10625 | 11250 | 11925 | 12437 | 11372 | 464.0 |

### The original baseline against rerun 1

Same kernel code, nine days apart:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 5.00 | 9.00 | 0.56x (within noise) | +80.0% |
| sparse-16m-destroy | us/op | us | 6.00 | 12.0 | 0.50x | +100.0% |
| sparse-64m-destroy | us/op | us | 5.00 | 11.0 | 0.45x | +120.0% |
| dense-256-destroy | us/op | us | 29.0 | 31.0 | 0.94x (within noise) | +6.9% |
| single-clone-private-read-256 | ns/256pages | ns | 658375 | 590625 | 1.11x | -10.3% |
| smp-clone-private-read-256 | ns/256pages | ns | 776187 | 640218 | 1.21x | -17.5% |
| single-clone-shared-fault-64 | ns/64pages | ns | 413000 | 407000 | 1.01x (within noise) | -1.5% |
| smp-clone-shared-fault-64 | ns/64pages | ns | 1606000 | 472000 | 3.40x | -70.6% |
| single-clone-lifecycle | ns/pair | ns | 10000 | 10250 | 0.98x (within noise) | +2.5% |
| smp-clone-lifecycle | ns/pair | ns | 13000 | 11937 | 1.09x (within noise) | -8.2% |

### What the samples say

- **The 2026-12-07 shared-fault number does not reproduce.** The same unmodified code gave a median of 1,606,000 ns then, and 472,000 ns and 459,250 ns now. The case is bimodal: its minimum has always been near 460,000 ns and the slow rounds are the ones that went to 1.2 to 2.2 ms. The median depends on how many of the 25 rounds were slow, so it moves with what else the host is doing. A stage must be compared with a baseline taken in the same session as the stage, not with `baseline.csv`.
- **When the shared case is fast it is serial.** Its best rounds (457,750 and 451,250 ns) and its second-run median (459,250 ns) sit at 1.1 to 1.2 times the single-CPU case (407,000 and 396,000 ns): four CPUs do the work at about the rate of one. The tree's one mutex covers a whole fault, so the CPUs take turns.
- **The slow rounds are worse than serial.** A round at 1.2 to 1.9 ms costs 3 to 4.5 times what one CPU does alone. That is the lock being slept on and woken, not just waited for. This is the tail a per-node lock is sure to remove.
- **The private-tree case is tight and close to ideal.** Medians 144,500 and 142,250 ns, standard deviation 4,590 and 2,032 ns, against 407,000 and 396,000 ns for one CPU: 0.35 to 0.36 of the single-CPU cost where perfect scaling is 0.25. So the four CPUs give about 2.8 CPUs' worth of throughput, and the 0.1 that is missing is the machine (the allocator, TLB shootdowns and, under QEMU, how the vCPUs are scheduled).

### The ceiling

| | median | p90 | against the private-tree case |
|---|---|---|---|
| `smp-clone-shared-fault-64`, rerun 1 | 472,000 ns | 1,201,150 ns | 3.3x median, 8.3x p90 |
| `smp-clone-shared-fault-64`, rerun 2 | 459,250 ns | 473,700 ns | 3.2x median, 3.3x p90 |
| `smp-private-tree-fault-64`, rerun 1 | 144,500 ns | 147,150 ns | 1x |
| `smp-private-tree-fault-64`, rerun 2 | 142,250 ns | 145,650 ns | 1x |

A per-node lock can at best take the shared case from about 460,000 ns to about 143,000 ns, 3.2 times, and it removes the tail on the way. It will not reach it: the four leaves of one origin still meet at their hidden node, where each copy-on-write fork reads the hidden node's page and changes its share count under that node's lock. How much of a fault is done under that lock is not measured yet. The gain is somewhere between 1 and 3.2 times at the median; the tail is the part that is certain.

## Stages

None. Step 3 of the plan (the per-node lock) has not been started.

## Conclusion

Interim. The ceiling for the shared-fault case is 3.2 times at the median, on QEMU.

The other two SMP cases are serial too: `smp-clone-private-read-256` costs 1.1 to 1.3 times its single-CPU case and `smp-clone-lifecycle` 1.1 to 1.2 times, where perfect scaling is 0.25. Four CPUs reading four disjoint private leaves do no more than one. Their ceiling was not measured, since they have no private-tree variant, so what a per-node lock can do for them is not known.
