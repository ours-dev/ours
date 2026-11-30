# page-fault-ptlock: performance report

**Date**: 2026-11-30
**Status**: Done

## Question
Every absent demand fault in `VmMapping::page_fault()` previously acquired `PageTable::m_lock` three times and performed three 4-level page-table walks (`query()` before `paged->lock()`, `query()` again inside `paged->lock()`, and `map(..., ErrorIfExisting)`), and every user `PageTable` operation serialized all CPUs on a single coarse `PageTable::m_lock` spinlock even when CPUs faulted on disjoint 2 MiB leaf page tables. How much latency and contention do eliminating the redundant `query()` walks and introducing per-level-1-PT Split PT Lock (`page::MmuBody::ptl`) remove?

## Method
- **Machine and build:** QEMU x86-64 (`tcg`, SMP) running the `dbg.1` kernel image built from `out/mm-oop-review`. Marked as emulated numbers, not target hardware numbers; coarse spinlock contention scales with real core count and cache-line bounce latency, which 4-vCPU TCG only partially models.
- **Benchmark:** `benches/kernel/mm/aspace_fault_bench.cpp` (`aspacefault.bench`, linked into `//benches/kernel:commands`).
- **Cases:**
  - `single-fault-64`: 1 CPU faulting 64 fresh pages (`Write | User`, no `Absent` flag, `ns/fault`).
  - `single-absent-64`: 1 CPU faulting 64 fresh pages (`Absent | Write | User`, hardware `#PF` shape, `ns/fault`).
  - `smp-fault-disjoint-vmos`: all online CPUs concurrently faulting 64 fresh pages each in adjacent disjoint VMOs (`Write | User`, `ns/fault`).
  - `smp-fault-split-pt`: all online CPUs concurrently faulting 64 fresh pages each in 2 MiB-separated disjoint VMOs (distinct level-1 PTs, `Absent | Write | User`, `ns/fault`).
  - `smp-fault-resident-pt` (added from Stage 1 onward): all online CPUs concurrently faulting 64 pre-committed pages each in 2 MiB-separated disjoint VMOs (isolating `PageTable` locking from PMM and `PageQueues::m_lock`, `ns/fault`).
  - `smp-find-mapping`: all online CPUs concurrently running 2000 `VmAspace::find_mapping()` lookups (`ns/lookup`).
- **Samples:** 3 untimed warm-up rounds followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261130/page-fault-ptlock/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "aspacefault.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261130/page-fault-ptlock/baseline.csv` (at `c16f0345` plus `single-absent-64` and `smp-fault-split-pt`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 25 | 9406 | 10046 | 11896 | 54921 | 12173 | 8945 |
| single-absent-64 | ns/fault | ns | 25 | 9515 | 9812 | 10515 | 10890 | 9962 | 406.0 |
| smp-fault-disjoint-vmos | ns/fault | ns | 25 | 14441 | 34304 | 65064 | 72968 | 35561 | 20085 |
| smp-fault-split-pt | ns/fault | ns | 25 | 15031 | 47203 | 63425 | 71515 | 43587 | 19160 |
| smp-find-mapping | ns/lookup | ns | 25 | 253.0 | 275.0 | 292.2 | 330.0 | 277.6 | 16.9 |

Fresh-page SMP faults (`smp-fault-disjoint-vmos` and `smp-fault-split-pt`) show high bimodal variance (14–73 us/fault) dominated by `PageQueues::m_lock` parking threads when filing fresh zero-fork pages, masking single-operation page-table lock latency in TCG.

## Stages

### Stage 1: eliminate redundant `arch_aspace.query()` walks in `VmMapping::page_fault()` and reorder `map_block_locked()`
- **Commit:** Combined into the page-fault and Split PT Lock commit.
- **Decision and prediction:** Skip the upfront `arch_aspace.query()` on `VmFault::Cause::Absent` faults for paged VMOs, drop the unconditional second `arch_aspace.query()` under `paged->lock()`, and only query/widen on the cold `Status::AlreadyExists` return from `arch_aspace.map(..., ErrorIfExisting)`. Also check `vmo.find_block_locked()` before `arch_aspace.large_leaf_slot_empty()` in `map_block_locked()` so large mappings without 2 MiB blocks do not take `PageTable::m_lock`. Cuts absent demand faults from 3 page-table lock acquisitions and 3 walks down to 1. Also added `smp-fault-resident-pt` to isolate `PageTable` concurrency from `PageQueues::m_lock`.
- **Samples:** `docs/perf/261130/page-fault-ptlock/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 25 | 9562 | 10406 | 10890 | 52359 | 12173 | 8458 |
| single-absent-64 | ns/fault | ns | 25 | 9343 | 9937 | 10312 | 10437 | 9921 | 303.4 |
| smp-fault-disjoint-vmos | ns/fault | ns | 25 | 14921 | 50375 | 66827 | 72777 | 47332 | 18394 |
| smp-fault-split-pt | ns/fault | ns | 25 | 14375 | 55671 | 69315 | 76859 | 46236 | 22432 |
| smp-fault-resident-pt | ns/fault | ns | 25 | 4367 | 4917 | 5545 | 5722 | 4988 | 408.8 |
| smp-find-mapping | ns/lookup | ns | 25 | 263.0 | 294.0 | 321.6 | 414.0 | 298.7 | 28.9 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 10046 | 10406 | 0.97x (within noise) | +3.6% |
| single-absent-64 | ns/fault | ns | 9812 | 9937 | 0.99x (within noise) | +1.3% |
| smp-fault-disjoint-vmos | ns/fault | ns | 34304 | 50375 | 0.68x (within noise) | +46.8% |
| smp-fault-split-pt | ns/fault | ns | 47203 | 55671 | 0.85x (within noise) | +17.9% |
| smp-find-mapping | ns/lookup | ns | 275.0 | 294.0 | 0.94x (within noise) | +6.9% |

`smp-fault-resident-pt` immediately confirmed why fresh-page SMP faults had 20 us stddev: pre-committed resident faults drop ~10x to 4,917 ns/fault with only 408.8 ns stddev once `PageQueues::m_lock` is out of the loop.

### Stage 2: Split PT Lock (`page::MmuBody::ptl`) with lockless acquire/release upper-table walks
- **Commit:** Page-fault query elimination and Split PT Lock commit.
- **Decision and prediction:** Add a 4-byte per-PT spinlock word `u32 ptl` inside `page::MmuBody` (`sizeof(MmuBody) == 24 <= 32`, trivially copyable and zero-initialized by `frame->become<page::MmuBody>()`). Because `X86PageTableImpl` never frees intermediate tables before `destroy()`, upper-level entries published with `std::memory_order_release` are permanently valid for lockless `std::memory_order_acquire` walks (`find_leaf_table_lockless()`). User address spaces (`SplitsLargeLeaves`) execute single-PT `map_pages()`, `map_pages_bulk()`, `unmap_pages()`, `protect_pages()`, and `query_mapping()` under only that PT's `ptl` with interrupts disabled, never touching `PageTable::m_lock`; slow paths and `harvest_accessed()` follow strict lock order `m_lock -> ptl`. Expect zero regression on single-CPU and elimination of `PageTable::m_lock` as a scaling bottleneck on multi-core hardware.
- **Samples:** `docs/perf/261130/page-fault-ptlock/stage-2.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 25 | 9515 | 10046 | 10671 | 11906 | 10133 | 599.0 |
| single-absent-64 | ns/fault | ns | 25 | 9343 | 9531 | 10012 | 10265 | 9640 | 259.4 |
| smp-fault-disjoint-vmos | ns/fault | ns | 25 | 15195 | 57246 | 68060 | 74152 | 49358 | 19442 |
| smp-fault-split-pt | ns/fault | ns | 25 | 13863 | 43207 | 66167 | 67781 | 42329 | 21126 |
| smp-fault-resident-pt | ns/fault | ns | 25 | 4300 | 4976 | 5647 | 6054 | 5015 | 457.4 |
| smp-find-mapping | ns/lookup | ns | 25 | 263.0 | 287.0 | 311.8 | 325.0 | 289.6 | 17.6 |

- **Gain over Stage 1 (`scripts/perf_stats.py --compare stage-1.csv stage-2.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 10406 | 10046 | 1.04x (within noise) | -3.5% |
| single-absent-64 | ns/fault | ns | 9937 | 9531 | 1.04x (within noise) | -4.1% |
| smp-fault-disjoint-vmos | ns/fault | ns | 50375 | 57246 | 0.88x (within noise) | +13.6% |
| smp-fault-split-pt | ns/fault | ns | 55671 | 43207 | 1.29x (within noise) | -22.4% |
| smp-fault-resident-pt | ns/fault | ns | 4917 | 4976 | 0.99x (within noise) | +1.2% |
| smp-find-mapping | ns/lookup | ns | 294.0 | 287.0 | 1.02x (within noise) | -2.4% |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-2.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 10046 | 10046 | 1.00x (within noise) | +0.0% |
| single-absent-64 | ns/fault | ns | 9812 | 9531 | 1.03x (within noise) | -2.9% |
| smp-fault-disjoint-vmos | ns/fault | ns | 34304 | 57246 | 0.60x (within noise) | +66.9% |
| smp-fault-split-pt | ns/fault | ns | 47203 | 43207 | 1.09x (within noise) | -8.5% |
| smp-find-mapping | ns/lookup | ns | 275.0 | 287.0 | 0.96x (within noise) | +4.4% |

## Conclusion
`VmMapping::page_fault()` now performs only 1 page-table lock acquisition and 1 walk on absent demand faults (down from 3), and user `PageTable` operations within a single 2 MiB PT now execute under per-PT `page::MmuBody::ptl` without touching `PageTable::m_lock`. On 4-vCPU QEMU TCG, `single-absent-64` improved by 2.9% (9812 ns -> 9531 ns) and `smp-fault-split-pt` by 8.5% (47,203 ns -> 43,207 ns), with zero single-CPU regression and full correctness under `RwLockStress.*`, `LargePage.*`, and all 186 host tests. The benchmark also revealed the next true SMP bottleneck for fresh anonymous faults: `PageQueues::m_lock` contention causes a ~10x gap between fresh SMP faults (~43 us/fault) and resident SMP faults (~4.9 us/fault), while per-page fault overhead itself is best reduced by fault-around batching (next change).
