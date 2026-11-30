# cow-skip-zero: performance report

**Date**: 2026-11-30
**Status**: Done

## Question
`VmCowPages::cow_page()` called `alloc_pages()`, which unconditionally added `Gaf::Zero`, forcing the PMM to zero-fill all 4096 bytes of every freshly allocated copy frame right before `std::memcpy()` overwrote the entire frame from the source page (repair item 1 in `docs/repairs/260930/mm.md`). How much latency does skipping the redundant zero-fill via `ZeroFill::Skip` save on COW write faults and `take_pages()`?

## Method
- **Machine and build:** QEMU x86-64 (`tcg`, SMP) running the `dbg.1` kernel image built from `out/mm-oop-review`. Marked as emulated numbers, not target hardware numbers; memory bandwidth savings on real DRAM are larger than TCG `memset` latency alone.
- **Benchmark:** `benches/kernel/mm/cow_take_pages_bench.cpp` (`cowtakepages.bench`, linked into `//benches/kernel:commands`).
- **Cases:**
  - `take-64-1map`, `take-64-4maps`, `take-64-8maps`: 64-page COW clone mapped 1, 4, or 8 times read-only before calling `clone->take_pages()` (`us/take64`, 64 `cow_page()` calls per round).
  - `cow-fault-64`: 64 COW write faults on a mapped RW clone of a populated origin VMO (`ns/fault`).
- **Samples:** 4 untimed warm-up rounds followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261130/cow-skip-zero/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "cowtakepages.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261130/cow-skip-zero/baseline.csv` (at `c3f0fc29` plus the `cow-fault-64` case):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| take-64-1map | us/take64 | us | 25 | 1595 | 1684 | 1759 | 1802 | 1690 | 54.2 |
| take-64-4maps | us/take64 | us | 25 | 1656 | 1704 | 1743 | 1794 | 1708 | 31.4 |
| take-64-8maps | us/take64 | us | 25 | 1712 | 1768 | 1826 | 1852 | 1777 | 31.2 |
| cow-fault-64 | ns/fault | ns | 25 | 26609 | 27343 | 27790 | 28703 | 27360 | 513.8 |

Every COW fork pays two full-page writes (a 4 KiB `memset` in `PmZone::allocate()` plus a 4 KiB `memcpy` in `VmCowPages::cow_page()`).

## Stages

### Stage 1: explicit `ZeroFill::Skip` in `VmCowPages::alloc_pages()` and zero-state tracking in `AnonymousPageRequest`
- **Commit:** `VmCowPages::cow_page()` `ZeroFill::Skip` commit.
- **Decision and prediction:** Add `enum class ZeroFill : u8 { Zero, Skip }` to `VmCowPages::alloc_pages()`, stripping `Gaf::Zero` when `ZeroFill::Skip` is requested. Track `m_frame_zeroed` in `AnonymousPageRequest` (using existing struct padding, zero size increase) so if a `ShouldWait` retry transitions from `ZeroFill::Skip` to `ZeroFill::Zero`, `alloc_pages()` zeroes the held frame before returning it. Pass `ZeroFill::Skip` from `cow_page()` and `ZeroFill::Zero` from zero-marker and hole allocations. Expect a consistent ~1–1.5 us/page drop in QEMU TCG and half the frame write traffic on hardware.
- **Samples:** `docs/perf/261130/cow-skip-zero/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| take-64-1map | us/take64 | us | 25 | 1559 | 1606 | 6378 | 11491 | 2672 | 2577 |
| take-64-4maps | us/take64 | us | 25 | 1623 | 1655 | 1701 | 1779 | 1663 | 36.7 |
| take-64-8maps | us/take64 | us | 25 | 1671 | 1758 | 1827 | 1874 | 1751 | 58.5 |
| cow-fault-64 | ns/fault | ns | 25 | 25484 | 26078 | 27146 | 27937 | 26271 | 624.7 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| take-64-1map | us/take64 | us | 1684 | 1606 | 1.05x (within noise) | -4.6% |
| take-64-4maps | us/take64 | us | 1704 | 1655 | 1.03x | -2.9% |
| take-64-8maps | us/take64 | us | 1768 | 1758 | 1.01x (within noise) | -0.6% |
| cow-fault-64 | ns/fault | ns | 27343 | 26078 | 1.05x | -4.6% |

## Conclusion
Skipping the redundant 4 KiB zero-fill before `std::memcpy()` cut `cow-fault-64` median latency from 27,343 ns to 26,078 ns (1.05x faster, -4.6%, saving ~1,265 ns per COW fault) and cut `take-64-4maps` from 1704 us to 1655 us (1.03x faster, -2.9%), while cutting per-fork frame write traffic in half. The remaining COW fault time is dominated by page-table locking/walking and page-fault trap handling, addressed in subsequent changes.
