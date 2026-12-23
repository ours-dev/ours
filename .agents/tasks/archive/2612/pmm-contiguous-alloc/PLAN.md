# pmm-contiguous-alloc: zero only kept pages and return contiguous tail in power-of-two blocks

**Date**: 2026-12-07
**Status**: Accepted

## Request

Optimize `mm::alloc_frames_contiguous()` (`docs/repairs/261031/mm.md` item 1, Option A) in two measured stages: first avoid zeroing the discarded `[n, 2^order)` tail of the buddy block, then return `[n, 2^order)` as maximal aligned power-of-two sub-blocks instead of splitting and freeing `2^order - n` single frames one by one.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| `alloc_frames_contiguous()` tail zeroing and release | (A) Zero only kept `n` pages + return tail `[n, 2^order)` as aligned `2^k` sub-blocks; (B) Zero only kept `n` pages, keep order-0 tail release | Option A | None | Option A (2026-12-07) |

## Steps

1. **Stage 1 — Zero only the `n` kept frames**:
   - Strip `Gaf::Zero` from the underlying `alloc_frames(flags & ~Gaf::Zero, order, home)` call in `mm::alloc_frames_contiguous()` and zero only `[block, block + n)` via `std::memset` when `flags & Gaf::Zero` is requested.
   - Strengthen `kernel/tests/vmo_contiguous_test.cpp` to poison frames before reallocation so `Gaf::Zero` on kept frames is explicitly verified even when previously dirty frames are reused.
   - Verify with `clang-tidy`, `boot_check.py`, and `VmoContiguous.*`, measure Stage 1 with `pmm.bench csv samples=25`, and commit.
2. **Stage 2 — Return `[n, 2^order)` in maximal aligned `2^k` buddy sub-blocks**:
   - Clear the outer block's compound offsets once, stamp only `[0, n)` as order-0 kept frames, and partition `[n, 2^order)` into at most `order` maximal aligned dyadic sub-blocks (`k = min(countr_zero(idx), bit_width(nr_frames - idx) - 1)`), stamping each with `make_block(k)` and returning it via `free_block()`.
   - Verify with `clang-tidy`, `boot_check.py`, and `VmoContiguous.*`, measure Stage 2 with `pmm.bench csv samples=25`, clear `docs/repairs/261031/mm.md` item 1, publish `docs/perf/261207/pmm-contiguous.md`, `docs/changes/261207/mm.md`, and `.agents/tasks/pmm-contiguous-alloc/RESULT.md`, and commit.

## Files

- `.agents/tasks/pmm-contiguous-alloc/PLAN.md` — two-stage plan and verification steps
- `.agents/tasks/pmm-contiguous-alloc/RESULT.md` — final delivery summary and measurements
- `kernel/mm/pmm.cpp` — zero only kept `n` frames (Stage 1) and release `[n, 2^order)` as aligned power-of-two sub-blocks (Stage 2)
- `kernel/tests/vmo_contiguous_test.cpp` — dirty-reuse zeroing and dyadic tail-return checks across odd/aligned sizes
- `docs/repairs/261031/mm.md` — remove resolved item 1
- `docs/changes/261207/mm.md` — change records for Stage 1 and Stage 2
- `docs/perf/261207/pmm-contiguous.md` — performance report and raw CSV sample sets

## Test plan

- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$' kernel/mm/pmm.cpp kernel/tests/vmo_contiguous_test.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=VmoContiguous.*" "log verb=level level=info" "pmm.bench csv samples=25"`: `0` failures, analyzed via `python3 scripts/perf_stats.py --compare`.
