# cow-sparse-walk: performance report

**Date**: 2026-12-04
**Status**: Done

## Question
`VmCowPages::release_viewed_pages_locked()` (repair item 1 in `docs/repairs/260930/mm.md`) and `VmCowPages::create_clone_locked()` previously looped over every 4 KiB offset in `[0, m_parent_limit)` / `[0, visible)` and called `find_content()` at each page, holding the shared `HierarchyState` mutex for the entire walk even when the window was mostly empty. How much latency and lock-hold time does walking only the pages that actually exist in each hidden ancestor's `VmPageList` save?

## Method
- **Machine and build:** QEMU x86-64 (`tcg`, SMP) running the `dbg.1` kernel image built from `out/mm-oop-review`. Marked as emulated numbers, not target hardware numbers.
- **Benchmark:** `benches/kernel/mm/cow_clone_bench.cpp` (`cowclone.bench`, linked into `//benches/kernel:commands`).
- **Cases:**
  - `sparse-16m-clone`: `create_clone()` over a 16 MiB (4096-page) VMO holding 16 committed pages (`us/op`).
  - `sparse-16m-destroy`: destroying a clone leaf with a 16 MiB window over 16 committed pages (`us/op`).
  - `sparse-64m-destroy`: destroying a clone leaf with a 64 MiB (16,384-page) window over 16 committed pages (`us/op`).
  - `dense-256-destroy`: destroying a clone leaf with a 1 MiB (256-page) fully committed window (`us/op`, dense regression check).
- **Samples:** 3 untimed warm-up rounds followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261204/cow-sparse-walk/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "cowclone.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261204/cow-sparse-walk/baseline.csv` (at `5045afdca` plus `cowclone.bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 25 | 402.0 | 456.0 | 499.6 | 652.0 | 465.1 | 47.1 |
| sparse-16m-destroy | us/op | us | 25 | 391.0 | 427.0 | 448.2 | 457.0 | 426.7 | 18.3 |
| sparse-64m-destroy | us/op | us | 25 | 1485 | 1530 | 1602 | 1645 | 1546 | 45.9 |
| dense-256-destroy | us/op | us | 25 | 36.0 | 37.0 | 45.6 | 48.0 | 39.0 | 3.83 |

Both clone creation and leaf teardown scaled linearly with window byte size: a 64 MiB sparse window holding only 16 pages held the COW tree's mutex for 1,530 us per leaf death.

## Stages

### Stage 1: sparse ancestor-page walk in `release_viewed_pages_locked()` and `create_clone_locked()`
- **Commit:** `VmCowPages` sparse ancestor-page walk commit.
- **Decision and prediction:** Replace the per-offset loops with ancestor `VmPageList` range walks (`remove_in_range()` top-down in `release_viewed_pages_locked()` so removing a last-viewer page from a nearer hidden node never unshadows a higher ancestor's page, and `for_each_in_range()` in `create_clone_locked()`), checking shadowing only below the visited ancestor via `is_shadowed_below_locked()` (with O(1) `m_pages.is_empty()` short-circuit). Expect O(resident pages) time independent of window size (~30–100x faster on 16–64 MiB sparse windows) and no regression on `dense-256-destroy`.
- **Samples:** `docs/perf/261204/cow-sparse-walk/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 25 | 9.00 | 11.0 | 18.4 | 25.0 | 12.7 | 4.10 |
| sparse-16m-destroy | us/op | us | 25 | 11.0 | 13.0 | 17.6 | 25.0 | 14.1 | 3.33 |
| sparse-64m-destroy | us/op | us | 25 | 10.0 | 12.0 | 14.0 | 26.0 | 12.5 | 3.16 |
| dense-256-destroy | us/op | us | 25 | 32.0 | 35.0 | 38.6 | 49.0 | 36.0 | 3.81 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| sparse-16m-clone | us/op | us | 456.0 | 11.0 | 41.45x | -97.6% |
| sparse-16m-destroy | us/op | us | 427.0 | 13.0 | 32.85x | -97.0% |
| sparse-64m-destroy | us/op | us | 1530 | 12.0 | 127.50x | -99.2% |
| dense-256-destroy | us/op | us | 37.0 | 35.0 | 1.06x (within noise) | -5.4% |

## Conclusion
Walking existing ancestor `VmPageList` entries instead of every 4 KiB window offset made clone creation and leaf teardown independent of window size: `sparse-16m-clone` dropped from 456.0 us to 11.0 us (41.45x faster, -97.6%), `sparse-16m-destroy` from 427.0 us to 13.0 us (32.85x faster, -97.0%), `sparse-64m-destroy` from 1,530 us to 12.0 us (127.50x faster, -99.2%), and `dense-256-destroy` improved slightly (37.0 us -> 35.0 us, -5.4%). This clears the last remaining repair item in `docs/repairs/260930/mm.md`.
