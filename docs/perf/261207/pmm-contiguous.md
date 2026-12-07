# pmm-contiguous: performance report

**Date**: 2026-12-07
**Status**: Done

## Question

`mm::alloc_frames_contiguous()` (`docs/repairs/261031/mm.md` item 1, `kernel/mm/pmm.cpp:926`) satisfies a request for `n` physically contiguous frames at alignment `2^align_log2` by allocating one `2^order` buddy block where `order = max(get_order(n), align_log2 - PAGE_SHIFT)`. Whenever `n < 2^order`, two sources of wasted work dominated its latency:

1. `Gaf::Zero` was forwarded to `alloc_frames()`, zero-filling all `2^order` pages even though `[n, 2^order)` was discarded immediately (`511` wasted 4 KiB pages on a 1-page `2 MiB`-aligned request, up to `1,023` pages on `4 MiB` alignment).
2. `split_block(block)` split the entire `2^order` block into single frames and returned `[n, 2^order)` via `2^order - n` individual `free_block()` calls (`511` IRQ-disabled per-CPU cache / zone spinlock round trips per `2 MiB`-aligned 1-page call).

The user selected **Option A** (2026-12-07): execute and measure both optimizations as two separate commits—Stage 1 zeroing only the `n` kept frames, and Stage 2 returning `[n, 2^order)` as maximal aligned power-of-two sub-blocks without regressing the exact power-of-two common case.

## Method

- **Machine & Build**: QEMU `x86-64` (`tcg`, default `CPU=Nehalem`, 4 CPUs), `out/mm-oop-review` `dbg.1` image (`kernel.dev.dbg_1.obi`), runtime log floor raised via `log verb=level level=info` before running `pmm.bench` so `mm::free_frames()` trace hooks do not emit UART I/O.
- **Benchmark & Command**: `benches/kernel/mm/pmm_pcpu_bench.cpp`, invoked via:
  `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pmm.bench csv samples=25"`
- **Metrics**:
  - `contig-16-zero` (`ns/call`, `bench::Needs::AnyMachine`): `alloc_frames_contiguous(ALLOC_KERNEL | Gaf::Zero, 16, PAGE_SHIFT)` + `free_frames(&list)` (`64` iterations per sample, `25` measured samples after 1 warm-up round). Exact power-of-two common case (`n = 16`, `order = 4`, `0` tail frames).
  - `contig-17-zero` (`ns/call`, `bench::Needs::AnyMachine`): `17` pages at page alignment (`order = 5`, `15` tail frames), `64` iterations per sample, `25` samples.
  - `contig-1-align2m-zero` (`ns/call`, `bench::Needs::AnyMachine`): `1` page at `2 MiB` alignment (`align_log2 = 21`, `order = 9`, `511` tail frames), `16` iterations per sample, `25` samples.
  - Single-frame and SMP allocator cases (`single-order0-pair`, `single-order0-burst`, `bulk-order0-64`, `single-order2-pair`, `smp-order0-burst`) are recorded alongside to confirm general PMM paths remain unaffected.
- **Raw Samples**:
  - `docs/perf/261207/pmm-contiguous/baseline.csv` (`200` rows, `8` cases × `25` samples)
  - `docs/perf/261207/pmm-contiguous/stage-1.csv` (`200` rows, `8` cases × `25` samples)
  - `docs/perf/261207/pmm-contiguous/stage-2.csv` (`200` rows, `8` cases × `25` samples)

## Baseline

Measured at `bc791857` (`docs/perf/261207/pmm-contiguous/baseline.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 25 | 1574 | 1673 | 1881 | 1934 | 1707 | 112.3 |
| single-order0-burst | ns/pair | ns | 25 | 1389 | 1561 | 1704 | 1774 | 1567 | 98.6 |
| bulk-order0-64 | ns/pair | ns | 25 | 911.0 | 960.0 | 1014 | 1053 | 966.3 | 34.6 |
| single-order2-pair | ns/pair | ns | 25 | 1271 | 1347 | 1450 | 1558 | 1369 | 75.8 |
| contig-16-zero | ns/call | ns | 25 | 22859 | 24671 | 25246 | 26125 | 24546 | 729.9 |
| contig-17-zero | ns/call | ns | 25 | 44843 | 47625 | 48590 | 49703 | 47322 | 1209 |
| contig-1-align2m-zero | ns/call | ns | 25 | 718937 | 732437 | 743962 | 747125 | 733967 | 7013 |
| smp-order0-burst | ns/pair | ns | 25 | 387.0 | 442.0 | 497.2 | 502.0 | 451.9 | 34.9 |

Asking for `17` pages instead of `16` nearly doubled latency (`24.7 us -> 47.6 us`) because `32` pages were zeroed and `15` pages were freed individually. Asking for `1` page aligned to `2 MiB` cost `732.4 us` (`29.7x` slower than allocating and freeing `16` zeroed pages): roughly `406 us` went to zero-filling `511` discarded frames and `308 us` went to `511` individual `free_block()` calls.

## Stages

### Stage 1: Zero only kept frames when `n < 2^order`

- **Commit**: `6c9433fd` (`perf(mm): zero only kept frames in alloc_frames_contiguous`)
- **Decision & prediction**: User chose Option A (two-stage optimization); no separate numerical prediction recorded.
- **Statistics** (`docs/perf/261207/pmm-contiguous/stage-1.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 25 | 1652 | 1692 | 1873 | 2079 | 1738 | 111.8 |
| single-order0-burst | ns/pair | ns | 25 | 1326 | 1466 | 1595 | 1653 | 1486 | 83.8 |
| bulk-order0-64 | ns/pair | ns | 25 | 828.0 | 889.0 | 907.2 | 931.0 | 881.6 | 24.9 |
| single-order2-pair | ns/pair | ns | 25 | 1296 | 1357 | 1426 | 1515 | 1367 | 51.2 |
| contig-16-zero | ns/call | ns | 25 | 23328 | 24875 | 25690 | 26843 | 24795 | 875.1 |
| contig-17-zero | ns/call | ns | 25 | 38390 | 40078 | 40706 | 41359 | 39970 | 761.5 |
| contig-1-align2m-zero | ns/call | ns | 25 | 316125 | 326062 | 329225 | 333500 | 325290 | 4291 |
| smp-order0-burst | ns/pair | ns | 25 | 406.0 | 444.0 | 490.2 | 501.0 | 446.6 | 28.7 |

- **Gain over baseline** (`python3 scripts/perf_stats.py --compare baseline.csv stage-1.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 1673 | 1692 | 0.99x (within noise) | +1.1% |
| single-order0-burst | ns/pair | ns | 1561 | 1466 | 1.06x (within noise) | -6.1% |
| bulk-order0-64 | ns/pair | ns | 960.0 | 889.0 | 1.08x | -7.4% |
| single-order2-pair | ns/pair | ns | 1347 | 1357 | 0.99x (within noise) | +0.7% |
| contig-16-zero | ns/call | ns | 24671 | 24875 | 0.99x (within noise) | +0.8% |
| contig-17-zero | ns/call | ns | 47625 | 40078 | 1.19x | -15.8% |
| contig-1-align2m-zero | ns/call | ns | 732437 | 326062 | 2.25x | -55.5% |
| smp-order0-burst | ns/pair | ns | 442.0 | 444.0 | 1.00x (within noise) | +0.5% |

- **Analysis**: Deferring `Gaf::Zero` only when `n < nr_frames` preserved `contig-16-zero` within noise (`+0.8%`), cut `contig-17-zero` by `15.8%` (`1.19x`), and cut `contig-1-align2m-zero` by `55.5%` (`2.25x`, saving `406.4 us` of discarded-page zeroing). The remaining `326.1 us` on `contig-1-align2m-zero` is the `511` order-0 `free_block()` calls.

### Stage 2: Return `[n, 2^order)` as maximal aligned power-of-two sub-blocks

- **Commit**: Stage 2 commit on `baseline/20260824` (`perf(mm): return contiguous tail frames as aligned buddy sub-blocks`)
- **Decision & prediction**: User chose Option A (Stage 2 of two-stage plan); no separate numerical prediction recorded.
- **Statistics** (`docs/perf/261207/pmm-contiguous/stage-2.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 25 | 1528 | 1828 | 2293 | 2556 | 1871 | 282.2 |
| single-order0-burst | ns/pair | ns | 25 | 1286 | 1401 | 1487 | 1607 | 1397 | 83.6 |
| bulk-order0-64 | ns/pair | ns | 25 | 818.0 | 835.0 | 896.4 | 927.0 | 847.0 | 31.0 |
| single-order2-pair | ns/pair | ns | 25 | 1273 | 1308 | 1428 | 1480 | 1326 | 62.3 |
| contig-16-zero | ns/call | ns | 25 | 23406 | 23843 | 25356 | 27562 | 24161 | 1039 |
| contig-17-zero | ns/call | ns | 25 | 33312 | 33812 | 35700 | 35953 | 34194 | 872.3 |
| contig-1-align2m-zero | ns/call | ns | 25 | 16437 | 18125 | 19937 | 26250 | 18422 | 1946 |
| smp-order0-burst | ns/pair | ns | 25 | 400.0 | 433.0 | 451.2 | 513.0 | 433.7 | 23.0 |

- **Gain over Stage 1** (`python3 scripts/perf_stats.py --compare stage-1.csv stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 1692 | 1828 | 0.93x (within noise) | +8.0% |
| single-order0-burst | ns/pair | ns | 1466 | 1401 | 1.05x (within noise) | -4.4% |
| bulk-order0-64 | ns/pair | ns | 889.0 | 835.0 | 1.06x (within noise) | -6.1% |
| single-order2-pair | ns/pair | ns | 1357 | 1308 | 1.04x (within noise) | -3.6% |
| contig-16-zero | ns/call | ns | 24875 | 23843 | 1.04x (within noise) | -4.1% |
| contig-17-zero | ns/call | ns | 40078 | 33812 | 1.19x | -15.6% |
| contig-1-align2m-zero | ns/call | ns | 326062 | 18125 | 17.99x | -94.4% |
| smp-order0-burst | ns/pair | ns | 444.0 | 433.0 | 1.03x (within noise) | -2.5% |

- **Total gain over baseline** (`python3 scripts/perf_stats.py --compare baseline.csv stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 1673 | 1828 | 0.92x (within noise) | +9.3% |
| single-order0-burst | ns/pair | ns | 1561 | 1401 | 1.11x | -10.2% |
| bulk-order0-64 | ns/pair | ns | 960.0 | 835.0 | 1.15x | -13.0% |
| single-order2-pair | ns/pair | ns | 1347 | 1308 | 1.03x (within noise) | -2.9% |
| contig-16-zero | ns/call | ns | 24671 | 23843 | 1.03x (within noise) | -3.4% |
| contig-17-zero | ns/call | ns | 47625 | 33812 | 1.41x | -29.0% |
| contig-1-align2m-zero | ns/call | ns | 732437 | 18125 | 40.41x | -97.5% |
| smp-order0-burst | ns/pair | ns | 442.0 | 433.0 | 1.02x (within noise) | -2.0% |

- **Analysis**: Because `[n, 2^order)` ends on an aligned `2^order` boundary, partitioning by `sub_order = min(countr_zero(index), bit_width(nr_frames - index) - 1)` produces strictly ascending sub-block orders—at most one block per order (`popcount(2^order - n) <= order <= 10`). For `contig-1-align2m-zero`, `511` `free_block()` calls dropped to `9` (`orders 0..8`), speeding up Stage 1 by **`17.99x`** (`326.1 us -> 18.1 us`) and baseline by **`40.41x`** (`732.4 us -> 18.1 us`). For `contig-17-zero`, `15` `free_block()` calls dropped to `4` (`orders 0..3`), reaching `33.8 us` (**`1.41x`** over baseline).

## Conclusion

- Total gains over `bc791857`:
  - `contig-1-align2m-zero`: `732,437 ns -> 18,125 ns` (**`40.41x` faster**, `-97.5%`).
  - `contig-17-zero`: `47,625 ns -> 33,812 ns` (**`1.41x` faster**, `-29.0%`).
  - `contig-16-zero` (exact power-of-two common case): `24,671 ns -> 23,843 ns` (`1.03x`, within noise, zero regression).
- Deliberately not done:
  - No artificial cap on `align_log2 - size_log2` was introduced (`docs/repairs/261031/mm.md` candidate 3), because an aligned 1-page allocation now completes in `18.1 us`—faster than allocating and freeing `16` page-aligned frames (`23.8 us`).
  - `docs/repairs/261031/mm.md` item 1 is resolved and removed.
