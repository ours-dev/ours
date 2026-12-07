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
