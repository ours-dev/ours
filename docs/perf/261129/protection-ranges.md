# protection-ranges: performance report

**Date**: 2026-11-29
**Status**: Done

## Question
`ProtectionRanges` previously allocated a 632-byte `BTree` node on the heap inside `init()` for every `VmMapping` (even though almost every mapping has a single uniform `MmuFlags` for its entire lifetime), walked that heap `BTree` on every `VmMapping::page_fault()`, stored redundant `base` and `end` bounds in each 24-byte `Region`, and swept the entire `BTree` inside `coalesce()` on every `update()` ($O(N \log N)$ per update, $O(N^2 \log N)$ when carving many guard pages). The user asked to redesign it from first principles without sacrificing multi-regime scalability.

## Method
- **Machine and build:** Apple Silicon macOS host (`arm64`, clang 23 `-O2`, host toolchain via `out/mm-oop-review`). Marked as host numbers, not x86-64 target hardware numbers; allocation counts and live heap bytes are architecture-independent.
- **Benchmark:** `benches/kernel/mm/protection_ranges_bench.cpp` (`host/obj/benches/kernel/mm/protection-ranges-bench`).
- **Cases:**
  - `init-single`: `init()` of 4096 single-regime mappings (`ns/init`, `allocs/init`, `live-bytes/mapping`).
  - `lookup-single`: 200,000 single-page `make_enumerator(va, PAGE).next()` lookups on a single-regime mapping (`ns/lookup`).
  - `protect-full`: 50,000 full-window `RW <-> RX` `update()` calls on a single-regime mapping (`ns/update`).
  - `protect-guard-512`: carving 512 alternating zero-permission guard pages (1025 regimes) inside one mapping (`ns/512splits`).
  - `lookup-1025-regimes`: 200,000 pseudo-random single-page lookups across the 1025-regime mapping (`ns/lookup`).
- **Samples:** 1 untimed warm-up round followed by 30 measured rounds per case. Raw CSV files live in `docs/perf/261129/protection-ranges/`.
- **Command:** `out/mm-oop-review/host/obj/benches/kernel/mm/protection-ranges-bench csv rounds=30`

## Baseline
Raw samples: `docs/perf/261129/protection-ranges/baseline.csv` (at `7492c60c` plus `protection-ranges-bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| init-single | ns/init | ns | 30 | 38.7 | 45.4 | 50.1 | 72.2 | 46.3 | 7.34 |
| init-single | allocs/init | count | 30 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| init-single | live-bytes/mapping | bytes | 30 | 632.0 | 632.0 | 632.0 | 632.0 | 632.0 | 0 |
| lookup-single | ns/lookup | ns | 30 | 5.83 | 8.07 | 9.70 | 10.6 | 8.19 | 1.40 |
| protect-full | ns/update | ns | 30 | 12.7 | 14.6 | 15.8 | 15.9 | 14.5 | 1.04 |
| protect-guard-512 | ns/512splits | ns | 30 | 1866917 | 1904104 | 2045771 | 2233000 | 1940118 | 86239 |
| lookup-1025-regimes | ns/lookup | ns | 30 | 23.9 | 24.3 | 25.9 | 28.8 | 24.8 | 1.22 |

Every single-regime `VmMapping` consumes 1 heap allocation and 632 heap bytes just to record one `MmuFlags`. Carving 512 guard pages takes 1.90 ms because `coalesce()` rescans the whole tree on every update.

## Stages

### Stage 1: inline single-regime fast path, 16-byte `Region`, and $O(K + \log N)$ local coalesce
- **Commit:** `ProtectionRanges` redesign commit.
- **Decision and prediction:** Store `m_default_flags` inline so `m_regions` stays empty (0 heap bytes) whenever the window has a single regime; materialize `m_regions` lazily on the first partial split and collapse back to inline mode (`m_regions.clear()`) whenever coalescing returns to 1 regime. Drop redundant `Region::end` (24B -> 16B), replace whole-window `coalesce()` with local $O(K + \log N)$ interior erasure plus left/right neighbour checks, eliminate the pre-scan loop in `make_enumerator()`, and add direct `flags_at(va)` for `VmMapping::page_fault()`.
- **Samples:** `docs/perf/261129/protection-ranges/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| init-single | ns/init | ns | 30 | 4.43 | 4.53 | 4.67 | 5.91 | 4.61 | 0.34 |
| init-single | allocs/init | count | 30 | 0 | 0 | 0 | 0 | 0 | 0 |
| init-single | live-bytes/mapping | bytes | 30 | 0 | 0 | 0 | 0 | 0 | 0 |
| lookup-single | ns/lookup | ns | 30 | 2.62 | 3.49 | 5.09 | 5.27 | 3.65 | 0.79 |
| protect-full | ns/update | ns | 30 | 5.21 | 6.92 | 7.08 | 8.06 | 6.66 | 0.62 |
| protect-guard-512 | ns/512splits | ns | 30 | 140542 | 141938 | 170696 | 244292 | 152982 | 24241 |
| lookup-1025-regimes | ns/lookup | ns | 30 | 22.3 | 23.1 | 30.0 | 37.3 | 24.5 | 3.72 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| init-single | ns/init | ns | 45.4 | 4.53 | 10.02x | -90.0% |
| init-single | allocs/init | count | 1.00 | 0 | - | - |
| init-single | live-bytes/mapping | bytes | 632.0 | 0 | - | - |
| lookup-single | ns/lookup | ns | 8.07 | 3.49 | 2.31x | -56.8% |
| protect-full | ns/update | ns | 14.6 | 6.92 | 2.12x | -52.7% |
| protect-guard-512 | ns/512splits | ns | 1904104 | 141938 | 13.42x | -92.5% |
| lookup-1025-regimes | ns/lookup | ns | 24.3 | 23.1 | 1.05x (within noise) | -4.9% |

## Conclusion
Single-regime `VmMapping` initialization dropped from 45.4 ns and 632 heap bytes (1 allocation) to 4.53 ns and 0 heap bytes (0 allocations, 10.02x faster). Single-regime lookup is 2.31x faster (-56.8%), full-window `protect()` is 2.12x faster (-52.7%), and carving 512 alternating guard pages is 13.42x faster (-92.5%) while preserving $O(\log N)$ multi-regime scalability.
