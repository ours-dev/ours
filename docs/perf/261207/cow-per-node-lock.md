# cow-per-node-lock: performance report

**Date**: 2026-12-07
**Status**: Done

## Question

Every `VmCowPages` node of a COW clone tree takes one mutex, `HierarchyState::m_lock`, so four CPUs faulting on four different clones of one origin queue for the same lock (`.agents/tasks/archive/2612/cow-per-node-lock/PLAN.md`, driven by the review comment on `vm_cow_pages.hpp:426-427`). The user approved option B on 2026-12-07: a per-node `lockdep::Lock<sync::Mutex>` with a lock order. Step 3 of the plan is a large change, so on 2026-12-13 the user asked for the best a per-node lock could reach to be measured first. How much faster could `smp-clone-shared-fault-64` get, at most?

## Method

- **Machine and build**: QEMU `x86-64` (`tcg`), 4 CPUs, `out/cleanup` `dbg.1` image (`kernel.dev.dbg_1.obi`), tree at `ae73dff5c` plus the new case. Not a hardware number: QEMU's vCPU scheduling and TLB are not a real machine's.
- **Command**: `python3 scripts/kshell_run.py --out out/cleanup "log verb=level level=info" "cowclone.bench csv samples=25"`.
- **Metrics**: `n = 25` measured rounds per case after 3 warm-up rounds. A `single-*` case is one CPU doing the work. A `smp-*` case is the wall time of a round in which all four CPUs do that work, divided by four, so it is the cost per unit of work of the whole machine: four CPUs that scale perfectly read a quarter of the `single-*` number, and four CPUs that serialise read the same number.
- **The new case** `smp-private-tree-fault-64` is `smp-clone-shared-fault-64` with an origin, a permanent sibling clone and so a hidden node, a tree mutex and a set of pages for each CPU. Nothing is shared between the CPUs but the machine: the frame allocator, TLB shootdowns, the page queues. It is the floor under any redesign of the tree lock: a per-node lock cannot do better than a workload in which no two CPUs meet at a node.
- **Raw samples**:
  - `docs/perf/261207/cow-per-node-lock/baseline.csv`: 2026-12-07, before the new case existed, 10 cases.
  - `docs/perf/261207/cow-per-node-lock/baseline-rerun-1.csv` and `baseline-rerun-2.csv`: 2026-12-13, the same kernel code, the same command, with the new case, 11 cases each.
  - `docs/perf/261207/cow-per-node-lock/h-section-probe-1.csv` and `h-section-probe-2.csv`: the same command with the probe in `h-section-probe.patch` applied (`git apply`), which adds rows named `<case>/probe`. Probed timings are not comparable with the unprobed ones.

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

A per-node lock can at best take the shared case from about 460,000 ns to about 143,000 ns, 3.2 times, and it removes the tail on the way. It will not reach it for free: the four leaves of one origin still meet at their hidden node, where each copy-on-write fork reads the hidden node's page and changes its share count under that node's lock. The next section measures how much of a fault that is.

### How much of a fault is done under the hidden node's lock

A fault on a leaf takes the hidden node's lock for whatever it reads or changes there. The probe in `h-section-probe.patch` times, with the processor's time-stamp counter, the parts of a copy-on-write fault that touch the hidden node's page:

- **find-up**: `find_content()` from the moment it leaves the leaf for its parent. This is the lookup in the hidden node's page list.
- **copy**: the `memcpy` of the page's 4 KiB and the `drop_share()` of its share count (or, for the last viewer, taking the page). This is the least a per-node design must do under the hidden node's lock.
- **cow**: all of `cow_page()`: the copy, and also the allocation of the new frame, its insertion into the leaf's page list, its filing on a page queue and the unmapping of the old entry. A design that simply holds the hidden node's lock across the call pays this.

A probe scope costs 97 to 99 ns on the wall and reads 23 to 26 ns of itself (`probe-calibration` in the samples); the numbers below have those taken out. The probe adds 4 to 8% to a round (441,000 and 415,000 ns against 407,000 and 396,000 ns unprobed), so the shares are taken from the probed round and applied to the unprobed one. A first attempt timed with `SteadyClock::now()` and was thrown away: its step is 1 us and a read costs about 1 us under QEMU, more than the regions it timed.

One CPU, medians of 25 rounds of `single-clone-shared-fault-64` (`h-section-probe-1.csv`, `h-section-probe-2.csv`):

| | run 1 | run 2 |
|---|---|---|
| round (probed) | 441,000 ns | 415,000 ns |
| find-up | 1,677 ns | 3,062 ns |
| copy | 139,815 ns | 128,187 ns |
| cow (all of `cow_page()`) | 288,301 ns | 270,859 ns |
| copy + find-up, share of the round | 32.1% | 31.6% |
| cow + find-up, share of the round | 65.8% | 66.0% |

What the table says:

- **The lookup is nothing.** Walking up to the hidden node's page list costs 0.4 to 0.7% of a round. Read faults, which do only that, do not meet at the hidden node in any way that matters.
- **The copy is a third of the round.** 128 scopes are 64 copies and 64 share-count drops, so a copy of 4 KiB costs about 2.2 us here, 1.9 GB/s. QEMU's `memcpy` is far slower than a processor's, so this share is large because of the machine. It is the number to doubt first.
- **`cow_page()` is two thirds.** Allocation, the insertion into the leaf's list, the page queues and the unmap are most of the rest, and none of them needs the hidden node.

Under four CPUs (`smp-private-tree-fault-64`, probed) the same copy costs 171,000 to 173,000 ns a round per CPU, 1.2 to 1.4 times the one-CPU number, and the lookup 44,000 to 45,000 ns, 15 to 26 times. The cause was not looked into; a guess is that the pages and the tree that were built by one CPU are now read by four. Neither moves the conclusion below.

### What that does to the ceiling

Each of the four CPUs needs the hidden node's lock for its share of the round, and the locks of the four are taken one after the other. So the wall time of a round is at least four times the time one CPU spends under the lock, and the `smp-*` metric, which divides the wall time by four, is at least that time itself. It is also at least what the private-tree case costs, the machine's floor. Taking the shares above at the unprobed one-CPU round:

| what the design holds the hidden node's lock for | time under the lock, per round | the metric cannot be below | at most, against the shared case (472,000 and 459,250 ns) |
|---|---|---|---|
| the copy and the share count only | 125,000 to 131,000 ns | 142,000 to 145,000 ns, the floor: the lock does not bind | 3.2 to 3.3 times |
| all of `cow_page()` | 261,000 to 268,000 ns | 261,000 to 268,000 ns | 1.76 times |

The first row needs `cow_page()` to be taken apart: allocate the frame under the leaf's lock, take the hidden node's lock for the copy and the count, let it go, then insert and file the page and unmap. With four CPUs the copy time under the lock is 157,000 to 176,000 ns, which is as long as the floor (142,000 to 145,000 ns unprobed, 180,000 probed): the lock would be nearly saturated and the result would sit at the floor, not below it. The second row is what holding the lock across `cow_page()` as it is written gives.

These are bounds, not predictions: they leave out the cost of handing a lock from one CPU to another, and the hold times are QEMU's.

## Stages

None. Step 3 of the plan (the per-node lock) has not been started.

## Conclusion

Interim. The ceiling for the shared-fault case is 3.2 times at the median, on QEMU, and it needs the hidden node's lock held for the copy and the share count only. Held across all of `cow_page()` it is 1.76 times. Which of the two the per-node lock gets is a design decision, and the plan's step 3 does not make it yet.

The other two SMP cases are serial too: `smp-clone-private-read-256` costs 1.1 to 1.3 times its single-CPU case and `smp-clone-lifecycle` 1.1 to 1.2 times, where perfect scaling is 0.25. Four CPUs reading four disjoint private leaves do no more than one. Their ceiling was not measured, since they have no private-tree variant, so what a per-node lock can do for them is not known.

The lock was split per node on 2026-12-14; what it gained and lost is in `docs/perf/261214/cow-lock-granularity.md`.
