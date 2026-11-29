# cow-take-pages-unmap: performance report

**Date**: 2026-11-29
**Status**: Done

## Question
`VmCowPages::take_pages_locked()` calls `range_change_locked(offset, len, RangeOp::Unmap)` up front under `m_lock`, then loops over inherited pages calling `cow_page()`, which unconditionally called `range_change_locked(at, PAGE_SIZE, RangeOp::Unmap)` again for every copied page. How much latency does eliminating those redundant per-page mapping walks and page-table unmaps save as active mappings increase?

## Method
- **Machine and build:** QEMU x86-64 (`tcg`, SMP) running the `dbg.1` kernel image built from `out/mm-oop-review`. Marked as emulated numbers, not target hardware numbers.
- **Benchmark:** `benches/kernel/mm/cow_take_pages_bench.cpp` (`cowtakepages.bench`, linked into `//benches/kernel:commands`).
- **Cases:**
  - `take-64-1map`: 64-page COW clone mapped once (read-only) in a scratch user `VmAspace`, all 64 pages faulted in before timing `clone->take_pages(0, 64 * PAGE_SIZE, &pages)` (`us/take64`).
  - `take-64-4maps`: 64-page COW clone mapped into 4 distinct read-only mappings, all 64 pages faulted in across every mapping before timing `clone->take_pages()` (`us/take64`).
  - `take-64-8maps`: 64-page COW clone mapped into 8 distinct read-only mappings, all 64 pages faulted in across every mapping before timing `clone->take_pages()` (`us/take64`).
- **Samples:** 4 untimed warm-up rounds followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261129/cow-take-pages-unmap/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "cowtakepages.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261129/cow-take-pages-unmap/baseline.csv` (at `9f82c871` plus `cowtakepages.bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| take-64-1map | us/take64 | us | 25 | 1558 | 1659 | 2084 | 2669 | 1775 | 256.3 |
| take-64-4maps | us/take64 | us | 25 | 1741 | 1790 | 1836 | 1877 | 1794 | 36.5 |
| take-64-8maps | us/take64 | us | 25 | 1982 | 2007 | 2058 | 2069 | 2017 | 27.3 |

Latency scales linearly with active mapping count (+50 us per extra mapping across 64 pages) because `cow_page()` re-walks every mapping and re-acquires `VmAspace::lock()` 64 redundant times after the upfront range unmap.

## Stages

### Stage 1: explicit `CowUnmap::AlreadyUnmapped` flag for `VmCowPages::cow_page()`
- **Commit:** `VmCowPages::take_pages_locked()` redundant unmap elimination commit.
- **Decision and prediction:** Add `enum class CowUnmap : u8 { Required, AlreadyUnmapped }` to `VmCowPages::cow_page()`. Pass `CowUnmap::AlreadyUnmapped` from `take_pages_locked()` (which has already unmapped `[offset, offset + len)` under the same held `m_lock`) and `CowUnmap::Required` from `Cursor::require_owned_page()`. Latency should flatten across 1, 4, and 8 mappings.
- **Samples:** `docs/perf/261129/cow-take-pages-unmap/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| take-64-1map | us/take64 | us | 25 | 1484 | 1593 | 1944 | 2175 | 1678 | 196.4 |
| take-64-4maps | us/take64 | us | 25 | 1528 | 1575 | 1658 | 1699 | 1585 | 47.6 |
| take-64-8maps | us/take64 | us | 25 | 1578 | 1610 | 1686 | 1737 | 1624 | 41.7 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| take-64-1map | us/take64 | us | 1659 | 1593 | 1.04x (within noise) | -4.0% |
| take-64-4maps | us/take64 | us | 1790 | 1575 | 1.14x | -12.0% |
| take-64-8maps | us/take64 | us | 2007 | 1610 | 1.25x | -19.8% |

## Conclusion
Passing `CowUnmap::AlreadyUnmapped` from `take_pages_locked()` eliminated 64 redundant per-page `RangeOp::Unmap` walks per call, flattening `take_pages()` latency at ~1.6 ms across 1, 4, and 8 active mappings and cutting `take-64-4maps` by 12.0% (1.14x) and `take-64-8maps` by 19.8% (1.25x).
