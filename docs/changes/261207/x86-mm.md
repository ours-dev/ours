# x86-mm changes

## Add user-aspace TLB flush ceiling and atomic single-page PTE remap (2026-12-07)

**Files**
- `kernel/arch/x86/lib/page_tables/include/page_tables/page_tables.hpp` — add `RemapFlush` (`None`, `LocalOnly`, `Shootdown`), `try_remap_single_pt()`, and `remap_one()` to overwrite a 4 KiB leaf in place and classify the required TLB invalidation from the overwritten entry
- `kernel/arch/x86/kernel/include/ours/arch/x86/page_table.hpp` — declare `PageTable::RemapFlush` and `PageTable::remap_page()`
- `kernel/arch/x86/mm/page_table.cpp` — implement `PageTable::remap_page()`, executing local `x86_invlpg(va)` before re-enabling interrupts when `RemapFlush::LocalOnly` applies
- `kernel/arch/x86/mm/include/ours/mm/arch_vm_aspace.hpp` — declare `ArchVmAspace::remap()` and `ArchVmAspace::invalidate_local()`
- `kernel/arch/x86/mm/arch_vm_aspace.cpp` — short-circuit empty `m_active_cpus` masks in `invalidate()` and `invalidate_all()`, switch user-aspace invalidations exceeding `32` pages to a whole-aspace `%cr3` reload, and implement `remap()` and `invalidate_local()`
- `kernel/mm/include/ours/mm/vm_mapping.hpp` — update `VmMapping::remap_locked()` documentation for in-place replacement
- `kernel/mm/vm_mapping.cpp` — switch `remap_locked()` from `unmap` + `map` to `ArchVmAspace::remap()`, and flush the local TLB entry on spurious present-fault dismissal
- `kernel/arch/x86/lib/page_tables/test/page_tables_test.cpp` — add `Remap.ClassifiesAbsentWideningFrameChangeAndLargeLeafSplit` host test
- `kernel/tests/tlb_shootdown_test.cpp` — add `TlbShootdown.*` SMP kernel tests for above-ceiling unmaps, same-frame permission widening, and COW frame replacement
- `kernel/tests/BUILD.gn` — wire `kernel_test("tlb_shootdown")` into `//kernel/tests`
- `.agents/tasks/tlb-shootdown-and-remap/PLAN.md` — record the two-stage TLB shootdown and COW remap plan

**Symptom**
`tlbshootdown.bench` showed user-aspace SMP `unmap` latency scaling linearly past `64` pages (`smp-unmap-16`: `39 us`, `smp-unmap-256`: `92 us`, `smp-unmap-1024`: `243 us`) and `smp-cow-remap-64` spending `69.9 us/fault` (`~31 us/fault` above the `~37 us` single-IPI floor) while `VmMapping::remap_locked()` performed `unmap(va, 1)` followed by `map(va, pa, 1)`.

**Cause**
1. `ArchVmAspace::invalidate(va, n)` looped `arch::x86_invlpg` over all `n` pages inside every target CPU's interrupt handler with no page-count ceiling, even though user address spaces allocate no PCID and never mark user leaves `Global`, so reloading `%cr3` once drops every user TLB entry on a target CPU in a single serializing instruction. It also entered `IpiService::sync_exec()` (toggling interrupts and reading `Cpu::online_mask()`) even when `m_active_cpus` was empty.
2. `VmMapping::remap_locked()` replaced a single 4 KiB PTE by calling `arch_aspace.unmap(va, 1)` (taking the leaf PT lock, zeroing the PTE to create a transient unmapped hole, and issuing a shootdown) and then `arch_aspace.map(va, pa, 1, ErrorIfExisting)` (walking and locking the leaf PT a second time). Moreover, when the physical frame did not change and permissions only widened (for example sole-owner COW reuse or `RO -> RW` / `NX -> X`), it still issued a cross-CPU shootdown IPI even though remote CPUs holding narrower translations can at most fault once and refresh locally.

**Change**
1. Added `SINGLE_PAGE_FLUSH_CEILING = 32` and empty-mask short-circuiting to `ArchVmAspace::invalidate()` (and empty-mask short-circuiting to `ArchVmAspace::invalidate_all()`):

```cpp
// kernel/arch/x86/mm/arch_vm_aspace.cpp
if (m_kind == VmasKind::User) {
    DEBUG_ASSERT(m_pcid == INVALID_PCID, "user TLB shootdown assumes no PCID");
    std::atomic_thread_fence(std::memory_order_seq_cst);
    targets = m_active_cpus.load(std::memory_order_relaxed);
    if (targets.none()) {
        return;
    }
    if (n > SINGLE_PAGE_FLUSH_CEILING) {
        IpiService::sync_exec(targets, [](void *) { arch::tlb_invalidate_all(); }, nullptr);
        return;
    }
}
```

2. Added `X86PageTableImpl::try_remap_single_pt()` / `remap_one()`, `PageTable::remap_page()`, and `ArchVmAspace::remap()` so `VmMapping::remap_locked()` overwrites the leaf PTE in one lock hold, flushes `x86_invlpg(va)` locally before re-enabling interrupts when `RemapFlush::LocalOnly` holds (`address(old_entry) == pa`, no removed permissions, identical `User`/`Discache` domain), and runs `invalidate(va, 1)` only on `RemapFlush::Shootdown`. Added `arch_aspace.invalidate_local(va)` on the spurious-fault dismissal branches in `VmMapping::page_fault()`.

**Reference**
Linux `flush_tlb_mm_range()` and `tlb_single_page_flush_ceiling` (`arch/x86/mm/tlb.c`), `ptep_set_access_flags()` (`arch/x86/mm/pgtable.c`, skipping remote shootdowns when only widening access bits on the same PFN); Zircon `X86PageTableBase::PendingTlbInvalidation` (`zircon/kernel/arch/x86/page_tables/include/arch/x86/page_tables/page_tables.h`).

**Verification**
- `python3 scripts/format_cpp.py --check`, `python3 scripts/format_gn.py --check`, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review`, and `python3 scripts/lint_docs.py --changed`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
  - `dbg PASS (6.7s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.6s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, including Remap.ClassifiesAbsentWideningFrameChangeAndLargeLeafSplit)`
- `kshell_run.py`: `TlbShootdown.*` (`2/2` passed), `VmoSnapshot.*` (`1/1`), `LargePage.*` (`1/1`), `VmaPhys.*` (`1/1`).
- Stage 1 `tlbshootdown.bench` (`25` samples at `log verb=level level=info`, `scripts/perf_stats.py --compare`):
  - `smp-unmap-256`: `92,000 ns` -> `41,000 ns` (**`2.24x`**, `-55.4%`)
  - `smp-unmap-1024`: `243,000 ns` -> `50,000 ns` (**`4.86x`**, `-79.4%`)
  - `smp-cow-remap-64`: `69,859 ns/fault` -> `39,031 ns/fault` (**`1.79x`**, `-44.1%`)

**Deliberately not done**
Did not apply the `%cr3`-reload ceiling to `VmasKind::Kernel`: kernel leaves carry `X86_MMUF_GLOBAL`, which `%cr3` reloads do not flush. Multi-mapping shootdown batching across `VmCowPages::range_change_locked()` lands in Stage 2.

**How it was found**
`tlbshootdown.bench` (`3019ad67`) and `docs/repairs/261002/x86-mm.md` item 3 / `docs/repairs/261025/arch-paging.md` item 2.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is reloading `%cr3` safe as a `> 32`-page flush ceiling for `VmasKind::User` today, and which two invariants (`DEBUG_ASSERT`s) would break that assumption if either kernel Global flags or user PCIDs changed?
2. Why can `RemapFlush::LocalOnly` skip the cross-CPU shootdown IPI when `address(old_entry) == pa` and permissions only widen (`RO -> RW`), whereas `address(old_entry) != pa` (COW copy to a new frame) cannot?
3. Why must `MmuFlags::Present` be masked off when comparing `Format::to_mmu_flags(old_entry, ...)` against the `flags` passed into `try_remap_single_pt()`?

## Batch TLB shootdowns across multi-mapping VMO range changes (2026-12-07)

**Files**
- `kernel/arch/x86/mm/include/ours/mm/arch_vm_aspace.hpp` — declare stack-allocated `TlbShootdownBatch` and add optional `TlbShootdownBatch *batch` parameter to `ArchVmAspace::unmap()` and `protect()`
- `kernel/arch/x86/mm/arch_vm_aspace.cpp` — implement `TlbShootdownBatch::record()` and `TlbShootdownBatch::flush()`, coalescing ranges per user `ArchVmAspace` and flushing all active target CPUs in one `IpiService::sync_exec()` round matched against each CPU's current `%cr3`
- `kernel/mm/include/ours/mm/vm_mapping.hpp` — forward-declare `TlbShootdownBatch` and accept `TlbShootdownBatch &` in `VmMapping::range_change_locked_object()`
- `kernel/mm/vm_mapping.cpp` — pass `&batch` to `arch_aspace.unmap()` and `arch_aspace.protect()` in `range_change_locked_object()`
- `kernel/mm/include/ours/mm/vm_object.hpp` — forward-declare `TlbShootdownBatch` and declare batched `VmObject::range_change_locked()` overload
- `kernel/mm/vm_object.cpp` — gather and flush one `TlbShootdownBatch` across all mappings of a `VmObject`
- `kernel/mm/vm_object_paged.cpp` — share one `TlbShootdownBatch` across the representative VMO and every sibling slice view in `VmObjectPaged::operate_views_locked()`
- `kernel/tests/tlb_shootdown_test.cpp` — add `TlbShootdown.MultiMappingAndSliceCloneBatchesWriteStrippingOnSmp`
- `docs/repairs/261002/x86-mm.md` — remove resolved item 3
- `docs/repairs/261025/arch-paging.md` — remove resolved item 3 and narrow item 2 to `2 MiB` leaf granularity and kernel Global ceilings
- `docs/perf/261207/tlb-shootdown.md` — record baseline, Stage 1, and Stage 2 `tlbshootdown.bench` statistics and raw CSVs
- `.agents/tasks/tlb-shootdown-and-remap/RESULT.md` — summarize delivered commits, verification, and remaining MM candidates

**Symptom**
Cloning, decommitting, or reclaiming pages of a VMO mapped `N` times sent `N` sequential synchronous shootdown IPI rounds (`smp-clone-1map`: `68 us` -> `smp-clone-4map`: `174 us` -> `smp-clone-8map`: `321 us`).

**Cause**
`VmObjectPaged::operate_views_locked()` and `VmObject::range_change_locked()` visited each `VmMapping` in turn, and `VmMapping::range_change_locked_object()` called `arch_aspace.unmap()` or `arch_aspace.protect()`, each of which issued its own `seq_cst` barrier and synchronous `IpiService::sync_exec()` call before touching the next mapping, even though the VMO mutex (`VmCowPages::m_lock`) remains held across the entire notification pass and no physical frame is copied or freed until `range_change_locked()` returns.

**Change**
Added stack-allocated `TlbShootdownBatch` (`MAX_ASPACES = 4`, `MAX_RANGES = 4` per address space, spilling via an intermediate `flush()` if more than `4` distinct user address spaces are touched in one pass, and promoting an address space to a whole-aspace `%cr3` reload once its accumulated pages exceed `SINGLE_PAGE_FLUSH_CEILING = 32` or its discontiguous ranges exceed `MAX_RANGES`):

```cpp
// kernel/mm/vm_object_paged.cpp
auto VmObjectPaged::operate_views_locked(usize const cow_offset, usize const len, RangeOp const op)
    -> void {
    auto const end = cow_offset + std::min(len, ~usize{0} - cow_offset);
    TlbShootdownBatch batch;
    auto const notify = [cow_offset, end, op, &batch](VmObjectPaged &view) -> void {
        view.lock().assert_held();
        auto const first = std::max(cow_offset, view.m_cow_offset);
        auto const last = std::min(end, view.m_cow_offset + view.m_size);
        if (first < last) {
            view.range_change_locked(first - view.m_cow_offset, last - first, op, batch);
        }
    };
    notify(*this);
    for (auto &view: m_views) {
        notify(view);
    }
    batch.flush();
}
```

Inside `TlbShootdownBatch::flush()`, every page-table spin lock has already been released, one `seq_cst` fence orders all PTE stores before reading each address space's `m_active_cpus`, and one `IpiService::sync_exec()` call dispatches to the union of active CPUs, where each CPU matches its live `Cr3::PageTableAddress` against the batch entries (skipping any address space it already context-switched away from) while `VmCowPages::m_lock` is still held.

**Reference**
Zircon `X86PageTableBase::ConsistencyManager` (`zircon/kernel/arch/x86/page_tables/include/arch/x86/page_tables/page_tables.h`); Linux `struct mmu_gather` (`tlb_gather_mmu()` / `tlb_finish_mmu()`, `include/asm-generic/tlb.h`).

**Verification**
- `python3 scripts/format_cpp.py --check`, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review`, and `python3 scripts/lint_docs.py --changed`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
  - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.8s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed)`
- `kshell_run.py`: `TlbShootdown.*` (`3/3` passed, including `MultiMappingAndSliceCloneBatchesWriteStrippingOnSmp`), `VmoSnapshot.*` (`1/1`), `PageSource.*` (`1/1`).
- Stage 2 `tlbshootdown.bench` (`25` samples at `log verb=level level=info`, `docs/perf/261207/tlb-shootdown.md`):
  - `smp-clone-4map`: `157,000 ns` (Stage 1) / `174,000 ns` (baseline) -> `70,000 ns` (**`2.24x`** vs Stage 1, **`2.49x`** vs baseline)
  - `smp-clone-8map`: `283,000 ns` (Stage 1) / `321,000 ns` (baseline) -> `72,000 ns` (**`3.93x`** vs Stage 1, **`4.46x`** vs baseline)

**Deliberately not done**
Did not defer physical frame freeing into `TlbShootdownBatch`: every `VmCowPages` caller already performs `range_change_locked()` synchronously (which flushes the batch before returning) prior to releasing or reusing any `PmFrame`.

**How it was found**
`tlbshootdown.bench` (`smp-clone-1map/4map/8map`, `3019ad67`) and `docs/repairs/261002/x86-mm.md` item 3 / `docs/repairs/261025/arch-paging.md` item 3.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must `TlbShootdownBatch::flush()` execute *after* every `PageTable` spin lock is released yet *before* `VmCowPages::m_lock` is released?
2. Inside `TlbShootdownBatch::flush()`'s IPI callback, why is it safe for a target CPU whose current `%cr3` matches none of the batch's `pgd_phys` entries to return without flushing anything?
3. Why can `TlbShootdownBatch` store raw `ArchVmAspace const *` pointers across `range_change_locked()` without incrementing `VmAspace` reference counts?

## Plumb TlbShootdownBatch into ArchVmAspace::harvest_accessed (2026-12-07)

**Files**
- `kernel/arch/x86/mm/include/ours/mm/arch_vm_aspace.hpp` — add optional `TlbShootdownBatch *batch = nullptr` parameter to `ArchVmAspace::harvest_accessed()`
- `kernel/arch/x86/mm/arch_vm_aspace.cpp` — record harvested mapping spans into `TlbShootdownBatch` when `*cleared != 0` so multi-mapping VMO harvests coalesce cross-CPU TLB shootdowns into one `IpiService::sync_exec()` round

**Symptom**
When page-aging harvest was inverted from `VmAspace` to `VmCowPages` reverse mappings (`VmObjectPaged::harvest_views_locked()`), a source-backed VMO mapped into multiple regions or multiple user address spaces needed a single coalesced TLB shootdown across all affected mappings rather than one `invalidate_all()` IPI round per mapping.

**Cause**
`ArchVmAspace::harvest_accessed()` previously assumed its caller was `VmAspace::harvest_accessed()` (which scanned an entire user address space and called `invalidate_all()` once at the end) and therefore had no `TlbShootdownBatch *` parameter analogous to `ArchVmAspace::unmap()` and `ArchVmAspace::protect()`.

**Change**
Accept `TlbShootdownBatch *batch = nullptr` on `ArchVmAspace::harvest_accessed()` and record `(va, n)` into `*batch` after `PageTable::harvest_accessed_pages()` drops `PageTable::m_lock` whenever `status == Status::Ok && *cleared != 0`:

```cpp
auto ArchVmAspace::harvest_accessed(VirtAddr const va, usize const n, HarvestOptions const action,
                                    AccessedVisitor const visit, void *const context,
                                    usize *const cleared, TlbShootdownBatch *const batch)
    -> Status {
    ...
    auto const status = m_page_table.harvest_accessed_pages(va, n, clear, visit, context, cleared);
    if (status == Status::Ok && *cleared != 0 && batch != nullptr) {
        batch->record(*this, va, n);
    }
    return status;
}
```

**Reference**
Zircon `X86PageTableBase::HarvestMapping()` + `ConsistencyManager` (`zircon/kernel/arch/x86/page_tables/include/arch/x86/page_tables/page_tables.h`), which accumulates TLB invalidations across harvested entries and flushes once when the consistency manager finishes.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='arch_vm_aspace\.hpp$' kernel/arch/x86/mm/arch_vm_aspace.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.5s)`, `rel PASS (5.2s)`, `host-tests PASS (186/186)`.
- `kshell_run.py`: `PageQueues.*` (`1/1 PASS`), `PageReclaim.*` (`1/1 PASS`).

**Deliberately not done**
Recording `(va, n)` for the entire mapping window is refined in Stage 2 to record only the exact contiguous virtual runs of leaves whose `PTE.A` bit was actually cleared (`HarvestRuns`).

**How it was found**
Part of Stage 1 of `rmap-page-harvest` (`docs/repairs/261030/mm.md` item 2).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is `batch->record(*this, va, n)` skipped altogether when `*cleared == 0`?
2. Why must `batch->record(*this, va, n)` run *outside* `PageTable::harvest_accessed_pages()` (after `PageTable::m_lock` is released), given that `TlbShootdownBatch::record()` may spill and call `flush()` when `m_count == MAX_ASPACES`?
3. What happens when a single VMO has 3 mappings in the same user address space and all 3 clear accessed bits during one `harvest_views_locked()` pass?

## Flush exact cleared-leaf virtual runs on page harvest (2026-12-07)

**Files**
- `kernel/arch/x86/lib/page_tables/include/page_tables/page_tables.hpp` — add `HarvestRuns` (`MAX_RUNS = 4`, adjacent-page coalescing, and `overflow` tracking), `try_harvest_single_pt()`, and optional `HarvestRuns *` output on `harvest_accessed()`
- `kernel/arch/x86/lib/page_tables/test/page_tables_test.cpp` — add `HarvestAccessed.RecordsExactClearedRunsCoalescesAndFlagsOverflow` testing coalesced 4 KiB runs, unaccessed/rejected skips, `> 4` run overflow, and `2 MiB` large leaves
- `kernel/arch/x86/kernel/include/ours/arch/x86/page_table.hpp` — expose `PageTable::HarvestRuns` and accept `HarvestRuns *runs = nullptr` on `harvest_accessed_pages()`
- `kernel/arch/x86/mm/page_table.cpp` — try `try_harvest_single_pt()` under the leaf PT lock for `splits_large_leaves()` tables before falling back to `PageTable::m_lock`
- `kernel/arch/x86/mm/arch_vm_aspace.cpp` — record exact cleared `HarvestRuns` into `TlbShootdownBatch` (falling back to `(va, n)` only when `runs.overflow` is set)
- `kernel/tests/page_queues_test.cpp` — verify anonymous `PTE.A` bits stay untouched across rotations and sparse reads across direct and sibling slice mappings update ages accurately
- `docs/repairs/261030/mm.md` — remove resolved item 2 and renumber remaining items
- `.agents/skills/kernel-design/references/mm.md` — document rmap-driven page-aging harvest and exact cleared-run `TlbShootdownBatch` invalidation
- `docs/perf/261207/page-harvest.md` — record baseline, Stage 1, and Stage 2 `pagequeues.bench` statistics and raw CSVs
- `.agents/tasks/rmap-page-harvest/RESULT.md` — summarize delivered commits and verification

**Symptom**
In Stage 1 (`1c3280e2`), touching even `1`–`4` pages inside a `512`-page (`2 MiB`) reclaimable mapping caused `ArchVmAspace::harvest_accessed()` to record the entire `512`-page mapping span `(va, n)` into `TlbShootdownBatch`. Because `512 > SINGLE_PAGE_FLUSH_CEILING (32)`, `TlbShootdownBatch` promoted the invalidation to `arch::tlb_invalidate_all()` (`%cr3` reload across all active CPUs), dropping every hot user TLB entry on those CPUs and spending `77,000 ns` median on `harvest-4k-reclaim-sparse-4`. Furthermore, `PageTable::harvest_accessed_pages()` unconditionally acquired the address-space-wide `PageTable::m_lock` even for single-PT ranges.

**Cause**
`X86PageTableImpl::harvest_accessed()` returned only the scalar count `*cleared` and discarded the virtual addresses (`cursor.va`) of the leaves whose `PTE.A` bits were actually cleared, leaving `ArchVmAspace::harvest_accessed()` no choice other than invalidating the entire `[va, va + n * PAGE_SIZE)` window whenever `*cleared != 0`.

**Change**
1. Added `page_tables::HarvestRuns` (`MAX_RUNS = 4`) to coalesce contiguous cleared leaves (`cursor.va`, `page_size(level) / PAGE_SIZE`) during `harvest_accessed()` and `try_harvest_single_pt()`, flagging `overflow = true` if more than `4` disjoint runs are cleared.
2. Added `try_harvest_single_pt()` on `PageTable::harvest_accessed_pages()` so ranges inside a single level-1 PT lock only `MmuBody::ptl` without taking `PageTable::m_lock`.
3. Updated `ArchVmAspace::harvest_accessed()` to record each cleared `Run` into `TlbShootdownBatch` (or `(va, n)` when `runs.overflow` holds):

```cpp
    auto const status =
        m_page_table.harvest_accessed_pages(va, n, clear, visit, context, cleared, runs_ptr);
    if (status == Status::Ok && *cleared != 0) {
        if (batch != nullptr) {
            if (runs.overflow) {
                batch->record(*this, va, n);
            } else {
                for (usize i = 0; i < runs.count; ++i) {
                    batch->record(*this, runs.runs[i].va, runs.runs[i].pages);
                }
            }
        } ...
    }
```

**Reference**
Zircon `X86PageTableBase::HarvestMapping()` + `PendingTlbInvalidation` (`zircon/kernel/arch/x86/page_tables/include/arch/x86/page_tables/page_tables.h`), which queues each cleared leaf's virtual address into a bounded invalidation array and falls back to `full_shootdown` only on array overflow; Linux `tlb_flush_mmu_tlbonly()` (`arch/x86/mm/tlb.c`).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review`: `0` diagnostics across all touched files.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.6s)`, `rel PASS (5.0s)`, `host-tests PASS (186/186)`.
- `kshell_run.py`: `PageQueues.*` (`1/1 PASS`), `PageReclaim.*` (`1/1 PASS`), `TlbShootdown.*` (`3/3 PASS`).
- `pagequeues.bench` (`n = 25`, `docs/perf/261207/page-harvest.md`):
  - `harvest-4k-reclaim-sparse-4`: `77,000 ns` (Stage 1) -> `54,000 ns` (`-29.9%` median, mean `84.4 us -> 60.9 us`, targeted `4 x invlpg` instead of `%cr3` reload)
  - `harvest-4k-anon-512`: `105,000 ns` (baseline) -> `8,000 ns` (**`13.12x`**, `-92.4%`)
  - `harvest-2m-leaf`: `8,750 ns/leaf` (baseline) -> `875 ns/leaf` (**`10.00x`**, `-90.0%`)

**Deliberately not done**
Kept `HarvestRuns::MAX_RUNS = 4` aligned with `TlbShootdownBatch::MAX_RANGES = 4`: recording more than `4` disjoint runs per mapping would immediately promote the address-space entry in `TlbShootdownBatch` to a full-space `%cr3` reload anyway.

**How it was found**
Stage 2 of `rmap-page-harvest` (`docs/repairs/261030/mm.md` item 2).

**The user's prediction**
None

**Three questions you should be able to answer**
1. On `runs.overflow`, why must `ArchVmAspace::harvest_accessed()` pass `batch->record(*this, va, n)` (the whole scanned mapping window) rather than `batch->record(*this, va, runs.total_pages)`?
2. Why is `cursor.va` inside `walk_range()` and `walk_last_level()` guaranteed to hold the exact virtual base address of `entry` at the point `action(entry, Level, table)` is invoked?
3. Why is `try_harvest_single_pt()` safe to run under `LastLevelGuard` (`MmuBody::ptl`) without holding `PageTable::m_lock` when `find_leaf_table_lockless()` returns `LeafTableLookup::FoundPt`?
