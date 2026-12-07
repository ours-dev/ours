# tlb-shootdown-and-remap: single-aspace flush ceiling, in-place COW remap, and multi-mapping shootdown batching

**Date**: 2026-12-07

## Delivered

1. **Stage 1 — User-aspace `32`-page flush ceiling, empty-mask short-circuit, and atomic single-PT `remap`** (`2eb50def`):
   - Added empty `m_active_cpus` short-circuiting to `ArchVmAspace::invalidate()` and `ArchVmAspace::invalidate_all()`, and switched user-aspace invalidations exceeding `SINGLE_PAGE_FLUSH_CEILING` (`32` pages) to a whole-aspace `%cr3` reload (`arch::tlb_invalidate_all()`).
   - Added `page_tables::RemapFlush`, `X86PageTableImpl::try_remap_single_pt()` / `remap_one()`, `PageTable::remap_page()`, and `ArchVmAspace::remap()` / `invalidate_local()`, replacing `VmMapping::remap_locked()`'s two-step `unmap + map` with a single-lock atomic PTE overwrite that skips cross-CPU IPIs on `RemapFlush::None` and `RemapFlush::LocalOnly`.
   - Added `Remap.ClassifiesAbsentWideningFrameChangeAndLargeLeafSplit` (`page_tables_test.cpp`) and `TlbShootdown.*` SMP kernel tests (`tlb_shootdown_test.cpp`).
2. **Stage 2 — Multi-mapping `TlbShootdownBatch` across VMO range changes** (this commit):
   - Added stack-allocated `TlbShootdownBatch` in `ours/mm/arch_vm_aspace.hpp` and `arch_vm_aspace.cpp`, coalescing page-table invalidations across multiple mappings and multiple user address spaces (matching each target CPU's active `%cr3` root in the IPI handler and applying the `32`-page `%cr3`-reload ceiling per address space).
   - Wired `TlbShootdownBatch` through `VmObjectPaged::operate_views_locked()`, `VmObject::range_change_locked()`, and `VmMapping::range_change_locked_object()` so all affected mappings and slice views update their PTEs first and flush in one IPI round before releasing the VMO lock.
   - Extended `TlbShootdown.*` with `MultiMappingAndSliceCloneBatchesWriteStrippingOnSmp`, cleared `docs/repairs/261002/x86-mm.md` item 3 and `docs/repairs/261025/arch-paging.md` item 3, and published `docs/perf/261207/tlb-shootdown.md` with raw CSV sample sets.

## Verification

- **Static checks**:
  - `python3 scripts/format_cpp.py --check`, `python3 scripts/format_gn.py --check`, and `python3 scripts/lint_docs.py --changed`: 0 violations.
  - `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review` across all touched sources and headers: 0 diagnostics.
- **Boot and test checks**:
  - `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
    - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
    - `rel PASS (4.8s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
    - `host-tests PASS (186 passed, 0 failed)`
  - `python3 scripts/kshell_run.py --out out/mm-oop-review`:
    - `ktest sel=TlbShootdown.*`: `ran=3 passed=3 failed=0`
    - `ktest sel=VmoSnapshot.*`: `ran=1 passed=1 failed=0`
    - `ktest sel=LargePage.*`: `ran=1 passed=1 failed=0`
    - `ktest sel=VmaPhys.*`: `ran=1 passed=1 failed=0`
    - `ktest sel=PageSource.*`: `ran=1 passed=1 failed=0`
- **Performance measurements (`25` samples at `log verb=level level=info`, `docs/perf/261207/tlb-shootdown.md`)**:
  - `smp-unmap-256`: `92,000 ns` -> `40,000 ns` (**`2.30x`**, `-56.5%`)
  - `smp-unmap-1024`: `243,000 ns` -> `49,000 ns` (**`4.96x`**, `-79.8%`)
  - `smp-clone-4map`: `174,000 ns` -> `70,000 ns` (**`2.49x`**, `-59.8%`)
  - `smp-clone-8map`: `321,000 ns` -> `72,000 ns` (**`4.46x`**, `-77.6%`)
  - `smp-cow-remap-64`: `69,859 ns/fault` -> `38,359 ns/fault` (**`1.82x`**, `-45.1%`)
  - Bare-metal hardware TLB refill latency after `%cr3` reload: not measured (`machine: emulated` under QEMU TCG).

## Deviations from the design

- Defined `TlbShootdownBatch` as a standalone `final` class in `ours::mm` (declared in `ours/mm/arch_vm_aspace.hpp`) rather than a nested `ArchVmAspace::ShootdownBatch` type so `ours/mm/vm_mapping.hpp` and `ours/mm/vm_object.hpp` can forward-declare `class TlbShootdownBatch;` without pulling architecture page-table headers into every VMO user.

## Found along the way

- `MmuFlagsConv<X86MmuFlags>::from_arch()` always sets `MmuFlags::Present` and `MmuFlags::Readable`, whereas callers pass `MmuFlags` without `MmuFlags::Present`; `try_remap_single_pt()` masks off `MmuFlags::Present` on both sides so `RemapFlush::LocalOnly` triggers accurately on same-frame permission widening (covered by `Remap.ClassifiesAbsentWideningFrameChangeAndLargeLeafSplit`).

## Not done

- Kernel Global shootdown ceiling (`INVPCID` / `CR4.PGE`) and sub-ceiling `2 MiB` leaf invalidation count (`docs/repairs/261025/arch-paging.md` item 2).
- PCID allocation across user context switches (`docs/repairs/261025/arch-paging.md` item 3).
