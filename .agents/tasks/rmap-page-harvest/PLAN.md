# rmap-page-harvest: invert page-aging harvest to source-backed VmCowPages reverse mappings

**Date**: 2026-12-07
**Status**: Accepted

## Request

Resolve `docs/repairs/261030/mm.md` item 2 from first principles (Architecture A, approved 2026-12-07): invert hardware Accessed-bit harvesting from a top-down scan of all user address spaces (`VmAspace::harvest_all_user_accessed()`) to a reverse-mapping walk driven solely by source-backed `VmCowPages` (`views -> VmObject::m_mappings`), clipped to resident page spans and paired with `TlbShootdownBatch` exact cleared-page invalidation.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Page-aging harvest architecture | (A) Reclaimable `VmCowPages` rmap-driven harvest + `TlbShootdownBatch` exact cleared-page shootdown, removing `VmAspace::harvest_*`; (B) Lazy per-page rmap check only at eviction time (2-state age) | Architecture A | None | Architecture A (2026-12-07) |

## Steps

1. **Stage 1 — Invert harvest from `VmAspace` to source-backed `VmCowPages` reverse mappings**:
   - Track live source-backed `VmCowPages` in an intrusive list (`with_source()` links, `~VmCowPages()` unlinks, iterated hand-over-hand with `Arc::try_adopt()`).
   - Fast-exit in `PageQueues::harvest_accessed()` when `count(PageKind::Reclaimable) == 0`, and have `PageQueues::take_accessed()` return `true` only when at least one sub-frame in the leaf is `PageKind::Reclaimable`.
   - Clip each mapping walk to `VmPageList::populated_span()` across `m_representative` and `m_views`, flush affected address spaces once per `VmCowPages`, and remove `VmAspace::harvest_accessed()` and `VmAspace::harvest_all_user_accessed()`.
   - Verify with `clang-tidy`, `boot_check.py`, `PageQueues.*`, and `PageReclaim.*`, measure `pagequeues.bench csv samples=25`, and commit.
2. **Stage 2 — Feed exact cleared-leaf virtual runs into `TlbShootdownBatch`**:
   - Track contiguous virtual runs of leaves whose `PTE.A` bit was actually cleared in `X86PageTableBase::harvest_accessed()` and record only those cleared runs into `TlbShootdownBatch` outside `PageTable::m_lock` (using targeted `invlpg` up to `SINGLE_PAGE_FLUSH_CEILING = 32` instead of whole-aspace `invalidate_all()`).
   - Add host page-table tests and an in-kernel multi-mapping / anonymous-coexistence harvest test in `kernel/tests/page_queues_test.cpp`.
   - Verify with `clang-tidy`, `boot_check.py`, `PageQueues.*`, and `PageReclaim.*`, measure `pagequeues.bench csv samples=25`, clear `docs/repairs/261030/mm.md` item 2, write `docs/perf/261207/page-harvest.md` and `.agents/tasks/rmap-page-harvest/RESULT.md`, and commit.

## Files

- `.agents/tasks/rmap-page-harvest/PLAN.md` — two-stage architecture and test plan
- `.agents/tasks/rmap-page-harvest/RESULT.md` — delivery summary and performance results
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — `populated_span()` `O(1)` occupied chunk bounds
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — `harvest_all_reclaimable_accessed()`, `harvest_accessed()`, and source-list intrusive hook
- `kernel/mm/vm_cow_pages.cpp` — source-backed `VmCowPages` list management and resident-clipped rmap harvest
- `kernel/mm/include/ours/mm/vm_object_paged.hpp` — `harvest_views_locked()` declaration
- `kernel/mm/vm_object_paged.cpp` — `harvest_views_locked()` view clipping and `TlbShootdownBatch` flush
- `kernel/mm/include/ours/mm/vm_object.hpp` — `harvest_mappings_locked()` declaration
- `kernel/mm/vm_object.cpp` — `harvest_mappings_locked()` mapping walk
- `kernel/mm/include/ours/mm/vm_mapping.hpp` — `harvest_accessed_locked_object()` declaration
- `kernel/mm/vm_mapping.cpp` — `harvest_accessed_locked_object()` mapping range clipping and `ArchVmAspace::harvest_accessed()` call
- `kernel/mm/include/ours/mm/vm_aspace.hpp` — remove `harvest_accessed()` and `harvest_all_user_accessed()`
- `kernel/mm/vm_aspace.cpp` — remove `harvest_accessed()` and `harvest_all_user_accessed()`
- `kernel/mm/include/ours/mm/page_queues.hpp` — `mark_accessed_at()` return type and comment updates
- `kernel/mm/page_queues.cpp` — `count(PageKind::Reclaimable) == 0` fast exit, `Reclaimable`-only `take_accessed()`, and call into `VmCowPages::harvest_all_reclaimable_accessed()`
- `kernel/arch/x86/lib/page_tables/include/page_tables/page_tables.hpp` — cleared-leaf virtual run tracking in `harvest_accessed()`
- `kernel/arch/x86/lib/page_tables/test/page_tables_test.cpp` — host unit test for cleared-leaf run tracking and coalescing
- `kernel/arch/x86/kernel/include/ours/arch/x86/page_table.hpp` — pass optional `HarvestRuns *` from `harvest_accessed_pages()`
- `kernel/arch/x86/mm/page_table.cpp` — populate `HarvestRuns` under `m_lock`
- `kernel/arch/x86/mm/include/ours/mm/arch_vm_aspace.hpp` — optional `TlbShootdownBatch *` on `harvest_accessed()`
- `kernel/arch/x86/mm/arch_vm_aspace.cpp` — record cleared virtual runs into `TlbShootdownBatch` after `PageTable::m_lock` release
- `kernel/tests/page_queues_test.cpp` — verify anonymous PTEs stay untouched and multi-mapping reclaimable harvest updates ages accurately
- `docs/repairs/261030/mm.md` — remove resolved item 2
- `docs/changes/261207/mm.md` — change records for Stage 1 and Stage 2
- `docs/changes/261207/x86-mm.md` — change record for Stage 2 x86 cleared-run `TlbShootdownBatch` integration
- `docs/perf/261207/page-harvest.md` — performance report and raw CSV sample sets

## Test plan

- `prebuilt/clang/llvm-23/bin/clang-tidy` on all touched C++ headers and sources: `0` diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pagequeues.bench csv samples=25" "ktest sel=PageQueues.*" "ktest sel=PageReclaim.*"`: `0` failures, analyzed via `python3 scripts/perf_stats.py --compare`.
