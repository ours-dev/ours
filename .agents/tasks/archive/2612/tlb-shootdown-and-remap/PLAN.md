# tlb-shootdown-and-remap: single-aspace flush ceiling, in-place COW remap, and multi-mapping shootdown batching

**Date**: 2026-12-07
**Status**: Accepted

## Request

Optimize SMP TLB shootdown scaling and single-page copy-on-write / permission-widening remap (Option A, two stages) following the `tlbshootdown.bench` diagnostic baseline (`docs/repairs/261002/x86-mm.md` item 3 and `docs/repairs/261025/arch-paging.md` items 2–3).

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| SMP TLB shootdown and COW remap scope | (A) Two stages: Stage 1 single-aspace ceiling + empty-target fast exit + in-place `remap` (`LocalOnly` when `pa` is unchanged and permissions only widen), Stage 2 multi-mapping shootdown batching across `range_change_locked()`; (B) Stage 1 only | Option A | None | Option A (2026-12-04) |

## Steps

1. **Stage 1 — Single-aspace shootdown ceiling and in-place COW `remap`**:
   - Short-circuit empty `m_active_cpus` masks in `ArchVmAspace::invalidate()` and `ArchVmAspace::invalidate_all()` before entering `IpiService::sync_exec()`.
   - Switch user-aspace `ArchVmAspace::invalidate(va, n)` to a whole-aspace `%cr3` reload (`arch::tlb_invalidate_all()`) when `n` exceeds `SINGLE_PAGE_FLUSH_CEILING` (`32` pages, with `m_pcid == INVALID_PCID` asserted), keeping per-page `invlpg` for kernel Global mappings.
   - Add atomic single-page `PageTable::remap_page()` and `ArchVmAspace::remap()` (+ `ArchVmAspace::invalidate_local()`) so `VmMapping::remap_locked()` overwrites the leaf PTE in place under a single PT lock hold instead of `unmap` + `map`, skipping cross-CPU shootdowns when the old PTE was absent or mapped the exact same physical frame with no removed permissions, and flushing stale local TLB entries on spurious protection-fault dismissal.
   - Add kernel unit tests (`TlbShootdown.*`) covering large-unmap SMP invalidation, same-frame permission widening under active SMP readers/writers, and COW frame replacement; verify with `clang-tidy` and `boot_check.py`, measure Stage 1 with `tlbshootdown.bench`, and commit.
2. **Stage 2 — Multi-mapping shootdown batching across VMO range changes**:
   - Add stack-allocated `ArchVmAspace::ShootdownBatch` and batched `unmap` / `protect` hooks so `VmCowPages::range_change_locked()` / `VmObject::range_change_locked()` updates all affected mappings' page tables first and executes at most one combined `IpiService::sync_exec()` shootdown while still holding the VMO lock.
   - Extend `TlbShootdown.*` with a multi-mapping `create_clone()` SMP consistency test, write `docs/perf/261207/tlb-shootdown.md` with baseline, Stage 1, and Stage 2 CSVs and `scripts/perf_stats.py` comparisons, update `docs/repairs/261002/x86-mm.md`, `docs/repairs/261025/arch-paging.md`, `docs/changes/261207/`, and `.agents/tasks/tlb-shootdown-and-remap/RESULT.md`, verify with `clang-tidy` and `boot_check.py`, and commit.

## Files

- `.agents/tasks/tlb-shootdown-and-remap/PLAN.md` — two-stage plan and verification matrix
- `.agents/tasks/tlb-shootdown-and-remap/RESULT.md` — final delivery summary and measurements
- `kernel/arch/x86/lib/page_tables/include/page_tables/page_tables.hpp` — single-PT atomic in-place `try_remap_single_pt()` classifying `RemapFlush` (`None`, `LocalOnly`, `Shootdown`) from the overwritten PTE
- `kernel/arch/x86/kernel/include/ours/arch/x86/page_table.hpp` — declare `PageTable::remap_page()` and `PageTable::RemapFlush`
- `kernel/arch/x86/mm/page_table.cpp` — implement `PageTable::remap_page()` with large-leaf split fallback
- `kernel/arch/x86/mm/include/ours/mm/arch_vm_aspace.hpp` — declare `ArchVmAspace::remap()`, `ArchVmAspace::invalidate_local()`, and (Stage 2) `ArchVmAspace::ShootdownBatch`
- `kernel/arch/x86/mm/arch_vm_aspace.cpp` — implement empty-mask fast exit, `32`-page user flush ceiling, `remap()`, and (Stage 2) `ShootdownBatch`
- `kernel/mm/include/ours/mm/vm_mapping.hpp` — update `remap_locked()` doc comment and (Stage 2) batched `range_change_locked_object()` overload
- `kernel/mm/vm_mapping.cpp` — switch `remap_locked()` to `ArchVmAspace::remap()`, flush local TLB on spurious protection-fault dismissal, and (Stage 2) batch `range_change_locked_object()`
- `kernel/mm/include/ours/mm/vm_object.hpp` — (Stage 2) batched `range_change_locked()` helper
- `kernel/mm/vm_object.cpp` — (Stage 2) flush `ShootdownBatch` across single-view `range_change_locked()`
- `kernel/mm/vm_object_paged.cpp` — (Stage 2) share one `ShootdownBatch` across all views in `operate_views_locked()`
- `kernel/tests/tlb_shootdown_test.cpp` — `TlbShootdown.*` SMP correctness and concurrency tests
- `kernel/tests/BUILD.gn` — wire `kernel_test("tlb_shootdown")` into `//kernel/tests`
- `docs/repairs/261002/x86-mm.md` — clear resolved item 3
- `docs/repairs/261025/arch-paging.md` — clear resolved item 3 and update item 2 scope
- `docs/changes/261207/x86-mm.md` — change records for Stage 1 and Stage 2
- `docs/perf/261207/tlb-shootdown.md` — performance report and raw CSVs

## Test plan

- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on every modified/added C++ source file: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=TlbShootdown.*" vmosnapshot.test largepage.test vmaphys.test pagesource.test`: all pass with `0` failures.
- `tlbshootdown.bench csv samples=25` at `log verb=level level=info` after Stage 1 and Stage 2, analyzed via `python3 scripts/perf_stats.py --compare`.
