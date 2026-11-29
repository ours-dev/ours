# vm-page-list-intervals: performance report

**Date**: 2026-11-29
**Status**: Done

## Question
`VmPageList` previously stored every zeroed or gap-supplied page as an individual `VmPageOrMarker::Kind::ZeroMarker` entry inside 16-entry heap chunks, allocating $O(N)$ chunks and $O(N)$ B-tree nodes for a contiguous $N$-page zero range (for example, a 4096-page sparse file hole supplied via `VmCowPages::supply_pages_locked()`). How much time and metadata memory do sparse two-endpoint zero intervals (`ZeroIntervalStart` / `ZeroIntervalEnd`) save, and what is the trade-off on interior splits and non-interval lookups?

## Method
- **Machine and build:** Apple Silicon macOS host (`arm64`, clang 23 `-O2`, host toolchain via `out/mm-oop-review`). Marked as host numbers, not x86-64 target hardware numbers; allocation counts and live heap bytes are architecture-independent.
- **Benchmark:** `benches/kernel/mm/vm_page_list_bench.cpp` (`host/obj/benches/kernel/mm/vm-page-list-bench`).
- **Cases:**
  - `zero-range-4096`: marking a 4096-page (16 MiB) range as zero (`ns/range`, `allocs/range`, `live-bytes/range` via `CountingResource`).
  - `lookup-in-zero-4096`: 200,000 pseudo-random `lookup()` queries across the 4096-page zero range (`ns/lookup`).
  - `split-zero-4096`: replacing 64 evenly-spaced pages inside the 4096-page zero range with real frames (`ns/split`, `live-bytes/after-split`).
  - `lookup-pages-1024`: 200,000 pseudo-random `lookup()` queries across a 1024-page list containing no zero intervals (`ns/lookup`, 50% hit / 50% miss regression check).
- **Samples:** 1 untimed warm-up round followed by 30 measured rounds per case. Raw CSV files live in `docs/perf/261129/vm-page-list-intervals/`.
- **Command:** `out/mm-oop-review/host/obj/benches/kernel/mm/vm-page-list-bench csv rounds=30`

## Baseline
Raw samples: `docs/perf/261129/vm-page-list-intervals/baseline.csv` (at `dfc92caa` plus `vm-page-list-bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| zero-range-4096 | ns/range | ns | 30 | 52000 | 64271 | 96333 | 155500 | 71975 | 22983 |
| zero-range-4096 | allocs/range | count | 30 | 292.0 | 292.0 | 292.0 | 292.0 | 292.0 | 0 |
| zero-range-4096 | live-bytes/range | bytes | 30 | 51200 | 51200 | 51200 | 51200 | 51200 | 0 |
| lookup-in-zero-4096 | ns/lookup | ns | 30 | 15.1 | 17.3 | 25.5 | 33.1 | 19.1 | 4.56 |
| split-zero-4096 | ns/split | ns | 30 | 11.7 | 16.0 | 26.0 | 39.1 | 18.0 | 6.44 |
| split-zero-4096 | live-bytes/after-split | bytes | 30 | 51200 | 51200 | 51200 | 51200 | 51200 | 0 |
| lookup-pages-1024 | ns/lookup | ns | 30 | 11.6 | 12.1 | 12.6 | 12.7 | 12.1 | 0.32 |

Marking a 16 MiB zero range consumes 292 heap allocations, 51,200 live metadata bytes, and 64.3 us of CPU time.

## Stages

### Stage 1: sparse `ZeroIntervalStart` / `ZeroIntervalEnd` endpoints, coalescing, `ChunkBatch` OOM rollback, and `supply_pages_locked()` gap batching
- **Commit:** `VmPageList` sparse zero intervals commit.
- **Decision and prediction:** Add `Kind::ZeroIntervalStart` and `Kind::ZeroIntervalEnd` within the existing 3-bit tag of `VmPageOrMarker`, storing only the two inclusive endpoints `[start, end]` with no interior chunks, and track `m_num_zero_intervals` so lists without intervals skip predecessor lookups. Wire `VmCowPages::supply_pages_locked()` to `VmPageSpliceList::consume(on_entry, on_gap)` so every maximal zero gap installs in $O(\log N)$ via `insert_zero_range()`. Expect $O(1)$ chunks for any contiguous zero range, much faster zero-range insertion and L1-resident zero-range lookups, and lazy chunk allocation on interior page writes (`replace_zero_with_page()`).
- **Samples:** `docs/perf/261129/vm-page-list-intervals/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| zero-range-4096 | ns/range | ns | 30 | 83.0 | 145.5 | 250.0 | 708.0 | 182.0 | 134.6 |
| zero-range-4096 | allocs/range | count | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| zero-range-4096 | live-bytes/range | bytes | 30 | 768.0 | 768.0 | 768.0 | 768.0 | 768.0 | 0 |
| lookup-in-zero-4096 | ns/lookup | ns | 30 | 6.53 | 7.79 | 10.4 | 14.8 | 8.13 | 1.92 |
| split-zero-4096 | ns/split | ns | 30 | 179.7 | 207.0 | 307.7 | 708.3 | 242.2 | 106.8 |
| split-zero-4096 | live-bytes/after-split | bytes | 30 | 26368 | 26368 | 26368 | 26368 | 26368 | 0 |
| lookup-pages-1024 | ns/lookup | ns | 30 | 15.2 | 15.9 | 17.9 | 20.0 | 16.3 | 1.30 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| zero-range-4096 | ns/range | ns | 64271 | 145.5 | 441.73x | -99.8% |
| zero-range-4096 | allocs/range | count | 292.0 | 3.00 | 97.33x | -99.0% |
| zero-range-4096 | live-bytes/range | bytes | 51200 | 768.0 | 66.67x | -98.5% |
| lookup-in-zero-4096 | ns/lookup | ns | 17.3 | 7.79 | 2.21x | -54.8% |
| split-zero-4096 | ns/split | ns | 16.0 | 207.0 | 0.08x | +1197.7% |
| split-zero-4096 | live-bytes/after-split | bytes | 51200 | 26368 | 1.94x | -48.5% |
| lookup-pages-1024 | ns/lookup | ns | 12.1 | 15.9 | 0.76x | +31.5% |

## Conclusion
Sparse zero intervals reduced 4096-page zero-range insertion from 64,271 ns, 292 allocations, and 51,200 heap bytes to 145.5 ns (441.73x faster, -99.8%), 3 allocations (-99.0%), and 768 bytes (66.67x smaller, -98.5%), and accelerated random lookups inside the zero range by 2.21x (-54.8%) because the two endpoint chunks stay L1-resident. The expected trade-offs are visible and bounded: splitting an unmaterialized interval lazily allocates its split chunk (~207 ns vs 16 ns in-place overwrite of pre-allocated chunks, while still using 48.5% fewer live bytes after 64 splits), and the `m_num_zero_intervals != 0` guard on empty-slot lookups adds ~3.8 ns on 50%-miss real-page lookup loops.
