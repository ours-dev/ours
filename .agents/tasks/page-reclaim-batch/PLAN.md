# page-reclaim-batch: batch page eviction and zero-page deduplication by owner

**Date**: 2026-12-07
**Status**: Accepted

## Request

Execute Option A (`按最优方案走`, approved 2026-12-07) for `docs/repairs/261030/mm.md` item 2: eliminate per-page `PageQueues` shard spinlock round-trips, per-page `VmCowPages::m_lock` acquisitions, per-page 4-level page-table walks, per-page cross-CPU TLB shootdown IPIs, and double shootdowns / redundant unmapped 4 KiB zero scans across `PageQueues::reclaim()` and `PageQueues::dedup_zero_pages()`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Page reclaim and zero-dedup batching architecture | (A) Owner-batched isolation (`<= 32` pages) + shared `TlbShootdownBatch` + single-phase `Unmap` zero-dedup; (B) Owner batching keeping two-phase `RemoveWrite -> Unmap` zero-dedup; (C) Option A + `try_lock()` skipping contended VMOs | Option A | None | Option A (2026-12-07) |

## Steps

1. **Benchmark extension & baseline**:
   - Extend `benches/kernel/mm/page_queues_bench.cpp` with `reclaim-4k-unmapped-64`, `reclaim-4k-mapped-64`, `dedup-zero-unmapped-64`, and `dedup-zero-mapped-64` (`64` pages per round, active 4-CPU `HarvestPeerGroup` user aspace for mapped cases), verify, commit, and collect `docs/perf/261207/page-reclaim/baseline.csv` (`25` samples).
2. **Stage 1 — Owner-batched queue isolation, `TlbShootdownBatch` coalescing, and batch queue/PMM release**:
   - Add `PageQueues::RECLAIM_BATCH_SIZE = 32` (matching `TlbShootdownBatch::SINGLE_PAGE_FLUSH_CEILING`), `VmCowPages::ReclaimItem`, `PageQueues::oldest_reclaimable_batch()`, `PageQueues::oldest_zero_fork_batch()`, and `PageQueues::remove_batch()`.
   - Add `TlbShootdownBatch &` overloads on `VmCowPages::range_change_locked()` and `VmObjectPaged::operate_views_locked()`, and implement `VmCowPages::reclaim_pages()` and `VmCowPages::dedup_zero_pages()` coalescing contiguous `PgOff` runs under one `m_lock` hold and freeing frames via `free_frames(&freed_list)`.
   - Verify with `clang-tidy`, `boot_check.py`, `pagequeues.bench`, `PageQueues.*`, and `PageReclaim.*`, collect `stage-1.csv`, and commit.
3. **Stage 2 — Single-phase `Unmap` zero-page deduplication**:
   - Replace the two-phase `RemoveWrite + flush + rescan + Unmap + flush` sequence in `VmCowPages::dedup_zero_pages()` with `scan #1 -> batched Unmap + flush -> (if mapped) scan #2`, retaining non-zero raced pages in `m_pages` on `PageKind::Anonymous` and skipping scan #2 completely when the node has no live mappings.
   - Add multi-page batch reclaim and interleaved dirty/zero batch dedup tests to `kernel/tests/page_reclaim_test.cpp`, remove resolved item 2 from `docs/repairs/261030/mm.md`, update `.agents/skills/kernel-design/references/mm.md`, write `docs/perf/261207/page-reclaim.md` and `RESULT.md`, verify, and commit.

## Files

- `.agents/tasks/page-reclaim-batch/PLAN.md` — three-step plan and verification matrix
- `.agents/tasks/page-reclaim-batch/RESULT.md` — delivery summary and measured gains
- `benches/kernel/mm/page_queues_bench.cpp` — add `reclaim-4k-{unmapped,mapped}-64` and `dedup-zero-{unmapped,mapped}-64`
- `kernel/mm/include/ours/mm/page_queues.hpp` — `RECLAIM_BATCH_SIZE`, batch candidate helpers, and `remove_batch()`
- `kernel/mm/page_queues.cpp` — `oldest_reclaimable_batch()`, `oldest_zero_fork_batch()`, `remove_batch()`, and batched `reclaim()` / `dedup_zero_pages()` loops
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — `ReclaimItem`, `range_change_locked(..., TlbShootdownBatch &)`, `has_mappings_locked()`, `reclaim_pages()`, and `dedup_zero_pages()`
- `kernel/mm/vm_cow_pages.cpp` — batched `reclaim_pages()` and single-phase-`Unmap` `dedup_zero_pages()`
- `kernel/mm/include/ours/mm/vm_object.hpp` — `has_mappings_locked()` query under `m_lock`
- `kernel/mm/include/ours/mm/vm_object_paged.hpp` — `operate_views_locked(..., TlbShootdownBatch &)` and `has_views_mappings_locked()`
- `kernel/mm/vm_object_paged.cpp` — `operate_views_locked(..., TlbShootdownBatch &)` and `has_views_mappings_locked()`
- `kernel/tests/page_reclaim_test.cpp` — batch reclaim and interleaved dirty/zero batch dedup tests
- `docs/repairs/261030/mm.md` — remove resolved item 2
- `.agents/skills/kernel-design/references/mm.md` — update zero-page dedup and batch reclaim note
- `docs/changes/261207/benches.md` — change record for `pagequeues.bench` reclaim/dedup cases
- `docs/changes/261207/mm.md` — change records for Stage 1 and Stage 2
- `docs/perf/261207/page-reclaim.md` — performance report and raw CSV sample sets

## Test plan

- `prebuilt/clang/llvm-23/bin/clang-tidy` on all touched C++ headers and sources: `0` diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pagequeues.bench csv samples=25" "ktest sel=PageQueues.*" "ktest sel=PageReclaim.*" "ktest sel=VmoSnapshot.*"`: `0` failures.
