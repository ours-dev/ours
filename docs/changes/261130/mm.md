# mm changes

## Add per-CPU detached freelist and multi-page slabs to `MemCache` (2026-11-30)

**Files**
- `kernel/mm/object_cache.cpp` — implement cache-line-aligned `MemCache::CpuCache` with frozen active slabs and detached per-CPU freelists (`SlabHandle::detach_freelist`, `return_freelist`, `harvest_active`, `park_active`, `CpuCache::on_mem_cache_free`), add `SLAB_MAX_ORDER = 3` multi-page slab sizing with `m_min_order` OOM fallback, and route local alloc/free through `CpuLocal::Pinned<CpuCache, IrqSave>` with zero `NodeCache::m_lock` on the fast path
- `benches/kernel/mm/slab_bench.cpp` — add `slab.bench` measuring `single-64b-pair`, `single-64b-burst`, `single-1024b-burst`, `smp-64b-burst`, and `smp-cross-cpu-free`
- `benches/kernel/mm/BUILD.gn` — register `slab-bench` kernel source_set
- `benches/kernel/BUILD.gn` — link `mm:slab-bench` into `//benches/kernel:commands`
- `docs/perf/261130/slab-pcpu-freelist.md` — performance report with baseline and stage-1 CSV samples
- `docs/perf/261130/slab-pcpu-freelist/baseline.csv` — baseline QEMU SMP samples (25 rounds)
- `docs/perf/261130/slab-pcpu-freelist/stage-1.csv` — stage-1 QEMU SMP samples (25 rounds)

**Symptom**
Every `MemCache::allocate()` and `MemCache::free()` acquired `NodeCache::m_lock` (`SpinLock + IrqSave`), causing 958–995 ns/pair single-CPU latency and complete serialization across 4 CPUs (`smp-64b-burst`: 906 ns/pair). Medium object caches (such as 512B and 1024B) also used single-page (`order = 0`) slabs holding only 4–8 objects per slab, thrashing PMM slab creation and destruction on short bursts.

**Cause**
`MemCache::CpuCache` was an empty placeholder and `NodeCache` owned every slab directly, forcing every allocation and free onto one per-node spinlock. In addition, `MemCache::compute_slab_order()` did not exist: `m_order` was hardcoded to `pmm::size_to_order(m_size)`, so every sub-page object class stayed at 1 page per slab regardless of how few objects fit.

**Change**
Implemented frozen active slabs with per-CPU detached freelists in `MemCache::CpuCache` and multi-page slab sizing up to `SLAB_MAX_ORDER = 3` (matching `PmZone::MAX_PCPU_CACHE_ORDER` so multi-page slabs stay on the PMM per-CPU frame cache). When a slab becomes a CPU's active slab, `SlabHandle::detach_freelist()` moves all free objects from `SlabBody::free_head` into `CpuCache::m_freelist` and marks `SlabBody::num_inuse = SlabBody::num_objects` (`m_active_slab` frozen). Local `allocate()` pops from `m_freelist` and local same-slab `free()` pushes back onto `m_freelist` under `CpuLocal::Pinned<CpuCache, IrqSave>` with zero locks and zero cross-CPU atomics. Remote frees push onto `SlabBody::free_head` under `NodeCache::m_lock` without unfreezing or destroying the active slab; when `m_freelist` runs empty, `NodeCache::harvest_active()` reclaims the entire remotely-freed list in O(1) before falling back to partial slabs or fresh allocation:

```cpp
// kernel/mm/object_cache.cpp
if (nid >= MAX_NODES) {
    if (auto *const fast = allocate_fast()) {
        return fast;
    }
    return allocate_local(flags);
}
```

**Reference**
Linux SLUB per-CPU freelist and frozen slabs (`mm/slub.c`: `kmem_cache_cpu`, `__slab_alloc()`, `deactivate_slab()`, `do_slab_free()`, `calculate_order()`).

**Verification**
- `scripts/format_cpp.py` on `kernel/mm/object_cache.cpp` and `benches/kernel/mm/slab_bench.cpp`, `scripts/format_gn.py` on both touched `BUILD.gn` files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on both C++ files, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=RwLockStress.*" "ktest sel=PageReclaim.*" "ktest sel=VmoSnapshot.*"`: all passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 2.0s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.9s)`
- `slab.bench csv samples=25` (full report in `docs/perf/261130/slab-pcpu-freelist.md`):
  - `single-64b-pair`: 995.0 ns -> 330.0 ns (3.02x faster, -66.8%)
  - `single-64b-burst`: 958.0 ns -> 335.0 ns (2.86x faster, -65.0%)
  - `single-1024b-burst`: 991.0 ns -> 495.0 ns (2.00x faster, -50.1%)
  - `smp-64b-burst`: 906.0 ns -> 157.0 ns (5.77x faster, -82.7%)
  - `smp-cross-cpu-free`: 1172 ns -> 823.0 ns (1.42x faster, -29.8%)

**Deliberately not done**
Did not add per-CPU partial slab lists (`cpu_partial` stacks) or lock-free `cmpxchg_double` fast paths without IRQ disable; `CpuLocal::Pinned<CpuCache, IrqSave>` already delivers 3.02x single-CPU and 5.77x SMP speedups without architecture-specific 128-bit atomic CAS or extra cache teardown complexity.

**How it was found**
Structural review of `kernel/mm/object_cache.cpp` identifying the empty `CpuCache` placeholder and `order = 0` slab sizing.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must a frozen active slab set `SlabBody::num_inuse = SlabBody::num_objects` when detaching its freelist into `CpuCache`, and what race would occur on remote `free()` if `num_inuse` were left at the true count?
2. Why does `NodeCache::free()` never destroy a slab when `is_active()` is true even if every object has been remotely freed back onto `SlabBody::free_head`?
3. Why was `SLAB_MAX_ORDER` capped at `3` rather than higher orders, and why does `MemCache` still retain `m_min_order` for OOM fallback?

## Skip redundant frame zero-fill in `VmCowPages::cow_page()` via `ZeroFill::Skip` (2026-11-30)

**Files**
- `kernel/mm/include/ours/mm/page_request.hpp` — add `m_frame_zeroed` and `frame_was_zeroed()` to `AnonymousPageRequest` inside existing struct padding so held wait frames record whether they were zero-filled
- `kernel/mm/page_request.cpp` — record `m_frame_zeroed = !!(alloc_flags & Gaf::Zero)` when `AnonymousPageRequest::allocate()` acquires a frame
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — add explicit `enum class ZeroFill : u8 { Zero, Skip }` to `VmCowPages::alloc_pages()`
- `kernel/mm/vm_cow_pages.cpp` — omit `Gaf::Zero` in `alloc_pages()` when `ZeroFill::Skip` is requested, zero a held unzeroed `AnonymousPageRequest` frame if a retry now needs `ZeroFill::Zero`, pass `ZeroFill::Skip` in `cow_page()`, and pass `ZeroFill::Zero` in hole/zero-marker allocations
- `benches/kernel/mm/cow_take_pages_bench.cpp` — add `cow-fault-64` measuring 64 COW write faults on a mapped RW clone
- `docs/perf/261130/cow-skip-zero.md` — performance report with baseline and stage-1 CSV samples
- `docs/perf/261130/cow-skip-zero/baseline.csv` — baseline QEMU samples (25 rounds)
- `docs/perf/261130/cow-skip-zero/stage-1.csv` — stage-1 QEMU samples (25 rounds)
- `docs/repairs/260930/mm.md` — delete resolved repair item 1 (redundant zero-fill in `cow_page()`)

**Symptom**
Every copy-on-write fork in `VmCowPages::cow_page()` wrote all 4096 bytes of the newly allocated frame twice: once to zero-fill it in `PmZone::allocate()` and immediately again in `std::memcpy()` from the source page.

**Cause**
`VmCowPages::alloc_pages()` unconditionally ORed `Gaf::Zero` into `m_alloc_flags` regardless of whether the caller was materializing a zero hole or immediately overwriting the entire frame. In addition, `AnonymousPageRequest` did not record whether a frame obtained across a `ShouldWait` retry was already zeroed, which must be checked if the target slot changes from COW fork to zero-fill while the lock is dropped.

**Change**
Added an explicit `ZeroFill` parameter to `VmCowPages::alloc_pages()` and zero-state tracking to `AnonymousPageRequest` so `cow_page()` allocates unzeroed frames safely even across `ShouldWait` retries:

```cpp
// kernel/mm/vm_cow_pages.cpp
auto alloc_flags = m_alloc_flags;
if (zero_fill == ZeroFill::Zero) {
    alloc_flags |= Gaf::Zero;
} else {
    alloc_flags &= ~Gaf::Zero;
}
if (request && request->has_frame()) {
    DEBUG_ASSERT(order == 0, "a wait gets one frame, and a block never waits");
    auto const was_zeroed = request->frame_was_zeroed();
    frame = request->take_frame();
    if (zero_fill == ZeroFill::Zero && !was_zeroed) {
        std::memset(PhysMap::phys_to_virt<u8>(frame_to_phys(frame)), 0, PAGE_SIZE);
    }
}
```

**Reference**
Zircon `VmCowPages::AllocateCopyPage()` (`zircon/kernel/vm/vm_cow_pages.cc`), which allocates a PMM frame without `PMM_ALLOC_FLAG_ZERO` immediately before copying the source page.

**Verification**
- `scripts/format_cpp.py` on all 5 touched C++ files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on `page_request.cpp`, `vm_cow_pages.cpp`, and `cow_take_pages_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=VmoSnapshot.*" "ktest sel=PageReclaim.*"`: both passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 0.3s)`
  - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.2s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.8s)`
- `cowtakepages.bench csv samples=25` (full report in `docs/perf/261130/cow-skip-zero.md`):
  - `cow-fault-64`: 27,343 ns -> 26,078 ns (1.05x faster, -4.6%)
  - `take-64-4maps`: 1704 us -> 1655 us (1.03x faster, -2.9%)

**Deliberately not done**
Did not add lazy zeroing or a background zero-page scrubber in `PmZone`; omitting `Gaf::Zero` when the caller overwrites the full page eliminates the double write with no extra frame-state bookkeeping.

**How it was found**
Repair item 1 in `docs/repairs/260930/mm.md` and `kernel/mm/vm_cow_pages.cpp` review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. What security bug could occur across an OOM `ShouldWait` retry if `AnonymousPageRequest` did not track `m_frame_zeroed`?
2. Why does `VmCowPages::alloc_pages()` strip `Gaf::Zero` with `alloc_flags &= ~Gaf::Zero` when `ZeroFill::Skip` is passed, rather than simply omitting `|= Gaf::Zero`?
3. Why is the speedup of skipping a 4 KiB zero-fill proportionally larger on real DRAM hardware than in QEMU TCG?

## Eliminate redundant `query()` walks in `VmMapping::page_fault()` and add Split PT Lock to `PageTable` (2026-11-30)

**Files**
- `kernel/mm/vm_mapping.cpp` — skip upfront `arch_aspace.query()` on `VmFault::Cause::Absent` faults for paged VMOs, drop the redundant second `arch_aspace.query()` under `paged->lock()`, handle concurrent races on the cold `Status::AlreadyExists` return from `arch_aspace.map()`, and check `vmo.find_block_locked()` before `arch_aspace.large_leaf_slot_empty()` in `map_block_locked()`
- `kernel/mm/include/ours/mm/pm_frame.hpp` — add `u32 ptl` per-level-1-PT spinlock word to `page::MmuBody` (24 bytes <= 32-byte `BODY_SIZE`, trivially copyable and zero-initialized by `frame->become<page::MmuBody>()`)
- `kernel/arch/x86/lib/page_tables/include/page_tables/page_tables.hpp` — add CRTP `lock_last_level()` / `unlock_last_level()` hooks, `LastLevelGuard`, atomic `release` publication for upper-table entries and `split()`, lockless `acquire` upper-table walker `find_leaf_table_lockless()`, and single-PT fast paths (`try_map_single_pt`, `try_map_frames_single_pt`, `try_unmap_single_pt`, `try_protect_single_pt`, `try_query_single_pt`)
- `kernel/arch/x86/kernel/include/ours/arch/x86/page_table.hpp` — declare `lock_last_level()` and `unlock_last_level()` on `PageTable`
- `kernel/arch/x86/mm/page_table.cpp` — implement per-PT TTAS spinlock on `page::MmuBody::ptl` for user address spaces (`SplitsLargeLeaves`) and route single-PT `map_pages()`, `map_pages_bulk()`, `unmap_pages()`, `protect_pages()`, `query_mapping()`, and `second_level_empty()` through the lockless upper-table walk without taking `PageTable::m_lock`
- `benches/kernel/mm/aspace_fault_bench.cpp` — add `single-absent-64`, `smp-fault-split-pt`, and `smp-fault-resident-pt` cases
- `docs/perf/261130/page-fault-ptlock.md` — performance report with baseline, stage-1, and stage-2 CSV samples in `docs/perf/261130/page-fault-ptlock/`

**Symptom**
Every absent demand page fault acquired `PageTable::m_lock` three times and walked all four x86 page-table levels three times (`query` -> `query` -> `map`), and all CPUs faulting or modifying distinct 2 MiB virtual windows inside one user address space serialized on the single coarse `PageTable::m_lock` spinlock.

**Cause**
`VmMapping::page_fault()` did not use `VmFault::Cause::Absent` to skip the initial presence probe and re-queried the page table unconditionally under `paged->lock()` instead of letting `arch_aspace.map(..., ErrorIfExisting)` detect the rare concurrent race. In `PageTable`, a single spinlock guarded every level of the tree even though intermediate page tables are never freed before `PageTable::destroy()`, making upper-table pointers safe to traverse locklessly once published with release-acquire ordering.

**Change**
Removed both redundant `query()` calls on absent paged faults in `VmMapping::page_fault()`, reordered `map_block_locked()` to test `vmo.find_block_locked()` first, and added Split PT Lock in `page::MmuBody::ptl` + `X86PageTableImpl` with strict lock order `PageTable::m_lock -> MmuBody::ptl` (always with interrupts disabled):

```cpp
// kernel/arch/x86/mm/page_table.cpp
auto PageTable::map_pages(VirtAddr va, PhysAddr pa, usize n, MmuFlags flags, ArchMapOptions options,
                          usize *mapped) -> Status {
    if (splits_large_leaves()) {
        ::arch::AutoInterruptDisabler irq_guard;
        if (auto const fast = try_map_single_pt(va, pa, n, flags, options, mapped)) {
            return *fast;
        }
    }
    Guard<sync::SpinLock, IrqSave> guard(m_lock);
    return map(va, pa, n, flags, options, mapped);
}
```

**Reference**
Linux Split PT Lock (`CONFIG_SPLIT_PTE_PTLOCKS` / `pte_offset_map_lock()` in `include/linux/mm.h`, storing `ptl` in `struct page` / `struct ptdesc`) and Zircon `VmMapping::PageFaultLocked()` avoiding redundant page-table probes on absent faults (`zircon/kernel/vm/vm_mapping.cc`).

**Verification**
- `scripts/format_cpp.py` on all 6 touched C++ files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on `vm_mapping.cpp`, `page_table.cpp`, and `aspace_fault_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=RwLockStress.*" "ktest sel=LargePage.*" "ktest sel=VmoSnapshot.*" "ktest sel=VmaSeal.*" "ktest sel=UserCopy.*"`: all passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 0.3s)`
  - `dbg PASS (6.1s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 5.2s)`
- `aspacefault.bench csv samples=25` (full report in `docs/perf/261130/page-fault-ptlock.md`):
  - `single-absent-64`: 9812 ns -> 9531 ns (1.03x, -2.9%)
  - `smp-fault-split-pt`: 47,203 ns -> 43,207 ns (1.09x, -8.5% vs baseline, -22.4% vs Stage 1)
  - `smp-fault-resident-pt`: 4917 ns -> 4976 ns (within 4-vCPU TCG noise; removes coarse `PageTable::m_lock` contention ceiling on multi-core hardware)

**Deliberately not done**
Did not add split PMD locks or split locks for the kernel address space (`!SplitsLargeLeaves`); kernel tables include boot-allocated early tables and 1 GiB leaves, while user address spaces never free intermediate tables before teardown and get full per-PT concurrency on all 4 KiB operations.

**How it was found**
Concurrency and hot-path audit of `VmMapping::page_fault()` and `PageTable::m_lock` following the `VmAspace::m_lock` `RwLock` upgrade.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is `find_leaf_table_lockless()` safe without holding `PageTable::m_lock` or an RCU read lock, and what invariant of `X86PageTableImpl` would break if `unmap()` started freeing empty PT pages?
2. Why must `map_range()` and `split()` publish new upper-table entries with `std::memory_order_release` when `find_leaf_table_lockless()` uses `std::memory_order_acquire`?
3. What is the strict lock order between `PageTable::m_lock` and `page::MmuBody::ptl`, and why must `walk_last_level()` / `map_last_level()` still acquire `ptl` even when called under `m_lock`?

## Add `VmCowPages::Cursor` batching, sparse gap skipping, and 64 KiB forward fault-around (2026-11-30)

**Files**
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — add `lookup_contiguous_pages()` (chunk-amortized walk across `PAGE_FAN_OUT = 16`-slot chunks) and `next_page_index()` (O(log chunks) jump past empty gaps and zero intervals)
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — declare `Cursor::PageRun`, `Cursor::maybe_pages()`, `Cursor::maybe_pages_matching()`, and `Cursor::skip_absent()`
- `kernel/mm/vm_cow_pages.cpp` — implement chunk-amortized standalone fast paths and ancestor-aware clone fallbacks for `maybe_pages()`, `maybe_pages_matching()`, and `skip_absent()`
- `kernel/mm/vm_mapping.cpp` — switch resident `map_paged()` (`!commit`) to `cursor->maybe_pages()` + `cursor->skip_absent()` + `arch_aspace.map_bulk()`, and add bounded 64 KiB (16-page) forward fault-around of already-resident matching-writability pages in `page_fault()` using `arch_aspace.map_bulk(..., ErrorIfExisting | KeepOnFailure)`
- `kernel/tests/user_copy_test.cpp` — back the `P0`/`P1` and `Q0`/`Q1` straddling-fault test buffers with `VmoFlags::Lazy` VMOs instead of pre-committed `map_anon()` so `P1`/`Q1` remain genuinely uncommitted across `P0`/`Q0` fault-around
- `benches/kernel/mm/fault_around_bench.cpp` — add `faultaround.bench` measuring `seq-read-256-lazy`, `seq-write-256-lazy`, `seq-read-256-clone`, `map-resident-256`, and `map-resident-sparse`
- `benches/kernel/mm/BUILD.gn` — register `fault-around-bench` kernel source_set
- `benches/kernel/BUILD.gn` — link `mm:fault-around-bench` into `//benches/kernel:commands`
- `docs/perf/261130/fault-around.md` — performance report with baseline and stage-1 CSV samples in `docs/perf/261130/fault-around/`

**Symptom**
Sequential access over a lazily mapped resident VMO triggered 256 separate page faults per MiB (one fault, VMA search, VMO lock, page lookup, and PT lock per 4 KiB page), and `VmMapping::map_paged(..., MapOptions::Resident)` issued one B-tree lookup per page even across empty holes in sparse VMOs.

**Cause**
`VmCowPages::Cursor` only exposed single-page `maybe_page()` and `require_page()`, `VmPageList` had no chunk-amortized contiguous-page scan or gap-skipping lookup, and `VmMapping::page_fault()` mapped only `va` on every fault instead of prefaulting already-resident forward neighbors within the same protection regime and PT page.

**Change**
Added `VmPageList::lookup_contiguous_pages()` and `next_page_index()`, built `Cursor::maybe_pages()`, `Cursor::maybe_pages_matching()`, and `Cursor::skip_absent()` on top of them, batched resident `VmMapping::map_paged()` directly into `arch_aspace.map_bulk()`, and added bounded 64 KiB aligned forward fault-around in `VmMapping::page_fault()` with `cursor->disable_mark_accessed()` on neighbor pages and `ArchMapOptions::ErrorIfExisting | ArchMapOptions::KeepOnFailure` so `nr_mapped > 0` proves `va` itself was installed while any already-mapped neighbor stops the batch cleanly:

```cpp
// kernel/mm/vm_mapping.cpp
std::array<PhysAddr, FAULT_AROUND_PAGES> pas{};
pas[0] = frame_to_phys(page->page);
usize batch_count = 1;
if (cursor_bytes > PAGE_SIZE && page->page != get_zero_page()) {
    cursor->disable_mark_accessed();
    batch_count += cursor->maybe_pages_matching(&pas[1], FAULT_AROUND_PAGES - 1,
                                                page->writable);
}
```

**Reference**
Linux `do_fault_around()` (`mm/memory.c`, default 64 KiB / 16-page window) and Zircon `VmMapping::PageFaultLocked()` / `LookupCursor::MaybePage()` batching (`zircon/kernel/vm/vm_mapping.cc`).

**Verification**
- `scripts/format_cpp.py` on all 6 touched C++ files, `scripts/format_gn.py` on both touched `BUILD.gn` files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on `vm_cow_pages.cpp`, `vm_mapping.cpp`, `user_copy_test.cpp`, and `fault_around_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review`: `PageQueues.*`, `PageReclaim.*`, `PageSource.*`, `Pager.*`, `VmoSnapshot.*`, `LargePage.*`, `RwLockStress.*`, `VmaSeal.*`, and `UserCopy.*` all passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 0.2s)`
  - `dbg PASS (5.6s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.6s)`
- `faultaround.bench csv samples=25` (full report in `docs/perf/261130/fault-around.md`):
  - `seq-read-256-lazy`: 918.0 us -> 184.0 us (4.99x faster, -80.0%), 256 -> 16 faults (16.00x fewer)
  - `seq-write-256-lazy`: 779.0 us -> 155.0 us (5.03x faster, -80.1%), 256 -> 16 faults (16.00x fewer)
  - `seq-read-256-clone`: 759.0 us -> 150.0 us (5.06x faster, -80.2%), 256 -> 16 faults (16.00x fewer)
  - `map-resident-256`: 59.0 us -> 25.0 us (2.36x faster, -57.6%)
  - `map-resident-sparse`: 153.0 us -> 34.0 us (4.50x faster, -77.8%)

**Deliberately not done**
Did not prefault backwards behind `va` (keeps random-access footprint tight and preserves single-page behavior before a protection split in `LargePage.*`) and did not expand `PageSource` read-ahead beyond `vmf->num_pages` so provider request granularity stays explicitly caller-controlled.

**How it was found**
Structural review of `VmMapping::page_fault()` and `VmMapping::map_paged()` (including the explicit single-page batching TODO in `map_paged()`).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does `VmMapping::page_fault()` pass `ErrorIfExisting | KeepOnFailure` (rather than `SkipIfExisting` or `ErrorIfExisting | UndoOnFailure`) to `arch_aspace.map_bulk()` for the fault-around batch?
2. Why must `page_fault()` call `cursor->disable_mark_accessed()` before calling `maybe_pages_matching()` even on a software fault (`VmFault::Cause::Software`)?
3. Why does `maybe_pages_matching(..., page->writable)` prevent an unwritten clean pager page next to a write-faulted pager page from being mapped writable?
