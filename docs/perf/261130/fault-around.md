# fault-around: performance report

**Date**: 2026-11-30
**Status**: Done

## Question
`VmMapping::page_fault()` previously resolved and mapped only one 4 KiB page per fault even when adjacent pages in the same protection region were already resident in the VMO, forcing sequential workloads to pay 256 trap + lock + page-table round trips per MiB. In addition, `VmMapping::map_paged()` walked `VmCowPages::Cursor::maybe_page()` one page at a time (one B-tree search per page, including empty holes in sparse VMOs). How much latency and fault count do chunk-amortized `VmPageList` / `VmCowPages::Cursor` batching, O(log chunks) gap skipping in `map_paged()`, and bounded 64 KiB forward fault-around in `page_fault()` save?

## Method
- **Machine and build:** QEMU x86-64 (`tcg`, SMP) running the `dbg.1` kernel image built from `out/mm-oop-review`. Marked as emulated numbers, not target hardware numbers.
- **Benchmark:** `benches/kernel/mm/fault_around_bench.cpp` (`faultaround.bench`, linked into `//benches/kernel:commands`).
- **Cases:**
  - `seq-read-256-lazy`: sequential `user_copy` reads across 256 pre-committed pages mapped with `MapOptions::Lazy` (`us/256pg` and `faults/256pg`).
  - `seq-write-256-lazy`: sequential `user_copy` writes across 256 pre-committed owned pages mapped RW with `MapOptions::Lazy` (`us/256pg` and `faults/256pg`).
  - `seq-read-256-clone`: sequential `user_copy` reads across 256 inherited pages in a COW clone mapped RW with `MapOptions::Lazy` (`us/256pg` and `faults/256pg`).
  - `map-resident-256`: `map_vmo(..., MapOptions::Resident)` on a 256-page pre-committed VMO (`us/map`).
  - `map-resident-sparse`: `map_vmo(..., MapOptions::Resident)` on a 1024-page VMO with 16 scattered resident pages (`us/map`).
- **Samples:** 3 untimed warm-up rounds followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261130/fault-around/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "faultaround.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261130/fault-around/baseline.csv` (at `a39df7a0` plus `faultaround.bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| seq-read-256-lazy | us/256pg | us | 25 | 839.0 | 918.0 | 963.4 | 1054 | 921.4 | 49.0 |
| seq-read-256-lazy | faults/256pg | faults | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| seq-write-256-lazy | us/256pg | us | 25 | 757.0 | 779.0 | 797.2 | 839.0 | 780.9 | 19.0 |
| seq-write-256-lazy | faults/256pg | faults | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| seq-read-256-clone | us/256pg | us | 25 | 750.0 | 759.0 | 776.0 | 849.0 | 764.0 | 19.9 |
| seq-read-256-clone | faults/256pg | faults | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| map-resident-256 | us/map | us | 25 | 54.0 | 59.0 | 72.0 | 74.0 | 61.0 | 5.86 |
| map-resident-sparse | us/map | us | 25 | 150.0 | 153.0 | 167.6 | 204.0 | 156.5 | 11.4 |

Every 256-page sequential scan took 256 separate faults (~759–918 us), and `map-resident-sparse` spent 153 us doing 1024 B-tree lookups to map only 16 resident pages.

## Stages

### Stage 1: `VmPageList` chunk walk, `VmCowPages::Cursor` batching, sparse `map_paged()` gap skipping, and 64 KiB forward fault-around
- **Commit:** `VmCowPages::Cursor` batching and fault-around commit.
- **Decision and prediction:** Add `VmPageList::lookup_contiguous_pages()` (amortizing B-tree searches across 16-entry chunks) and `VmPageList::next_page_index()` (O(log chunks) gap skipping), expose `VmCowPages::Cursor::maybe_pages()`, `maybe_pages_matching()`, and `skip_absent()`, batch resident `VmMapping::map_paged()` runs directly into `arch_aspace.map_bulk()`, and add bounded 64 KiB (16-page) forward fault-around of already-resident matching-writability pages in `VmMapping::page_fault()` using `arch_aspace.map_bulk(..., ErrorIfExisting | KeepOnFailure)` (so one Split PT Lock hold installs up to 16 PTEs while stopping cleanly at any already-mapped neighbor and never allocating or marking neighbor pages accessed). Expect 16x fewer faults (~4–5x wall-clock speedup) on sequential lazy faults and 2–4x faster resident/sparse `map_paged()`.
- **Samples:** `docs/perf/261130/fault-around/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| seq-read-256-lazy | us/256pg | us | 25 | 176.0 | 184.0 | 202.2 | 215.0 | 188.4 | 11.4 |
| seq-read-256-lazy | faults/256pg | faults | 25 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| seq-write-256-lazy | us/256pg | us | 25 | 148.0 | 155.0 | 159.2 | 164.0 | 154.7 | 3.62 |
| seq-write-256-lazy | faults/256pg | faults | 25 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| seq-read-256-clone | us/256pg | us | 25 | 146.0 | 150.0 | 155.2 | 164.0 | 150.5 | 4.12 |
| seq-read-256-clone | faults/256pg | faults | 25 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| map-resident-256 | us/map | us | 25 | 23.0 | 25.0 | 28.6 | 32.0 | 25.8 | 2.06 |
| map-resident-sparse | us/map | us | 25 | 29.0 | 34.0 | 42.0 | 44.0 | 35.4 | 4.27 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| seq-read-256-lazy | us/256pg | us | 918.0 | 184.0 | 4.99x | -80.0% |
| seq-read-256-lazy | faults/256pg | faults | 256.0 | 16.0 | 16.00x | -93.8% |
| seq-write-256-lazy | us/256pg | us | 779.0 | 155.0 | 5.03x | -80.1% |
| seq-write-256-lazy | faults/256pg | faults | 256.0 | 16.0 | 16.00x | -93.8% |
| seq-read-256-clone | us/256pg | us | 759.0 | 150.0 | 5.06x | -80.2% |
| seq-read-256-clone | faults/256pg | faults | 256.0 | 16.0 | 16.00x | -93.8% |
| map-resident-256 | us/map | us | 59.0 | 25.0 | 2.36x | -57.6% |
| map-resident-sparse | us/map | us | 153.0 | 34.0 | 4.50x | -77.8% |

## Conclusion
Chunk-amortized `VmCowPages::Cursor` batching, O(log chunks) gap skipping, and 64 KiB forward fault-around cut sequential lazy fault counts by 16.00x (256 -> 16 faults) and wall-clock time by ~5.0x across reads, writes, and COW clones (-80.0% to -80.2%), sped up dense `MapOptions::Resident` mapping by 2.36x (59.0 us -> 25.0 us, -57.6%), and sped up sparse `MapOptions::Resident` mapping by 4.50x (153.0 us -> 34.0 us, -77.8%).
