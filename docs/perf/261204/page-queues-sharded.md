# page-queues-sharded: performance report

**Date**: 2026-12-04
**Status**: Done

## Question
Earlier `aspacefault.bench` runs (see `docs/perf/261130/page-fault-ptlock.md`) revealed a ~10x SMP latency cliff between resident faults (`smp-fault-resident-pt`: ~5.3 us/fault, stddev ~0.5 us) and fresh zero-fork faults (`smp-fault-split-pt`: ~52.6 us/fault, stddev ~20.1 us). Every fresh page fault called `PageQueues::set_anonymous_zero_fork()` under one global sleepable `sync::Mutex m_lock` per `PmNode`, causing contending CPUs to park and reschedule on a ~20 ns list insertion. How much SMP and single-CPU fault throughput does sharding `PageQueues` into cache-line-aligned per-CPU shards guarded by short spinlocks gain?

## Method
- **Machine and build:** QEMU x86-64 (`tcg`, SMP) running the `dbg.1` kernel image built from `out/mm-oop-review`. Marked as emulated numbers, not target hardware numbers.
- **Benchmarks:** `benches/kernel/mm/aspace_fault_bench.cpp` (`aspacefault.bench`) and `benches/kernel/mm/page_queues_bench.cpp` (`pagequeues.bench`), linked into `//benches/kernel:commands`.
- **Cases:**
  - `single-fault-64`, `single-absent-64`: 1 CPU faulting 64 fresh pages (`ns/fault`).
  - `smp-fault-disjoint-vmos`, `smp-fault-split-pt`: all online CPUs concurrently faulting 64 fresh pages each in disjoint VMOs (`ns/fault`).
  - `smp-fault-resident-pt`: all online CPUs concurrently faulting 64 pre-committed pages (`ns/fault`, reference ceiling without `PageQueues` enqueue).
  - `smp-find-mapping`: all online CPUs running 2000 `find_mapping()` lookups (`ns/lookup`).
  - `harvest-2m-leaf`, `mark-accessed-512-cold`, `mark-accessed-512-hot`, `rotate-fold-2048`: `pagequeues.bench` aging/harvest regression checks.
- **Samples:** 3 untimed warm-up rounds followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261204/page-queues-sharded/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "aspacefault.bench csv samples=25" "pagequeues.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261204/page-queues-sharded/baseline.csv` (at `cd297c79`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 25 | 10468 | 11828 | 16818 | 92843 | 15777 | 16206 |
| single-absent-64 | ns/fault | ns | 25 | 9656 | 9906 | 10400 | 11312 | 10011 | 354.2 |
| smp-fault-disjoint-vmos | ns/fault | ns | 25 | 13777 | 40855 | 66739 | 74320 | 40369 | 21777 |
| smp-fault-split-pt | ns/fault | ns | 25 | 14816 | 52601 | 65602 | 68343 | 44673 | 20136 |
| smp-fault-resident-pt | ns/fault | ns | 25 | 4894 | 5351 | 6009 | 7023 | 5469 | 475.1 |
| smp-find-mapping | ns/lookup | ns | 25 | 252.0 | 288.0 | 315.4 | 323.0 | 289.4 | 18.0 |
| harvest-2m-leaf | ns/leaf | ns | 25 | 16000 | 18000 | 20825 | 23125 | 18225 | 1921 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 14600 | 16000 | 12760 | 1422 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 11600 | 12000 | 9960 | 978.1 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 160000 | 176000 | 198200 | 247000 | 180120 | 18116 |

Under a single global `sync::Mutex`, `smp-fault-split-pt` is 9.8x slower than `smp-fault-resident-pt` (52,601 ns vs 5,351 ns) and suffers 20,136 ns stddev from repeated mutex parking/rescheduling across CPUs.

## Stages

### Stage 1: cache-line-aligned per-CPU `PageQueues::Shard` array with `SpinLock` + `IrqSave` and `VmmBody::list_shard_plus_one`
- **Commit:** `PageQueues` per-CPU sharding commit.
- **Decision and prediction:** Replace the single `PageQueues::m_lock` + `m_queues` + `m_sizes` with `std::array<Shard, NUM_SHARDS>` (`NUM_SHARDS = min(MAX_CPU, 64)`, each 64-byte cache-line aligned with its own `sync::SpinLock`, `queues`, and `sizes`). Record each filed page's shard in `page::VmmBody::list_shard_plus_one` (using existing padding before `logical_queue`, zero size increase); newly filed pages go to the local CPU's shard, while moves/owner updates/removals stay on the page's recorded shard under a single shard lock. Make `m_lrugen` and `m_mrugen` atomic (written only under `m_aging_lock`, `m_lrugen` stored before `m_mrugen` on full-ring drain), bound shard spinlock holds to `RECONCILE_BATCH_SIZE = 64`, and round-robin reclaim/zero-dedup scans across non-empty shards. Expect `smp-fault-split-pt` and `smp-fault-disjoint-vmos` to collapse down near `smp-fault-resident-pt` (~5–6 us/fault) with drastically lower variance and zero regression on `pagequeues.bench`.
- **Samples:** `docs/perf/261204/page-queues-sharded/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 25 | 6781 | 7671 | 10240 | 130500 | 16230 | 29583 |
| single-absent-64 | ns/fault | ns | 25 | 6421 | 6640 | 7000 | 7265 | 6671 | 230.2 |
| smp-fault-disjoint-vmos | ns/fault | ns | 25 | 5546 | 6023 | 6265 | 13675 | 6400 | 1649 |
| smp-fault-split-pt | ns/fault | ns | 25 | 5402 | 5839 | 6034 | 8628 | 5898 | 614.0 |
| smp-fault-resident-pt | ns/fault | ns | 25 | 4539 | 4972 | 5162 | 5312 | 4970 | 163.9 |
| smp-find-mapping | ns/lookup | ns | 25 | 241.0 | 264.0 | 275.6 | 285.0 | 263.0 | 11.0 |
| harvest-2m-leaf | ns/leaf | ns | 25 | 14750 | 16125 | 19050 | 22250 | 16810 | 1837 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 13000 | 19000 | 12320 | 1600 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 10000 | 11000 | 9920 | 400.0 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 109000 | 119000 | 126600 | 129000 | 118840 | 5921 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 11828 | 7671 | 1.54x (within noise) | -35.1% |
| single-absent-64 | ns/fault | ns | 9906 | 6640 | 1.49x | -33.0% |
| smp-fault-disjoint-vmos | ns/fault | ns | 40855 | 6023 | 6.78x | -85.3% |
| smp-fault-split-pt | ns/fault | ns | 52601 | 5839 | 9.01x | -88.9% |
| smp-fault-resident-pt | ns/fault | ns | 5351 | 4972 | 1.08x (within noise) | -7.1% |
| smp-find-mapping | ns/lookup | ns | 288.0 | 264.0 | 1.09x (within noise) | -8.3% |
| harvest-2m-leaf | ns/leaf | ns | 18000 | 16125 | 1.12x (within noise) | -10.4% |
| mark-accessed-512-cold | ns/512pages | ns | 12000 | 12000 | 1.00x (within noise) | +0.0% |
| mark-accessed-512-hot | ns/512pages | ns | 10000 | 10000 | 1.00x (within noise) | +0.0% |
| rotate-fold-2048 | ns/rotate | ns | 176000 | 119000 | 1.48x | -32.4% |

## Conclusion
Sharding `PageQueues` per CPU completely eliminated the SMP fresh-page fault bottleneck: `smp-fault-split-pt` dropped from 52,601 ns to 5,839 ns (**9.01x faster, -88.9%**, with stddev collapsing 32.8x from 20,136 ns to 614.0 ns), `smp-fault-disjoint-vmos` dropped from 40,855 ns to 6,023 ns (**6.78x faster, -85.3%**), `single-absent-64` dropped from 9,906 ns to 6,640 ns (**1.49x faster, -33.0%**), and `rotate-fold-2048` dropped from 176,000 ns to 119,000 ns (**1.48x faster, -32.4%**). Fresh SMP faults (`5,839 ns`) now scale faster than single-CPU faults (`6,640 ns`) and sit within 867 ns of resident faults (`4,972 ns`).
