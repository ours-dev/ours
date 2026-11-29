# alloc-policy-interleave: performance report

**Date**: 2026-11-29
**Status**: Done

## Question
`AllocPolicy::nth_node()` iterated every set bit in `NodeMask` through `NodeMask::for_each()` even after reaching the `n`th set bit, and `AllocPolicy::place()` checked `round.any()` and then called `round.count()` separately. How much latency does an early-stopping word-popcount `ustl::BitSet::find_nth_set()` save on multi-node `AllocPolicy::Kind::Interleave` placement?

## Method
- **Machine and build:** Apple Silicon macOS host (`arm64`, clang 23 `-O2`, host toolchain via `out/mm-oop-review`, built with `-DMM_NUMA=1`). Marked as host numbers, not x86-64 target hardware numbers.
- **Benchmark:** `benches/kernel/mm/alloc_policy_bench.cpp` (`host/obj/benches/kernel/mm/alloc-policy-bench`).
- **Cases:**
  - `interleave-first-of-32`: 2,000,000 `AllocPolicy::place()` calls selecting rank `0` out of 32 allowed NUMA nodes (`ns/place`), with a compiler barrier preventing constant folding of `turn`.
  - `interleave-cycle-32`: 2,000,000 `AllocPolicy::place()` calls cycling uniformly across all 32 allowed NUMA nodes (`ns/place`).
- **Samples:** 1 untimed warm-up round followed by 30 measured rounds per case. Raw CSV files live in `docs/perf/261129/alloc-policy-interleave/`.
- **Command:** `out/mm-oop-review/host/obj/benches/kernel/mm/alloc-policy-bench csv rounds=30`

## Baseline
Raw samples: `docs/perf/261129/alloc-policy-interleave/baseline.csv` (at `7edd55ac` plus `alloc-policy-bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| interleave-first-of-32 | ns/place | ns | 30 | 11.3 | 11.3 | 11.4 | 14.3 | 11.5 | 0.58 |
| interleave-cycle-32 | ns/place | ns | 30 | 11.3 | 11.3 | 11.4 | 11.4 | 11.3 | 0.04 |

Both cases take 11.3 ns/place regardless of rank because `for_each()` always walks all 32 set bits to exhaustion.

## Stages

### Stage 1: `ustl::BitSet::find_nth_set()` with word-level `popcount` skip and immediate `countr_zero` exit
- **Commit:** `AllocPolicy::nth_node()` early-exit commit.
- **Decision and prediction:** Add `ustl::BitSet::find_nth_set(Size n, Index fallback)` that skips whole 64-bit words via `ustl::popcount()`, clears only `n` trailing set bits inside the matching word, and returns immediately via `ustl::countr_zero()`. Also reuse a single `round.count()` result in `AllocPolicy::place()` instead of calling `any()` and `count()` separately.
- **Samples:** `docs/perf/261129/alloc-policy-interleave/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| interleave-first-of-32 | ns/place | ns | 30 | 0.35 | 0.43 | 0.52 | 0.54 | 0.43 | 0.0581 |
| interleave-cycle-32 | ns/place | ns | 30 | 3.97 | 4.06 | 4.66 | 5.46 | 4.20 | 0.35 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| interleave-first-of-32 | ns/place | ns | 11.3 | 0.43 | 26.37x | -96.2% |
| interleave-cycle-32 | ns/place | ns | 11.3 | 4.06 | 2.79x | -64.1% |

## Conclusion
Replacing the full-mask `for_each()` scan with `BitSet::find_nth_set()` cut `interleave-first-of-32` from 11.3 ns to 0.43 ns (26.37x faster, -96.2%) and cut average uniform cycling across 32 nodes (`interleave-cycle-32`) from 11.3 ns to 4.06 ns (2.79x faster, -64.1%), while scaling cleanly to multi-word bitsets by skipping whole 64-bit words via `popcount()`.
