# page-reclaim: performance report

**Date**: 2026-12-07
**Status**: Done

## Question

`PageQueues::reclaim()` and `PageQueues::dedup_zero_pages()` (`docs/repairs/261030/mm.md` item 2, driven by `MemoryReclaimer::walk()`) previously evicted and deduplicated pages strictly one 4 KiB page at a time:
- Every page entered `shard.lock`, called `Arc<VmCowPages>::try_adopt()`, rotated the shard cursor, acquired `VmCowPages::m_lock`, re-acquired `shard.lock` in `PageQueues::remove()`, and called `free_frames(page)` (running `observe_pressure()` once per frame).
- Every `range_change_locked(offset, PAGE_SIZE, ...)` call constructed and immediately flushed a 1-page `TlbShootdownBatch`, turning `64` mapped pager evictions into `64` separate 4-level page-table walks and `64` cross-CPU TLB shootdown IPI barriers (`1.983 ms` median).
- `VmCowPages::dedup_zero_page()` issued **two** page-table walks and **two** cross-CPU TLB shootdown IPI barriers per page (`RangeOp::RemoveWrite`, rescan, `RangeOp::Unmap` -> `128` IPI barriers and `4.095 ms` median for `64` mapped zero pages) and rescanned all 4 KiB a second time even when the VMO had zero mappings (`371 us` unmapped).

The user selected **Option A** (`按最优方案走`, 2026-12-07), split into two stages:

1. **Stage 1**: Isolate up to `RECLAIM_BATCH_SIZE = 32` pages (matched to `TlbShootdownBatch::SINGLE_PAGE_FLUSH_CEILING` so every flush uses targeted `invlpg` rather than promoting to a full-aspace `%cr3` reload) belonging to one live `VmCowPages` owner under a single `shard.lock` hold, coalesce contiguous `PgOff` runs across the batch into one `TlbShootdownBatch` under a single `VmCowPages::m_lock` hold, and release evicted pages via `PageQueues::remove_batch()` and `free_frames(&free_list)`.
2. **Stage 2**: Replace two-phase `RemoveWrite + flush -> rescan -> Unmap + flush` in `VmCowPages::dedup_zero_pages()` (and `dedup_zero_page()`) with single-phase `scan #1 -> batched Unmap + flush -> (if mapped) scan #2`, retaining any page written right before `Unmap` in `m_pages` on `PageKind::Anonymous` and skipping the second 4 KiB scan completely when no view over the node has mappings.

## Method

- **Machine & Build**: QEMU `x86-64` (`tcg`, default `CPU=Nehalem`, 4 CPUs), `out/mm-oop-review` `dbg.1` image (`kernel.dev.dbg_1.obi`), runtime log floor raised via `log verb=level level=info` before running `pagequeues.bench`.
- **Benchmark & Command**: `benches/kernel/mm/page_queues_bench.cpp` (extended in `fa4712e4`), invoked via:
  `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pagequeues.bench csv samples=25"`
- **Metrics** (`n = 25` measured rounds per case after 1 warm-up round; all `bench::Needs::AnyMachine`, noting that emulated timings do not include hardware TLB-refill stall penalties on peer CPUs):
  - `reclaim-4k-unmapped-64` (`ns/64pages`): `PageQueues::reclaim(64)` evicting `64` supplied `PageKind::Reclaimable` pages from an unmapped `PageSource`-backed VMO.
  - `reclaim-4k-mapped-64` (`ns/64pages`): `PageQueues::reclaim(64)` evicting `64` supplied `PageKind::Reclaimable` pages faulted read-only into a user `VmAspace` active across all `4` online CPUs (`HarvestPeerGroup`).
  - `dedup-zero-unmapped-64` (`ns/64pages`): `PageQueues::dedup_zero_pages(64)` deduplicating `64` committed zero-fork pages of an unmapped anonymous VMO into `ZeroMarker`s.
  - `dedup-zero-mapped-64` (`ns/64pages`): `PageQueues::dedup_zero_pages(64)` deduplicating `64` zero-fork pages faulted writable into a user `VmAspace` active across all `4` online CPUs (`HarvestPeerGroup`).
  - Existing `harvest-2m-leaf`, `mark-accessed-512-{cold,hot}`, `rotate-fold-2048`, and `harvest-4k-{anon-512,reclaim-512,reclaim-sparse-4,idle-512}` cases recorded alongside to guard against regressions.
- **Raw Samples**:
  - `docs/perf/261207/page-reclaim/baseline.csv` (`300` rows, `12` metrics × `25` samples)
  - `docs/perf/261207/page-reclaim/stage-1.csv` (`300` rows, `12` metrics × `25` samples)
  - `docs/perf/261207/page-reclaim/stage-2.csv` (`300` rows, `12` metrics × `25` samples)

## Baseline

Measured at `fa4712e4` (`docs/perf/261207/page-reclaim/baseline.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 625.0 | 750.0 | 1575 | 9125 | 1290 | 1672 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 12000 | 14000 | 11760 | 663.3 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 10000 | 11000 | 9800 | 500.0 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 37000 | 44000 | 50200 | 63000 | 44640 | 5765 |
| harvest-4k-anon-512 | ns/harvest | ns | 25 | 4000 | 8000 | 14000 | 21000 | 9120 | 4409 |
| harvest-4k-reclaim-512 | ns/harvest | ns | 25 | 101000 | 124000 | 149800 | 217000 | 125440 | 25277 |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 25 | 36000 | 54000 | 66600 | 83000 | 54600 | 11106 |
| harvest-4k-idle-512 | ns/harvest | ns | 25 | 4000 | 7000 | 17000 | 42000 | 9760 | 8017 |
| reclaim-4k-unmapped-64 | ns/64pages | ns | 25 | 184000 | 188000 | 211200 | 249000 | 193720 | 15109 |
| reclaim-4k-mapped-64 | ns/64pages | ns | 25 | 1710000 | 1983000 | 2201000 | 2322000 | 2008800 | 144164 |
| dedup-zero-unmapped-64 | ns/64pages | ns | 25 | 356000 | 371000 | 395400 | 427000 | 373440 | 17429 |
| dedup-zero-mapped-64 | ns/64pages | ns | 25 | 3745000 | 4095000 | 4736800 | 6065000 | 4223560 | 493358 |

Cross-CPU per-page TLB shootdowns dominated mapped reclamation (`1.983 ms` vs `188 us` unmapped, `10.5x` overhead), and `dedup-zero-mapped-64` (`4.095 ms`) cost almost exactly `2x` `reclaim-4k-mapped-64` (`2.06x`) due to `RemoveWrite` + `Unmap` double shootdowns plus double 4 KiB zero scans.

## Stages

### Stage 1: Batch queue isolation, page-table invalidation, and frame release by `VmCowPages` owner

- **Commit**: `e0620420` (`perf(mm): batch page eviction and zero-page dedup by VmCowPages owner`)
- **Decision & prediction**: User approved Option A (`按最优方案走`); no separate numerical prediction recorded.
- **Statistics** (`docs/perf/261207/page-reclaim/stage-1.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 625.0 | 875.0 | 1825 | 9375 | 1325 | 1723 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 14200 | 17000 | 12480 | 1475 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 11000 | 13000 | 10440 | 916.5 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 38000 | 39000 | 49000 | 56000 | 41480 | 5009 |
| harvest-4k-anon-512 | ns/harvest | ns | 25 | 5000 | 8000 | 17600 | 29000 | 10640 | 5663 |
| harvest-4k-reclaim-512 | ns/harvest | ns | 25 | 95000 | 124000 | 156000 | 168000 | 126600 | 20031 |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 25 | 35000 | 56000 | 70200 | 77000 | 55520 | 11237 |
| harvest-4k-idle-512 | ns/harvest | ns | 25 | 4000 | 7000 | 13600 | 17000 | 8440 | 3548 |
| reclaim-4k-unmapped-64 | ns/64pages | ns | 25 | 63000 | 67000 | 72000 | 76000 | 68520 | 2960 |
| reclaim-4k-mapped-64 | ns/64pages | ns | 25 | 111000 | 136000 | 154600 | 214000 | 138960 | 20647 |
| dedup-zero-unmapped-64 | ns/64pages | ns | 25 | 268000 | 281000 | 286600 | 330000 | 283720 | 10597 |
| dedup-zero-mapped-64 | ns/64pages | ns | 25 | 371000 | 417000 | 427200 | 503000 | 416680 | 26286 |

- **Gain over baseline** (`python3 scripts/perf_stats.py --compare baseline.csv stage-1.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 750.0 | 875.0 | 0.86x (within noise) | +16.7% |
| mark-accessed-512-cold | ns/512pages | ns | 12000 | 12000 | 1.00x (within noise) | +0.0% |
| mark-accessed-512-hot | ns/512pages | ns | 10000 | 10000 | 1.00x (within noise) | +0.0% |
| rotate-fold-2048 | ns/rotate | ns | 44000 | 39000 | 1.13x (within noise) | -11.4% |
| harvest-4k-anon-512 | ns/harvest | ns | 8000 | 8000 | 1.00x (within noise) | +0.0% |
| harvest-4k-reclaim-512 | ns/harvest | ns | 124000 | 124000 | 1.00x (within noise) | +0.0% |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 54000 | 56000 | 0.96x (within noise) | +3.7% |
| harvest-4k-idle-512 | ns/harvest | ns | 7000 | 7000 | 1.00x (within noise) | +0.0% |
| reclaim-4k-unmapped-64 | ns/64pages | ns | 188000 | 67000 | 2.81x | -64.4% |
| reclaim-4k-mapped-64 | ns/64pages | ns | 1983000 | 136000 | 14.58x | -93.1% |
| dedup-zero-unmapped-64 | ns/64pages | ns | 371000 | 281000 | 1.32x | -24.3% |
| dedup-zero-mapped-64 | ns/64pages | ns | 4095000 | 417000 | 9.82x | -89.8% |

- **Prediction outcome**: None recorded; `reclaim-4k-mapped-64` sped up by `14.58x` (`1,983,000 -> 136,000 ns`) and `dedup-zero-mapped-64` sped up by `9.82x` (`4,095,000 -> 417,000 ns`).

### Stage 2: Single-phase `Unmap` zero-page deduplication and unmapped second-scan elimination

- **Commit**: Landed alongside this report (`perf(mm): deduplicate zero pages with single-pass Unmap shootdown`)
- **Decision & prediction**: Part 2 of Option A; no separate numerical prediction recorded.
- **Statistics** (`docs/perf/261207/page-reclaim/stage-2.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 625.0 | 875.0 | 1850 | 10375 | 1420 | 1924 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 15200 | 18000 | 12280 | 1815 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 10000 | 11000 | 9800 | 500.0 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 37000 | 42000 | 47600 | 54000 | 42520 | 4263 |
| harvest-4k-anon-512 | ns/harvest | ns | 25 | 4000 | 8000 | 15200 | 21000 | 9280 | 4067 |
| harvest-4k-reclaim-512 | ns/harvest | ns | 25 | 102000 | 120000 | 150200 | 220000 | 127040 | 24044 |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 25 | 41000 | 60000 | 94000 | 131000 | 67000 | 20859 |
| harvest-4k-idle-512 | ns/harvest | ns | 25 | 4000 | 7000 | 12200 | 21000 | 8240 | 4294 |
| reclaim-4k-unmapped-64 | ns/64pages | ns | 25 | 62000 | 63000 | 69200 | 75000 | 64760 | 3734 |
| reclaim-4k-mapped-64 | ns/64pages | ns | 25 | 113000 | 137000 | 185000 | 318000 | 150960 | 46566 |
| dedup-zero-unmapped-64 | ns/64pages | ns | 25 | 162000 | 163000 | 174200 | 184000 | 166480 | 6462 |
| dedup-zero-mapped-64 | ns/64pages | ns | 25 | 339000 | 364000 | 397200 | 576000 | 375120 | 50401 |

- **Gain over Stage 1** (`python3 scripts/perf_stats.py --compare stage-1.csv stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 875.0 | 875.0 | 1.00x (within noise) | +0.0% |
| mark-accessed-512-cold | ns/512pages | ns | 12000 | 12000 | 1.00x (within noise) | +0.0% |
| mark-accessed-512-hot | ns/512pages | ns | 10000 | 10000 | 1.00x (within noise) | +0.0% |
| rotate-fold-2048 | ns/rotate | ns | 39000 | 42000 | 0.93x (within noise) | +7.7% |
| harvest-4k-anon-512 | ns/harvest | ns | 8000 | 8000 | 1.00x (within noise) | +0.0% |
| harvest-4k-reclaim-512 | ns/harvest | ns | 124000 | 120000 | 1.03x (within noise) | -3.2% |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 56000 | 60000 | 0.93x (within noise) | +7.1% |
| harvest-4k-idle-512 | ns/harvest | ns | 7000 | 7000 | 1.00x (within noise) | +0.0% |
| reclaim-4k-unmapped-64 | ns/64pages | ns | 67000 | 63000 | 1.06x (within noise) | -6.0% |
| reclaim-4k-mapped-64 | ns/64pages | ns | 136000 | 137000 | 0.99x (within noise) | +0.7% |
| dedup-zero-unmapped-64 | ns/64pages | ns | 281000 | 163000 | 1.72x | -42.0% |
| dedup-zero-mapped-64 | ns/64pages | ns | 417000 | 364000 | 1.15x | -12.7% |

- **Total gain over baseline** (`python3 scripts/perf_stats.py --compare baseline.csv stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 750.0 | 875.0 | 0.86x (within noise) | +16.7% |
| mark-accessed-512-cold | ns/512pages | ns | 12000 | 12000 | 1.00x (within noise) | +0.0% |
| mark-accessed-512-hot | ns/512pages | ns | 10000 | 10000 | 1.00x (within noise) | +0.0% |
| rotate-fold-2048 | ns/rotate | ns | 44000 | 42000 | 1.05x (within noise) | -4.5% |
| harvest-4k-anon-512 | ns/harvest | ns | 8000 | 8000 | 1.00x (within noise) | +0.0% |
| harvest-4k-reclaim-512 | ns/harvest | ns | 124000 | 120000 | 1.03x (within noise) | -3.2% |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 54000 | 60000 | 0.90x (within noise) | +11.1% |
| harvest-4k-idle-512 | ns/harvest | ns | 7000 | 7000 | 1.00x (within noise) | +0.0% |
| reclaim-4k-unmapped-64 | ns/64pages | ns | 188000 | 63000 | 2.98x | -66.5% |
| reclaim-4k-mapped-64 | ns/64pages | ns | 1983000 | 137000 | 14.47x | -93.1% |
| dedup-zero-unmapped-64 | ns/64pages | ns | 371000 | 163000 | 2.28x | -56.1% |
| dedup-zero-mapped-64 | ns/64pages | ns | 4095000 | 364000 | 11.25x | -91.1% |

- **Prediction outcome**: None recorded; Stage 2 improved `dedup-zero-unmapped-64` by a further `1.72x` (`281,000 -> 163,000 ns`, `2.28x` total) by skipping the redundant second 4 KiB scan when unmapped, and improved `dedup-zero-mapped-64` by a further `1.15x` (`417,000 -> 364,000 ns`, `11.25x` total) by removing the `RemoveWrite` shootdown pass.

## Conclusion

- **Total gains**:
  - `reclaim-4k-mapped-64`: `1,983,000 -> 137,000 ns` (**`14.47x` speedup**, `-93.1%`, `2.14 us/page` including 4-CPU TLB shootdown).
  - `reclaim-4k-unmapped-64`: `188,000 -> 63,000 ns` (**`2.98x` speedup**, `-66.5%`, `984 ns/page`).
  - `dedup-zero-mapped-64`: `4,095,000 -> 364,000 ns` (**`11.25x` speedup**, `-91.1%`, `5.69 us/page` including two 4 KiB zero scans and 4-CPU TLB shootdown).
  - `dedup-zero-unmapped-64`: `371,000 -> 163,000 ns` (**`2.28x` speedup**, `-56.1%`, `2.55 us/page`).
- **Deliberately not done**:
  - `try_lock()` skipping contended `VmCowPages` owners (Option C) was not enabled on the default reclaim path so `MemoryReclaimer` retains deterministic eviction progress under Critical/OutOfMemory pressure.
- **Next bottleneck**: The remaining difference between `dedup-zero-mapped-64` (`364 us`) and `reclaim-4k-mapped-64` (`137 us`) is almost entirely the mandatory `2 x 256 KiB = 512 KiB` memory zero-check (`~227 us`, matching `2 x (163 - 63) = 200 us` for two 256 KiB word scans in QEMU TCG).
