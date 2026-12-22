# pmm-contiguous-alloc: two-stage contiguous PMM zeroing and dyadic tail sub-block return

**Date**: 2026-12-07

## Delivered

- **`6c9433fd`** — `perf(mm): zero only kept frames in alloc_frames_contiguous`:
  - Deferred `Gaf::Zero` in `mm::alloc_frames_contiguous()` (`kernel/mm/pmm.cpp`) whenever `n < (1 << order)` so only the `n` kept frames are zero-filled via `std::memset()`, leaving the exact power-of-two `n == (1 << order)` path untouched.
  - Added a 16-round `0xa5` dirty-frame reuse check to `VmoContiguous.CreatesContiguousMemory` (`kernel/tests/vmo_contiguous_test.cpp`).
- **Stage 2 commit** — `perf(mm): return contiguous tail frames as aligned buddy sub-blocks`:
  - Replaced `split_block(block)` and `2^order - n` individual order-0 `free_block()` calls in `mm::alloc_frames_contiguous()` with `block->clear_block()`, order-0 stamping on `[0, n)`, and maximal aligned power-of-two sub-block returns (`popcount(2^order - n) <= order <= 10` calls) over `[n, 2^order)`.
  - Added multi-order odd/aligned surplus conservation loops (`17` pages and `1` page at `2 MiB` alignment) to `kernel/tests/vmo_contiguous_test.cpp`.
  - Cleared `docs/repairs/261031/mm.md` item 1 and published `docs/perf/261207/pmm-contiguous.md` with raw CSV sample sets (`baseline.csv`, `stage-1.csv`, `stage-2.csv`).

## Verification

- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$' kernel/mm/pmm.cpp kernel/tests/vmo_contiguous_test.cpp`: `0` diagnostics in user code on both stages.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
  - Stage 1: `dbg PASS (5.9s)`, `rel PASS (4.8s)`, `host-tests PASS (186/186)`.
  - Stage 2: `dbg PASS (5.9s)`, `rel PASS (5.1s)`, `host-tests PASS (186/186)`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pmm.bench csv samples=25" "ktest sel=VmoContiguous.*" "ktest sel=PmNode.*"`:
  - `VmoContiguous.CreatesContiguousMemory`: `1/1 PASS`, `0` frames leaked.
  - `PmNode.*`: `6/6 PASS`, `0` failed (`15` multi-node cases skipped on single-node machine).
- `pmm.bench` results (`n = 25`, QEMU x86-64 TCG `CPU=Nehalem`, 4 CPUs, via `scripts/perf_stats.py`):
  - `contig-1-align2m-zero`: `732,437 ns` (baseline) -> `326,062 ns` (Stage 1, **`2.25x`**) -> `18,125 ns` (Stage 2, **`17.99x`** over Stage 1, **`40.41x`** over baseline, `-97.5%`).
  - `contig-17-zero`: `47,625 ns` (baseline) -> `40,078 ns` (Stage 1, **`1.19x`**) -> `33,812 ns` (Stage 2, **`1.41x`** over baseline, `-29.0%`).
  - `contig-16-zero`: `24,671 ns` (baseline) -> `24,875 ns` (Stage 1, `0.99x`, within noise) -> `23,843 ns` (Stage 2, `1.03x`, within noise).

## Deviations from the design

- In Stage 1, `Gaf::Zero` is deferred only when `n < (1 << order)` rather than unconditionally on all calls, so exact power-of-two contiguous allocations (`n == (1 << order)`, such as `contig-16-zero`) continue to use `prepare_alloc()`'s inline word-fill path without an extra function call or branch under non-ERMS `CPU=Nehalem` TCG emulation.

## Found along the way

- While testing an inline `std::fill_n` zeroing loop inside `alloc_frames_contiguous()` on QEMU TCG, the unrolled loop straddled the `0x7efff -> 0x7f000` 4 KiB guest code-page boundary, preventing QEMU TCG Translation Block direct-chaining and adding `~22 us` per 1,024-iteration call; keeping `prepare_alloc()` for `n == nr_frames` and calling `std::memset()` (inside a single code page and boot-patched for ERMS on real hardware) for `n < nr_frames` avoided the artifact completely.

## Not done

- Hardware-counter / ERMS bare-metal profiling of `pmm.bench` (not measured; QEMU TCG used for deterministic relative verification).
