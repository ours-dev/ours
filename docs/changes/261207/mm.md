# mm changes

## Defer zeroing in alloc_frames_contiguous when a buddy tail will be discarded (2026-12-07)

**Files**
- `kernel/mm/pmm.cpp` — strip `Gaf::Zero` from the underlying `alloc_frames()` request when `n < (1 << order)` and zero only the `n` kept frames via `std::memset()`
- `kernel/tests/vmo_contiguous_test.cpp` — poison recycled 2 MiB-aligned contiguous runs across 16 rounds to verify kept pages still arrive zeroed after dirty block reuse
- `.agents/tasks/pmm-contiguous-alloc/PLAN.md` — record the two-stage contiguous allocation optimization plan

**Symptom**
A contiguous allocation whose alignment exceeds its size (or whose page count rounds up to the next power of two) zero-filled the entire `2^order` buddy block before immediately freeing `[n, 2^order)`. On `pmm.bench`, `contig-1-align2m-zero` (`1` page at `2 MiB` alignment, `order = 9`) cost `732,437 ns/call` median because `511` discarded frames (`2,044 KiB`) were zeroed on every call.

**Cause**
`mm::alloc_frames_contiguous()` forwarded `flags` verbatim—including `Gaf::Zero`—to `mm::alloc_frames(flags, order, home)`. `prepare_alloc()` only knows the buddy block's `order`, not how many prefix frames the caller intends to keep, so passing `Gaf::Zero` down forced `prepare_alloc()` to zero all `2^order` pages even when up to `1,023` of `1,024` pages were about to be returned to the zone on the very next lines.

**Change**
When `n < nr_frames` (`nr_frames = 1 << order`), strip `Gaf::Zero` from the block allocation request and zero only `n * PAGE_SIZE` bytes of the returned block via `std::memset()`; when `n == nr_frames` (exact power-of-two requests at natural alignment), leave `Gaf::Zero` on `alloc_frames()` so the common full-block path runs unchanged:

Before:
```cpp
    auto const allocated = alloc_frames(flags, order, home);
    if (!allocated) {
        return ustl::err(allocated.unwrap_err());
    }
    auto *const block = *allocated;
```

After:
```cpp
    auto const order = std::max(get_order(n), align_order);
    auto const nr_frames = usize{1} << order;

    // Defer Gaf::Zero when only a prefix [0, n) of the 2^order block is kept,
    // so discarded tail pages are never zero-filled just to be returned.
    auto block_flags = flags;
    if (n < nr_frames) {
        block_flags = flags & ~Gaf::Zero;
    }
    auto const allocated = alloc_frames(block_flags, order, home);
    if (!allocated) {
        return ustl::err(allocated.unwrap_err());
    }
    auto *const block = *allocated;
    if (n < nr_frames && !!(flags & Gaf::Zero)) {
        std::memset(frame_to_virt<u8>(block), 0, n * PAGE_SIZE);
    }
```

**Reference**
- Zircon `PmmNode::AllocContiguous()` / `VmObjectPaged::CreateContiguous()` (`zircon/kernel/vm/pmm_node.cc`, `zircon/kernel/vm/vm_object_paged.cc`), which zeroes only the allocated pages kept by the contiguous VMO rather than any surplus pages left in the arena.
- Linux `alloc_pages_exact()` (`mm/page_alloc.c`), which splits and frees the unused tail above `size` (`free_pages_exact()` / `__ClearPageReserved`), paired with `__GFP_ZERO` or post-split clearing bounded to the requested size when carving exact allocations.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$' kernel/mm/pmm.cpp kernel/tests/vmo_contiguous_test.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.9s)`, `rel PASS (4.8s)`, `host-tests PASS (186/186)`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pmm.bench csv samples=25" "ktest sel=VmoContiguous.*"`: `VmoContiguous.CreatesContiguousMemory` `1/1 PASS`, `0` frames leaked.
- `pmm.bench` Stage 1 vs baseline (`n = 25`, QEMU x86-64 TCG `CPU=Nehalem`, 4 CPUs):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| contig-16-zero | ns/call | ns | 24671 | 24875 | 0.99x (within noise) | +0.8% |
| contig-17-zero | ns/call | ns | 47625 | 40078 | 1.19x | -15.8% |
| contig-1-align2m-zero | ns/call | ns | 732437 | 326062 | 2.25x | -55.5% |

**Deliberately not done**
The `[n, 2^order)` surplus frames are still split and freed one order-0 frame at a time in this commit so the gain from skipping wasted zeroing (`-55.5%` on `contig-1-align2m-zero`) is isolated from Stage 2's power-of-two sub-block return.

**How it was found**
Measured via `pmm.bench csv samples=25` while investigating `docs/repairs/261031/mm.md` item 1 (`contig-1-align2m-zero` spending `~406 us` zeroing `511` discarded pages and `~326 us` freeing them individually).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why could `prepare_alloc()` not avoid zeroing the discarded `[n, 2^order)` tail when `Gaf::Zero` was passed into `alloc_frames(flags, order, home)`?
2. Why does keeping `Gaf::Zero` on `alloc_frames()` when `n == (1 << order)` preserve the exact common-case performance of power-of-two contiguous allocations?
3. Why must a regression test for deferred zeroing poison and recycle blocks across multiple iterations rather than testing `all_zero()` only once at boot?

## Return alloc_frames_contiguous surplus tail as aligned power-of-two sub-blocks (2026-12-07)

**Files**
- `kernel/mm/pmm.cpp` — clear the outer buddy block's compound offsets once, stamp `[0, n)` as order-0 kept frames, and return `[n, 2^order)` in maximal aligned `2^k` sub-blocks (`popcount(2^order - n) <= order` calls instead of `2^order - n` single-frame frees)
- `kernel/tests/vmo_contiguous_test.cpp` — exercise multi-order dyadic surplus tails (`17` pages at page alignment and `1` page at `2 MiB` alignment) in the frame-conservation loop
- `docs/repairs/261031/mm.md` — remove resolved item 1 and renumber remaining repair item
- `docs/perf/261207/pmm-contiguous.md` — record baseline, Stage 1, and Stage 2 performance tables (`40.41x` total speedup on `contig-1-align2m-zero`)
- `docs/perf/261207/pmm-contiguous/baseline.csv` — raw baseline samples (`25` rounds)
- `docs/perf/261207/pmm-contiguous/stage-1.csv` — raw Stage 1 samples (`25` rounds)
- `docs/perf/261207/pmm-contiguous/stage-2.csv` — raw Stage 2 samples (`25` rounds)
- `.agents/tasks/pmm-contiguous-alloc/RESULT.md` — delivery summary and verification results

**Symptom**
Even after Stage 1 eliminated wasted zeroing on `[n, 2^order)`, `contig-1-align2m-zero` still spent `326,062 ns/call` median (`13.1x` slower than `contig-16-zero`) because `split_block(block)` split all `512` descriptors to order 0 and the tail loop invoked `free_block()` `511` times one frame at a time, disabling/restoring local interrupts on every per-CPU cache push and overflowing the order-0 per-CPU cache into repeated zone-lock drain batches.

**Cause**
`alloc_frames_contiguous()` reused `split_block(block)` (which splits the whole `2^order` block uniformly to order `0`) followed by a unit-stride `free_block(block[index])` loop over `[n, 2^order)`. Because `block`'s base PFN is aligned to `2^order`, the discarded suffix `[n, 2^order)` is already composed of at most `order` naturally aligned dyadic buddy blocks (`k = countr_zero(index)`), so breaking `[n, 2^order)` down to `2^order - n` single frames threw away its higher-order alignment only for the buddy allocator to re-coalesce those same frames one by one under the zone spinlock.

**Change**
Call `block->clear_block()` once to reset all tail `m_compound` offsets to `0`, stamp only the kept `[0, n)` prefix as order-0 blocks via `make_block(0)`, and decompose `[n, nr_frames)` into maximal aligned power-of-two sub-blocks via `sub_order = std::min(countr_zero(index), bit_width(nr_frames - index) - 1)`, stamping each head with `make_block(sub_order)` before returning it through `free_block()`:

Before:
```cpp
    split_block(block);
    PmFrame::List run;
    for (usize index = 0; index < n; ++index) {
        run.push_back(block[index]);
    }
    for (usize index = n; index < nr_frames; ++index) {
        free_block(block[index]);
    }
```

After:
```cpp
    block->clear_block();
    PmFrame::List run;
    for (usize index = 0; index < n; ++index) {
        block[index].make_block(0);
        run.push_back(block[index]);
    }
    for (usize index = n; index < nr_frames;) {
        auto const align_cap = static_cast<usize>(ustl::countr_zero(index));
        auto const size_cap = static_cast<usize>(ustl::bit_width(nr_frames - index) - 1);
        auto const sub_order = std::min(align_cap, size_cap);
        block[index].make_block(sub_order);
        free_block(block[index]);
        index += usize{1} << sub_order;
    }
```

We also considered calling `mm::adopt_frames(base_pfn + n, base_pfn + nr_frames)` directly, which carves arbitrary PFN spans via `PmZone::adopt()`. Returning stamped sub-blocks via `free_block()` was preferred because low-order sub-blocks (`sub_order <= MAX_PCPU_CACHE_ORDER`) still benefit from lock-free per-CPU cache insertion without acquiring the zone spinlock, and `observe_pressure()` remains called once at the end of `alloc_frames_contiguous()`.

**Reference**
- Linux `__alloc_pages_exact()` / `split_page()` + buddy high-order carving and `PmZone::adopt()` in this codebase (`kernel/mm/pm_zone.cpp:558`), which uses `countr_zero(pfn)` bounded by remaining span size to release maximal aligned `2^k` blocks to `FrameBuddy::release()`.
- Zircon `PmmArena::AllocContiguous()` (`zircon/kernel/vm/pmm_arena.cc`), which allocates only the exact contiguous run of `count` pages without allocating and freeing an enclosing `2^order` tail.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$' kernel/mm/pmm.cpp kernel/tests/vmo_contiguous_test.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.9s)`, `rel PASS (5.1s)`, `host-tests PASS (186/186)`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pmm.bench csv samples=25" "ktest sel=VmoContiguous.*" "ktest sel=PmNode.*"`: `VmoContiguous.CreatesContiguousMemory` `1/1 PASS` (`0` frames leaked across 100 `64 KiB`-aligned + 32 `17`-page + 32 `2 MiB`-aligned rounds), `PmNode.*` `6/6 PASS` (`0` failed).
- `pmm.bench` Stage 2 vs Stage 1 and vs baseline (`n = 25`, QEMU x86-64 TCG `CPU=Nehalem`, 4 CPUs):

| case | metric | unit | baseline median | stage 1 median | stage 2 median | stage 2 vs stage 1 | stage 2 vs baseline |
|---|---|---|---|---|---|---|---|
| contig-16-zero | ns/call | ns | 24671 | 24875 | 23843 | 1.04x (within noise) | 1.03x (within noise) |
| contig-17-zero | ns/call | ns | 47625 | 40078 | 33812 | 1.19x (-15.6%) | 1.41x (-29.0%) |
| contig-1-align2m-zero | ns/call | ns | 732437 | 326062 | 18125 | 17.99x (-94.4%) | 40.41x (-97.5%) |

**Deliberately not done**
- Did not add a policy cap rejecting high-alignment small-size requests (`docs/repairs/261031/mm.md` candidate 3), since `contig-1-align2m-zero` now takes `18.1 us` (`40.41x` faster than baseline).
- Did not alter `PmFrame`'s private status accessors to skip `make_block(sub_order)` tail stamping before `prepare_free()` clears them, keeping `PmFrame`'s head/tail invariant checks active in `DEBUG_ASSERT` builds while already eliminating `94.4%` of Stage 1's cost.

**How it was found**
Measured via `pmm.bench csv samples=25` after Stage 1 isolated the `326.1 us` cost of `511` order-0 `free_block()` calls on `contig-1-align2m-zero` (`docs/repairs/261031/mm.md` item 1).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is `frame_to_pfn(&block[index])` guaranteed to be aligned to `2^countr_zero(index)` whenever `block` was allocated at order `order` and `0 < index < 2^order`?
2. Why does partitioning `[n, 2^order)` by `sub_order = min(countr_zero(index), bit_width(2^order - index) - 1)` emit at most `popcount(2^order - n) <= order` blocks (at most one per order) rather than up to two per order as an arbitrary `[start, end)` range does?
3. Why must `block->clear_block()` run before calling `block[index].make_block(sub_order)` on interior frames of the outer block?

## Replace VmAreaOrMapping::descend with unified pull-based VmArea::Enumerator (2026-12-07)

**Files**
- `kernel/mm/include/ours/mm/vm_area_or_mapping.hpp` — remove `NodeEnumerator`, `descend()`, `call_visitor()`, `downcast()`, and `visit_node()`
- `kernel/mm/include/ours/mm/vm_area.hpp` — unify `MappingEnumerator` and `TreeEnumerator` under `VmArea::Enumerator<Mode>` (`EnumeratorMode::Mappings` and `EnumeratorMode::AreasAndMappings`) with range-for `begin()`/`end()` support
- `kernel/mm/vm_area.cpp` — consolidate the parent-climbing B-tree traversal state machine into one `VmArea::Enumerator<Mode>` implementation
- `kernel/mm/include/ours/mm/vm_aspace.hpp` — update `for_each_node()` doc comment to reference `VmArea::TreeEnumerator`
- `kernel/mm/vm_aspace.cpp` — rewrite `for_each_node()` and `harvest_accessed()` as flat loops over `TreeEnumerator` and `MappingEnumerator`, deleting local `struct Harvest`
- `kernel/tests/vm_address_test.cpp` — add `VmAddress.EnumeratesMappingsAndSubtreeDepthFirst` covering multi-level nested sub-VMAs, empty sub-VMAs, windowed clipping, and early `break`

**Symptom**
Subtree traversal over `VmArea` had split into three redundant layers (`VmArea::MappingEnumerator`, `VmAreaOrMapping::NodeEnumerator`, and `VmAreaOrMapping::descend()`), forcing `VmAspace::harvest_accessed()` to define a local `struct Harvest` with a dummy `operator()(VmArea &)` overload just to visit leaf mappings, preventing early `break` or `Status` returns, and duplicating 50 lines of parent-climbing B-tree state machine code.

**Cause**
`MappingEnumerator` was originally built as a pull-based cursor with a note to parameterize its mode once a caller needed sub-areas as well (`vm_area.hpp:186`). When `for_each_node()` and `harvest_accessed()` were added later, a separate `NodeEnumerator` (without `[first, last]` window bounds and without yielding the root node) plus a push-based `descend()` template dispatcher (`is_invocable_v` overload resolution) were added onto `VmAreaOrMapping` instead of extending `MappingEnumerator` with a mode parameter.

**Change**
Consolidate VMA subtree walks into a single pull-based `VmArea::Enumerator<Mode>` (`MappingEnumerator` for `EnumeratorMode::Mappings` and `TreeEnumerator` for `EnumeratorMode::AreasAndMappings`) with C++20 single-pass `begin()`/`end()` range iteration, and remove `VmAreaOrMapping::descend()` and `NodeEnumerator`:

Before (`kernel/mm/vm_aspace.cpp`):
```cpp
    struct Harvest {
        VmAspace &aspace;
        AccessedVisitor visit;
        void *context;
        usize cleared = 0;

        auto operator()(VmArea &) -> void {}

        auto operator()(VmMapping &mapping) -> void {
            mapping.get_lock().assert_held_shared();
            auto vmo = mapping.vmo_locked();
            if (!vmo || as<VmObjectPaged>(vmo.as_ptr_mut()) == nullptr) {
                return;
            }
            ...
        }
    } harvest{.aspace = *this, .visit = visit, .context = context};
    m_root_vma->descend(harvest);
```

After (`kernel/mm/vm_aspace.cpp`):
```cpp
    usize cleared = 0;
    for (auto &mapping: VmArea::MappingEnumerator{*m_root_vma}) {
        mapping.get_lock().assert_held_shared();
        auto vmo = mapping.vmo_locked();
        if (!vmo || as<VmObjectPaged>(vmo.as_ptr_mut()) == nullptr) {
            continue;
        }
        ...
    }
```

**Reference**
Zircon `VmAddressRegionEnumerator<VmAddressRegionEnumeratorType>` (`zircon/kernel/vm/include/vm/vm_address_region_enumerator.h`), which uses a single mode-parameterized pull cursor (`MappingsOnly` vs `RegionsAndMappings`) over `[min_addr, max_addr]` rather than push-based visitor callbacks.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='(vm_area\.hpp|vm_area_or_mapping\.hpp|vm_aspace\.hpp)' kernel/mm/vm_area.cpp kernel/mm/vm_aspace.cpp kernel/tests/vm_address_test.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.8s)`, `rel PASS (5.0s)`, `host-tests PASS (186/186)`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=VmAddress.*" "ktest sel=Vma*.*" "ktest sel=PageQueues.*"`: `VmAddress.*` `2/2 PASS`, `Vma*.*` `5/5 PASS`, `PageQueues.*` `1/1 PASS`.

**Deliberately not done**
- Did not add `pause()` / `resume()` lock-dropping methods to `VmArea::Enumerator` yet: no current caller drops the address-space lock mid-walk (`ProcessDispatcher::get_maps()` still reserves and fills under the shared lock), so adding `pause()` / `resume()` without a caller would violate the minimal-interface rule.

**How it was found**
User review of `VmAspace::harvest_accessed()` questioning why `struct Harvest` and `VmAreaOrMapping::descend()` existed instead of a cleaner iteration design.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why can a pull-based `VmArea::Enumerator` support early return (`Status`), `break`, and future `pause()` / `resume()` lock release across user copies while a push-based `descend(visitor)` callback cannot?
2. How does `VmArea::Enumerator` traverse arbitrarily deep nested sub-VMAs in `O(1)` auxiliary space without recursion or a heap-allocated stack?
3. Why does `VmArea::Enumerator` seek child B-trees using `m_first` (the overall query window's start) rather than each sub-area's own `base()` when descending?

## Invert page-aging harvest from VmAspace to source-backed VmCowPages reverse mappings (2026-12-07)

**Files**
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — add `VmPageList::Span` and `populated_span()` returning `O(1)` occupied page-index bounds from the outermost non-empty chunks
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — declare `harvest_accessed()`, `harvest_all_reclaimable_accessed()`, and `m_source_list_hook`
- `kernel/mm/vm_cow_pages.cpp` — link source-backed `VmCowPages` into `SOURCE_COW_LIST` on `with_source()`, unlink in `~VmCowPages()`, walk hand-over-hand via `Arc::try_adopt()`, and clip rmap harvest to `populated_span()`
- `kernel/mm/include/ours/mm/vm_object_paged.hpp` — declare `VmObjectPaged::harvest_views_locked()`
- `kernel/mm/vm_object_paged.cpp` — clip the populated span across the representative VMO and its sibling slice views and coalesce invalidations into one `TlbShootdownBatch`
- `kernel/mm/include/ours/mm/vm_object.hpp` — declare `VmObject::harvest_mappings_locked()`
- `kernel/mm/vm_object.cpp` — walk `m_mappings` under the shared `VmCowPages` mutex
- `kernel/mm/include/ours/mm/vm_mapping.hpp` — declare `VmMapping::harvest_accessed_locked_object()`
- `kernel/mm/vm_mapping.cpp` — clip VMO offsets to each mapping's `[m_vmo_ofs, m_vmo_ofs + m_size)` window and forward to `ArchVmAspace::harvest_accessed()` with `&batch`
- `kernel/mm/include/ours/mm/vm_aspace.hpp` — delete `VmAspace::harvest_accessed()` and `VmAspace::harvest_all_user_accessed()`
- `kernel/mm/vm_aspace.cpp` — delete `VmAspace::harvest_accessed()` and `VmAspace::harvest_all_user_accessed()`
- `kernel/mm/include/ours/mm/page_queues.hpp` — return `bool` from `mark_accessed_at()` (`true` iff `PageKind::Reclaimable`) and update comments for rmap-driven harvest
- `kernel/mm/page_queues.cpp` — fast-exit when `count(PageKind::Reclaimable) == 0`, return `true` from `take_accessed()` only when a sub-frame is `PageKind::Reclaimable`, and drive harvest through `VmCowPages::harvest_all_reclaimable_accessed()`
- `.agents/tasks/rmap-page-harvest/PLAN.md` — record two-stage Architecture A design and test plan

**Symptom**
Every 5-second page-aging tick (`PageQueues::rotate()`) scanned every user address space (`ALL_ASPACE_LIST`), took `VmAspace::m_lock` shared, walked every paged `VmMapping`, cleared `PTE.A` on anonymous, pinned, and wired pages whose queue state never ages, and fired a cross-CPU `ArchVmAspace::invalidate_all()` CR3 shootdown whenever any anonymous PTE had been touched (`docs/repairs/261030/mm.md` item 2). On `pagequeues.bench`, harvesting `512` touched 4 KiB anonymous pages across 4 CPUs cost `105,000 ns` median and `8 x 2 MiB` anonymous large leaves cost `8,750 ns/leaf`.

**Cause**
Page aging tracks generations exclusively for `PageKind::Reclaimable` pages (`m_reclaimable[NUM_RECLAIMABLE]`), and `PageKind::Reclaimable` pages exist only in `VmCowPages` created via `VmCowPages::with_source()` whose `PageSource` has not detached (`detach_source_locked()` synchronously re-files every reclaimable page to `PageKind::Anonymous`, while `create_child()` and `create_clone_locked()` reject source-backed nodes). Starting harvest from `VmAspace` inverted the domain: it traversed `O(all processes x all anonymous/heap/stack mappings)` and unconditionally returned `true` from `PageQueues::take_accessed()` even when `mark_accessed_at()` ignored non-reclaimable pages, turning every active anonymous mapping into wasted page-table walks, cleared `PTE.A` writebacks, and full-TLB shootdown IPIs.

**Change**
Invert hardware `Accessed`-bit harvesting from top-down `VmAspace` enumeration to reverse-mapping traversal starting solely from source-backed `VmCowPages`, and remove `VmAspace::harvest_accessed()` and `VmAspace::harvest_all_user_accessed()` altogether:

Before (`kernel/mm/page_queues.cpp`):
```cpp
auto PageQueues::harvest_accessed() -> usize {
    auto const cleared = VmAspace::harvest_all_user_accessed(
        [](void *const self, PhysAddr const pa, usize const size) -> bool {
            return static_cast<Self *>(self)->take_accessed(pa, size);
        },
        this);
    log::trace("mm: page queues harvested {} accessed bits", cleared);
    return cleared;
}
```

After (`kernel/mm/page_queues.cpp` and `kernel/mm/vm_cow_pages.cpp`):
```cpp
auto PageQueues::harvest_accessed() -> usize {
    if (count(PageKind::Reclaimable) == 0) {
        return 0;
    }
    auto const cleared = VmCowPages::harvest_all_reclaimable_accessed(
        [](void *const self, PhysAddr const pa, usize const size) -> bool {
            return static_cast<Self *>(self)->take_accessed(pa, size);
        },
        this);
    log::trace("mm: page queues harvested {} accessed bits", cleared);
    return cleared;
}

auto VmCowPages::harvest_accessed(AccessedVisitor const visit, void *const context) -> usize {
    Guard guard{m_lock};
    if (m_representative == nullptr || m_pages.num_pages() == 0 || !m_page_source ||
        m_page_source->is_detached()) {
        return 0;
    }
    auto const span = m_pages.populated_span();
    if (!span) {
        return 0;
    }
    usize offset = static_cast<usize>(span->first) * PAGE_SIZE;
    usize end = std::min(m_size, static_cast<usize>(span->last) * PAGE_SIZE);
    ...
    return m_representative->harvest_views_locked(offset, end - offset, visit, context);
}
```

Rejected alternatives:
- Layering `PageKind` or VMO-flag filters onto `VmAspace::harvest_accessed()`: still acquires `ALL_ASPACE_LIST_LOCK` and every process's `VmAspace::m_lock` on every aging tick and walks `O(total mappings)` even when the system has zero or few pager-backed mappings.
- Lazy per-page rmap check only at eviction time (`folio_referenced()` without periodic rotation): collapses the 4-generation LRU age distribution into a 2-state active/inactive check unless paired with multi-queue promotion passes.

**Reference**
- Linux `folio_referenced()` / `rmap_walk_file()` (`mm/rmap.c`), which walks reverse mappings from reclaimable file/anon folios (`address_space::i_mmap`) rather than scanning every process's `mm_struct` VMA tree when no reclaimable folio maps those ranges.
- Zircon `VmCowPages` / `VmObjectPaged` backlink mapping walks (`zircon/kernel/vm/vm_cow_pages.cc`, `zircon/kernel/vm/vm_object_paged.cc`) combined with `PageQueues` pager-backed queue filtering (`zircon/kernel/vm/page_queues.cc`).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review` across all 15 touched headers and sources: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.5s)`, `rel PASS (5.2s)`, `host-tests PASS (186/186)`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pagequeues.bench csv samples=25" "ktest sel=PageQueues.*" "ktest sel=PageReclaim.*"`: `PageQueues.*` `1/1 PASS`, `PageReclaim.*` `1/1 PASS`.
- `pagequeues.bench` Stage 1 vs baseline (`n = 25`, QEMU x86-64 TCG `CPU=Nehalem`, 4 CPUs):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 8750 | 750.0 | 11.67x | -91.4% |
| harvest-4k-anon-512 | ns/harvest | ns | 105000 | 8000 | 13.12x | -92.4% |
| harvest-4k-idle-512 | ns/harvest | ns | 11000 | 7000 | 1.57x (within noise) | -36.4% |
| harvest-4k-reclaim-512 | ns/harvest | ns | 111000 | 125000 | 0.89x (within noise) | +12.6% |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 62000 | 77000 | 0.81x (within noise) | +24.2% |

**Deliberately not done**
`ArchVmAspace::harvest_accessed()` currently records the entire clipped mapping span `(va, n)` into `TlbShootdownBatch` whenever `*cleared != 0`; Stage 2 feeds the exact virtual runs of leaves whose `PTE.A` bit was actually cleared so sparse accesses (`<= 32` cleared pages inside a large mapping) use targeted `invlpg` instead of promoting to a full-aspace `%cr3` reload.

**How it was found**
`docs/repairs/261030/mm.md` item 2 and `pagequeues.bench` baseline measurements (`105 us` and full-TLB shootdowns spent harvesting purely anonymous user mappings).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is walking `SOURCE_COW_LIST` (`VmCowPages::with_source()` nodes) guaranteed to visit every `PageKind::Reclaimable` page in the system without missing COW children or clones?
2. Why is the lock acquisition order `VmCowPages::m_lock -> PageTable::m_lock` during rmap harvest deadlock-free against concurrent page faults (`VmAspace::m_lock -> VmCowPages::m_lock -> PageTable::m_lock`), and why must `TlbShootdownBatch::flush()` run *before* releasing `VmCowPages::m_lock`?
3. Why must `PageQueues::mark_accessed_at()` return `true` (so `PTE.A` is cleared and flushed) for a `PageKind::Reclaimable` page even when `decode_gen(current) == mru` already holds before `rotate_reclaimable_queues()` ticks `m_mrugen`?

## Skip frame allocation and bulk-zero unpopulated spans on anonymous VMO reads (2026-12-07)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — add `VmCowPages::has_page_source()` and `VmCowPages::Cursor::skip_additional_absent()`
- `kernel/mm/vm_cow_pages.cpp` — implement `Cursor::skip_additional_absent()` using `VmPageList::next_page_index()` to jump over consecutive absent slots in `O(log chunks)`
- `kernel/mm/include/ours/mm/vm_object_paged.hpp` — add `ZeroCopyMode` (`PerPage`, `Bulk`) to `copy_page_by_page()` and update `read()` documentation
- `kernel/mm/vm_object_paged.cpp` — serve anonymous reads via `cursor.maybe_page()` without allocating physical frames, coalescing contiguous zero spans into `std::memset()` for `read()` and copying from `get_zero_page()` per page for `read_user()`
- `kernel/tests/user_copy_test.cpp` — verify unaligned `read()` and `read_user()` across mixed hole and resident pages return exact bytes while leaving `committed_pages()` unchanged

**Symptom**
Reading `1 MiB` (`256` pages) from an untouched anonymous `VmObjectPaged` (`vmoio.bench` `read-sparse-256`) took `1,221,000 ns` median (`1.98x` slower than reading resident pages at `617,000 ns`) and permanently committed `256` physical frames (`1 MiB` of RAM plus `16` `VmPageList` chunks) just to copy zeros out of them.

**Cause**
`VmObjectPaged::copy_page_by_page()` called `cursor.require_page(will_write, 1, &request)` unconditionally on every page even when `will_write == false` and the VMO had no `PageSource`. On a standalone anonymous node, `require_read_page()` fell through to `require_owned_page()`, allocating a physical frame from the buddy allocator, zeroing `4 KiB`, inserting it into `m_pages`, filing it on `PageQueues`, and then `memcpy`-ing `4 KiB` of zeros into the caller's destination buffer.

**Change**
When `!will_write && !m_cow_pages->has_page_source()`, query `cursor.maybe_page()` instead of `cursor.require_page()`:
- Resident pages (owned or inherited through a hidden ancestor) are copied directly from `PhysMap` and software-marked accessed as before.
- Absent slots (holes or zero markers) allocate no frame: `read()` (`ZeroCopyMode::Bulk`) skips any immediately following absent pages via `cursor.skip_additional_absent()` and zeroes the entire span in one `std::memset()`, while `read_user()` (`ZeroCopyMode::PerPage`) copies from `get_zero_page()` one page at a time so user-buffer page faults advance `done` cleanly without re-copying earlier pages:

```cpp
                if (anonymous_read) {
                    auto const found = cursor.maybe_page();
                    if (found.is_some()) {
                        auto *const base = PhysMap::phys_to_virt<u8>(frame_to_phys(found->page));
                        ...
                    }
                    if (zero_mode == ZeroCopyMode::Bulk) {
                        auto const rem_after = size - (done + chunk);
                        usize extra = 0;
                        if (rem_after != 0) {
                            extra = std::min(
                                rem_after,
                                cursor.skip_additional_absent(round_up(rem_after, PAGE_SIZE)));
                        }
                        auto const zero_chunk = chunk + extra;
                        auto const result = copy(nullptr, done, zero_chunk);
                        ...
                    }
                    auto *const zero_base =
                        PhysMap::phys_to_virt<u8>(frame_to_phys(get_zero_page()));
                    auto const result = copy(zero_base + in_page, done, chunk);
                    ...
                }
```

**Reference**
Zircon `VmObjectPaged::ReadWriteInternalLocked()` (`zircon/kernel/vm/vm_object_paged.cc`), which zeroes the destination buffer or copies from `vm_get_zero_page()` across unpopulated anonymous intervals without committing frames into `VmCowPages`.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='(vm_cow_pages|vm_object_paged)\.hpp$' kernel/mm/vm_cow_pages.cpp kernel/mm/vm_object_paged.cpp kernel/tests/user_copy_test.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.7s)`, `rel PASS (4.8s)`, `host-tests PASS (186/186)`.
- `kshell_run.py`: `UserCopy.*` (`1/1 PASS`), `VmoSnapshot.*` (`1/1 PASS`), `PageSource.*` (`1/1 PASS`).
- `vmoio.bench` Stage 1 vs baseline (`n = 25`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 1221000 | 295000 | 4.14x | -75.8% |
| read-sparse-256-pages | pages | count | 256.0 | 0 | - | -100% |
| read-resident-256 | ns/256pages | ns | 617000 | 582000 | 1.06x (within noise) | -5.7% |

**Deliberately not done**
- Kept `read_user()` in `ZeroCopyMode::PerPage` rather than passing multi-page `zero_chunk` into `read_user()`: if the user destination buffer faults on page `k`, per-page advancement ensures `done` has already recorded pages `0..k-1`, avoiding `O(N^2)` re-copying across demand-paged user buffers.
- Demand-read page faults (`Cursor::require_read_page()`) are switched to `ZERO_PAGE` separately in Stage 2.

**How it was found**
`vmoio.bench` diagnostic baseline (`read-sparse-256` taking `1.22 ms` and committing `256` physical frames).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why could `copy_page_by_page()` not reuse `Cursor::skip_absent()` directly after `cursor.maybe_page()` returned `NONE` when the very next page in `m_pages` was resident?
2. Why does `read_user()` use `ZeroCopyMode::PerPage` (copying from `get_zero_page()` at most `PAGE_SIZE` bytes per iteration) while kernel `read()` uses `ZeroCopyMode::Bulk` (`std::memset` across the whole absent span)?
3. Why must a `PageSource`-backed VMO (`m_cow_pages->has_page_source()`) still go through `cursor.require_page(false, 1, &request)` instead of treating an empty slot as zero?

## Map shared read-only zero page on ordinary anonymous VMO read faults (2026-12-07)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — add `VmCowPages::StateFlags::MappedZeroPage` (`TA_GUARDED(m_lock)`) separate from immutable `m_flags`
- `kernel/mm/vm_cow_pages.cpp` — return `{get_zero_page(), false}` and set `StateFlags::MappedZeroPage` on empty slots of ordinary non-`PageSource`, non-`LargeBlocks`, non-`Pinned` anonymous nodes in `Cursor::require_read_page()`, and issue `RangeOp::Unmap` in `Cursor::require_owned_page()` when `MappedZeroPage` is set
- `kernel/tests/vmo_snapshot_test.cpp` — update standalone hole read expectation and add end-to-end mapping coherency checks for `read fault -> vmo->write()`, `read fault -> write fault`, and `clone + read fault + clone teardown merge -> vmo->write()`
- `docs/perf/261207/vmo-sparse-read.md` — record baseline, Stage 1, and Stage 2 statistics (`n = 25`) and raw CSV samples
- `.agents/tasks/vmo-sparse-zero-read/RESULT.md` — summarize delivered commits, verification, and clone-merge coherency fix

**Symptom**
1. Demand-read page faults over a fresh `1 MiB` (`256`-page) lazy anonymous VMO (`vmoio.bench` `fault-read-sparse-256`) took `1,129,000 ns` median and permanently committed `256` physical 4 KiB frames (`1 MiB` of RAM) even though no byte was ever written.
2. Latent coherency bug: if a cloned VMO (`m_parent != nullptr`) read-faulted an empty hole (installing a read-only `ZERO_PAGE` PTE), its sibling clone was destroyed (`merge_into_only_child_locked()` resetting `m_parent` back to `nullptr`), and `vmo->write()` later wrote to that hole without faulting through the mapping, `Cursor::require_owned_page()` skipped `RangeOp::Unmap` and left existing user PTEs pointing at `ZERO_PAGE` instead of the newly written frame.

**Cause**
`Cursor::require_read_page()` only returned `{get_zero_page(), false}` for an empty slot when `m_target->m_parent || m_target->is_hidden()`, falling through to `require_owned_page()` on standalone anonymous nodes because `require_owned_page()` gated its stale-`ZERO_PAGE` `RangeOp::Unmap` call on `if (found.zero_marker || m_target->m_parent)`. Using `m_target->m_parent != nullptr` as a proxy for "a mapping might hold `ZERO_PAGE` at an empty slot" failed in both directions: it forced standalone anonymous read faults to allocate real zeroed frames so `m_parent == nullptr` could skip `RangeOp::Unmap`, and it broke whenever `m_parent` transitioned from non-null back to `nullptr` during clone-tree collapse while `ZERO_PAGE` PTEs remained live in user page tables.

**Change**
Track whether `require_read_page()` has ever handed out `ZERO_PAGE` for an empty slot directly on `VmCowPages` via `StateFlags::MappedZeroPage` (guarded by `m_lock`, keeping `m_flags` `const` so lockless `is_hidden()` / `uses_large_blocks()` / `is_pinned()` readers remain race-free):

Before (`kernel/mm/vm_cow_pages.cpp`):
```cpp
    // In Cursor::require_owned_page():
    if (found.zero_marker || m_target->m_parent) {
        m_target->range_change_locked(m_offset, PAGE_SIZE, RangeOp::Unmap);
    }

    // In Cursor::require_read_page():
    if (m_target->m_parent || m_target->is_hidden()) {
        advance();
        return ktl::ok(handed_out({.page = get_zero_page(), .writable = false}));
    }

    return require_owned_page(nr_pages, request);
```

After (`kernel/mm/vm_cow_pages.cpp`):
```cpp
    // In Cursor::require_owned_page():
    if (found.zero_marker || m_target->m_parent ||
        !!(m_target->m_state_flags & StateFlags::MappedZeroPage)) {
        m_target->range_change_locked(m_offset, PAGE_SIZE, RangeOp::Unmap);
    }

    // In Cursor::require_read_page():
    if (m_target->m_parent || m_target->is_hidden() ||
        (!m_target->m_page_source && !m_target->uses_large_blocks() && !m_target->is_pinned())) {
        m_target->m_state_flags |= StateFlags::MappedZeroPage;
        advance();
        return ktl::ok(handed_out({.page = get_zero_page(), .writable = false}));
    }

    return require_owned_page(nr_pages, request);
```

Rejected alternatives:
- Inserting a `ZeroMarker` into `m_pages` on every standalone anonymous read fault: allocates `VmPageList` radix-tree leaf chunks (`16`-slot nodes) just to represent holes that already mean zero, consuming kernel heap proportional to sparse read span.
- Mapping `ZERO_PAGE` on `Flags::LargeBlocks` read faults: installs a 4 KiB level-1 page table into the 2 MiB page-directory slot, causing `second_level_empty()` to fail when promoting or faulting a 2 MiB large page (`LargePage.*`).

**Reference**
- Linux `do_anonymous_page()` (`mm/memory.c`), which maps `my_zero_pfn()` read-only on `!(vmf->flags & FAULT_FLAG_WRITE)` faults over anonymous VMAs and upgrades via `do_wp_page()` on write.
- Zircon `VmCowPages::LookupCursor::RequireReadPage()` / `RequireOwnedPage()` (`zircon/kernel/vm/vm_cow_pages.cc`), which hands out `vm_get_zero_page()` read-only for unpopulated anonymous offsets and unmaps stale zero-page mappings when committing an owned page into an empty slot.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='vm_cow_pages\.hpp$' kernel/mm/vm_cow_pages.cpp kernel/tests/vmo_snapshot_test.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.7s)`, `rel PASS (4.9s)`, `host-tests PASS (186/186)`.
- `kshell_run.py`: `VmoSnapshot.*` (`1/1 PASS`), `LargePage.*` (`1/1 PASS`), `UserCopy.*` (`1/1 PASS`), `PageSource.*` (`1/1 PASS`), `PageQueues.*` (`1/1 PASS`), `PageReclaim.*` (`1/1 PASS`).
- `vmoio.bench` Stage 2 vs baseline (`n = 25`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 1221000 | 362000 | 3.37x | -70.4% |
| read-sparse-256-pages | pages | count | 256.0 | 0 | - | - |
| fault-read-sparse-256 | ns/256pages | ns | 1129000 | 485000 | 2.33x | -57.0% |
| fault-read-sparse-256-pages | pages | count | 256.0 | 0 | - | - |

**Deliberately not done**
- Kept `Flags::LargeBlocks` and `Flags::Pinned` VMOs on `require_owned_page()` so 2 MiB block-backed mappings never split their PD slot into a 4 KiB PT on first read and pinned buffers never expose `ZERO_PAGE` where a caller pinned real backing memory.

**How it was found**
`vmoio.bench` `fault-read-sparse-256` baseline (`1.13 ms` and `256` committed frames for read-only page faults on a fresh anonymous VMO), plus inspection of `require_owned_page()`'s `found.zero_marker || m_target->m_parent` unmap condition against `merge_into_only_child_locked()`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is `m_target->m_parent != nullptr` insufficient to detect whether a mapping holds a read-only `ZERO_PAGE` PTE at an empty slot, even before standalone anonymous read faults were taught to return `ZERO_PAGE`?
2. Why is `StateFlags::MappedZeroPage` stored in a separate `TA_GUARDED(m_lock)` field rather than mutated inside `VmCowPages::m_flags`?
3. Why must `Flags::LargeBlocks` anonymous VMOs continue to fall through to `require_owned_page()` on a read fault instead of mapping the 4 KiB `ZERO_PAGE`?

## Batch page eviction and zero-page deduplication by VmCowPages owner (2026-12-07)

**Files**
- `kernel/mm/include/ours/mm/page_queues.hpp` — add `PageQueues::RECLAIM_BATCH_SIZE` (`32`), `CandidateBatch`, `oldest_reclaimable_batch()`, `oldest_zero_fork_batch()`, and `remove_batch()`
- `kernel/mm/page_queues.cpp` — isolate up to `32` candidate pages for one live `VmCowPages` owner under a single `shard.lock` acquisition and `Arc::try_adopt()`, and batch-unlink pages per shard in `remove_batch()`
- `kernel/mm/include/ours/mm/vm_object.hpp` — mark `VmObject::lock()` `const` and add `has_mappings_locked()`
- `kernel/mm/include/ours/mm/vm_object_paged.hpp` — add `operate_views_locked(..., TlbShootdownBatch &)` and `has_views_mappings_locked()`
- `kernel/mm/vm_object_paged.cpp` — implement `operate_views_locked(..., TlbShootdownBatch &)` and `has_views_mappings_locked()`
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — add `VmCowPages::ReclaimItem`, `range_change_locked(..., TlbShootdownBatch &)`, `has_mappings_locked()`, `reclaim_pages()`, and `dedup_zero_pages()`
- `kernel/mm/vm_cow_pages.cpp` — coalesce contiguous `PgOff` runs across an owner batch into one `TlbShootdownBatch` under a single `m_lock` hold and release evicted frames via `remove_batch()` + `free_frames(&free_list)`

**Symptom**
Evicting `64` clean `PageSource`-backed pages mapped read-only across a 4-CPU active user address space (`pagequeues.bench` `reclaim-4k-mapped-64`) took `1,983,000 ns` median (`31.0 us/page`), and deduplicating `64` zero-fork anonymous pages mapped read-write across 4 CPUs (`dedup-zero-mapped-64`) took `4,095,000 ns` median (`64.0 us/page`). Even with zero mappings, `reclaim-4k-unmapped-64` took `188,000 ns` (`docs/repairs/261030/mm.md` item 2).

**Cause**
`PageQueues::reclaim()` and `PageQueues::dedup_zero_pages()` operated strictly one page at a time:
1. Each page entered `shard.lock`, called `Arc<VmCowPages>::try_adopt()`, rotated `m_reclaim_cursor` / `m_zero_fork_cursor` away from the shard, acquired `VmCowPages::m_lock`, re-acquired `shard.lock` in `PageQueues::remove()`, and called `free_frames(page)` (running `observe_pressure()` per frame).
2. `VmObjectPaged::operate_views_locked()` constructed and flushed a local 1-page `TlbShootdownBatch` on every `range_change_locked()` call, turning `64` evicted pages into `64` separate 4-level page-table walks and `64` cross-CPU TLB shootdown IPI barriers (`128` for `dedup_zero_pages()`, which issued both `RemoveWrite` and `Unmap` per page).

**Change**
Isolate up to `RECLAIM_BATCH_SIZE = 32` pages (matched to `TlbShootdownBatch::SINGLE_PAGE_FLUSH_CEILING` so every batch uses targeted `invlpg` rather than promoting to a full-aspace `%cr3` reload) belonging to the same `VmCowPages` owner under one `shard.lock` hold, then evict or deduplicate the batch under one `VmCowPages::m_lock` hold:

Before (`kernel/mm/page_queues.cpp`):
```cpp
    while (freed < target_frames && looks != 0) {
        looks -= 1;
        Candidate candidate;
        if (!oldest_reclaimable(&candidate)) {
            break;
        }
        if (VmCowPages::ReclaimResult::Evicted ==
            candidate.owner->reclaim_page(candidate.index, candidate.page)) {
            freed += 1;
        }
    }
```

After (`kernel/mm/page_queues.cpp` and `kernel/mm/vm_cow_pages.cpp`):
```cpp
    while (freed < target_frames && looks != 0) {
        CandidateBatch batch;
        auto const want = std::min(target_frames - freed, RECLAIM_BATCH_SIZE);
        if (!oldest_reclaimable_batch(want, &batch)) {
            break;
        }
        if (batch.count >= looks) {
            looks = 0;
        } else {
            looks -= batch.count;
        }
        freed += batch.owner->reclaim_pages(
            ustl::views::Span<VmCowPages::ReclaimItem const>(batch.items.data(), batch.count));
    }
```

**Reference**
- Zircon `PageQueues::PeekIsolate()` / `Evictor::EvictFromExternal()` (`zircon/kernel/vm/page_queues.cc`, `zircon/kernel/vm/evictor.cc`), which isolates bounded candidate batches before evicting pages from their owning `VmCowPages`.
- Linux `shrink_folio_list()` + `try_to_unmap_flush()` (`mm/vmscan.c`), which batches TLB shootdowns across a folio reclaim batch via `arch_tlbbatch_flush()` before freeing reclaimed pages back to the allocator.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='(vm_object|vm_object_paged|vm_cow_pages|page_queues)\.hpp$' kernel/mm/vm_object_paged.cpp kernel/mm/vm_cow_pages.cpp kernel/mm/page_queues.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.6s)`, `rel PASS (4.9s)`, `host-tests PASS (186/186)`.
- `kshell_run.py`: `PageQueues.*` (`1/1 PASS`), `PageReclaim.*` (`1/1 PASS`), `VmoSnapshot.*` (`1/1 PASS`).
- `pagequeues.bench` Stage 1 vs baseline (`n = 25`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| reclaim-4k-unmapped-64 | ns/64pages | ns | 188000 | 67000 | 2.81x | -64.4% |
| reclaim-4k-mapped-64 | ns/64pages | ns | 1983000 | 136000 | 14.58x | -93.1% |
| dedup-zero-unmapped-64 | ns/64pages | ns | 371000 | 281000 | 1.32x | -24.3% |
| dedup-zero-mapped-64 | ns/64pages | ns | 4095000 | 417000 | 9.82x | -89.8% |

**Deliberately not done**
Stage 1 preserves the existing two-phase `RemoveWrite -> rescan -> Unmap` zero-page deduplication sequence inside `VmCowPages::dedup_zero_pages()` so the gain of pure owner batching is isolated; Stage 2 collapses zero-page deduplication to a single `Unmap` shootdown and skips the second 4 KiB scan when the node has no mappings.

**How it was found**
`docs/repairs/261030/mm.md` item 2 and `pagequeues.bench` baseline measurements (`1.98 ms` and `4.10 ms` per `64` mapped pages).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is `PageQueues::RECLAIM_BATCH_SIZE` set to `32` rather than `64` or `128`?
2. Why must `TlbShootdownBatch::flush()` complete inside `VmCowPages::reclaim_pages()` *before* `m_pages.remove_page()` and `free_pages_batch()` release any physical frames?
3. Why must `oldest_reclaimable_batch()` cap its collected count at `std::min(target_frames - freed, RECLAIM_BATCH_SIZE)`?

## Deduplicate zero pages with a single Unmap shootdown and skip unmapped rescans (2026-12-07)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — update `dedup_zero_page()` documentation for single-phase `Unmap` and mapped-only post-shootdown verification
- `kernel/mm/vm_cow_pages.cpp` — eliminate the `RangeOp::RemoveWrite` pre-shootdown pass in `dedup_zero_pages()` and `dedup_zero_page()`, unmapping directly after the first zero scan and running the second zero scan only when `has_mappings_locked()` is true
- `kernel/tests/page_reclaim_test.cpp` — add `check_batch_reclaim_and_interleaved_dedup()` covering multi-batch (`> 32`-page) eviction across multiple mappings and interleaved zero/dirty single-pass batch deduplication
- `docs/repairs/261030/mm.md` — remove resolved item 2 (`A reclaimer and the VMOs it reclaims from contend on locks and on pages`)
- `.agents/skills/kernel-design/references/mm.md` — record owner-batched reclaim and single-pass `Unmap` zero-page deduplication
- `docs/perf/261207/page-reclaim.md` — record baseline, Stage 1, and Stage 2 statistics (`n = 25`) and raw CSV sample sets
- `.agents/tasks/page-reclaim-batch/RESULT.md` — summarize delivered commits and end-to-end speedups

**Symptom**
Even after Stage 1 owner batching (`e0620420`), `dedup-zero-mapped-64` (`417,000 ns`) still performed twice as many page-table walks and cross-CPU TLB shootdown IPIs as `reclaim-4k-mapped-64` (`136,000 ns`), and `dedup-zero-unmapped-64` (`281,000 ns`) still scanned every 4 KiB frame twice (`512 KiB` total) despite having zero user mappings.

**Cause**
`VmCowPages::dedup_zero_pages()` retained the legacy two-phase `RemoveWrite + flush -> is_zero_filled() -> Unmap + flush` protocol. Once the first optimistic `is_zero_filled()` scan confirms a page is all zero (keeping already-dirty pages mapped writable with zero PTE churn), issuing `RemoveWrite` before `Unmap` pays an extra full page-table walk and cross-CPU IPI barrier solely for the vanishingly rare case where a concurrent CPU writes to that exact zero page in the microsecond before shootdown completion. Furthermore, when `has_mappings_locked()` is false (while `m_lock` is held and the node is an unshared leaf with `pin_count() == 0`), no CPU has a hardware translation to the frame, making the second 4 KiB scan pure dead work.

**Change**
Unmap candidate zero pages directly in one `TlbShootdownBatch`, and re-verify `is_zero_filled()` after `unmap_batch.flush()` only when `mapped` is true (keeping any raced dirty page in `m_pages` on `PageKind::Anonymous` so the racing thread simply soft-faults its intact modified frame back in on next touch):

Before (`kernel/mm/vm_cow_pages.cpp`):
```cpp
    if (mapped) {
        TlbShootdownBatch write_batch;
        ...
        range_change_locked(offset, len, RangeOp::RemoveWrite, write_batch);
        ...
        write_batch.flush();
    }
    for (usize i = 0; i < cand_count; ++i) {
        if (!is_zero_filled(item.page)) {
            queues_of(item.page).set_anonymous(item.page, this, item.index);
            continue;
        }
        evict[evict_count++] = item;
    }
    if (mapped) {
        TlbShootdownBatch unmap_batch;
        ...
        range_change_locked(offset, len, RangeOp::Unmap, unmap_batch);
        ...
        unmap_batch.flush();
    }
```

After (`kernel/mm/vm_cow_pages.cpp`):
```cpp
    bool const mapped = has_mappings_locked();
    if (mapped) {
        TlbShootdownBatch unmap_batch;
        usize run_start = 0;
        while (run_start < cand_count) {
            usize run_end = run_start + 1;
            while (run_end < cand_count &&
                   candidates[run_end].index == candidates[run_end - 1].index + 1) {
                run_end += 1;
            }
            auto const offset = static_cast<usize>(candidates[run_start].index) << PAGE_SHIFT;
            auto const len = (run_end - run_start) * PAGE_SIZE;
            range_change_locked(offset, len, RangeOp::Unmap, unmap_batch);
            run_start = run_end;
        }
        unmap_batch.flush();
    }

    for (usize i = 0; i < cand_count; ++i) {
        auto const &item = candidates[i];
        if (mapped && !is_zero_filled(item.page)) {
            queues_of(item.page).set_anonymous(item.page, this, item.index);
            continue;
        }
        auto *const taken = m_pages.replace_page_with_zero_marker(item.index);
        ...
        pages_to_free[evict_count++] = item.page;
    }
```

**Reference**
- Zircon `VmCowPages::DedupZeroPage()` (`zircon/kernel/vm/vm_cow_pages.cc`) and Linux KSM `write_protect_page()` / `try_to_unmap()` (`mm/ksm.c`, `mm/rmap.c`): adapting to zero-page deduplication where unmapping directly after the lockless pre-scan cuts shootdown passes in half while preserving raced writes via `m_pages` retention.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='vm_cow_pages\.hpp$' kernel/mm/vm_cow_pages.cpp kernel/tests/page_reclaim_test.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.8s)`, `rel PASS (4.9s)`, `host-tests PASS (186/186)`.
- `kshell_run.py`: `PageQueues.*` (`1/1 PASS`), `PageReclaim.*` (`1/1 PASS`, including `check_zero_race()` `20,000` concurrent writes with `0` lost and `check_batch_reclaim_and_interleaved_dedup()`), `VmoSnapshot.*` (`1/1 PASS`).
- `pagequeues.bench` Stage 2 vs Stage 1 and vs baseline (`n = 25`):

| case | metric | unit | baseline | Stage 1 | Stage 2 | total ratio | total change |
|---|---|---|---|---|---|---|---|
| reclaim-4k-unmapped-64 | ns/64pages | ns | 188000 | 67000 | 63000 | 2.98x | -66.5% |
| reclaim-4k-mapped-64 | ns/64pages | ns | 1983000 | 136000 | 137000 | 14.47x | -93.1% |
| dedup-zero-unmapped-64 | ns/64pages | ns | 371000 | 281000 | 163000 | 2.28x | -56.1% |
| dedup-zero-mapped-64 | ns/64pages | ns | 4095000 | 417000 | 364000 | 11.25x | -91.1% |

**Deliberately not done**
- Kept the pre-unmap `is_zero_filled()` scan on mapped nodes: skipping it would unmap already-dirty zero-fork pages on their first inspection, forcing an avoidable minor soft fault on active writable pages.

**How it was found**
`pagequeues.bench` Stage 1 breakdown (`dedup-zero-mapped-64` at `417 us` vs `reclaim-4k-mapped-64` at `136 us`, and `dedup-zero-unmapped-64` at `281 us` vs `reclaim-4k-unmapped-64` at `67 us`).

**The user's prediction**
None

**Three questions you should be able to answer**
1. What happens if another CPU writes a non-zero byte through a writable PTE in the window between Scan #1 (`is_zero_filled()`) and `unmap_batch.flush()`, and why is no write ever lost?
2. Why is it still important to perform Scan #1 *before* `RangeOp::Unmap` on mapped pages rather than unmapping first and scanning only once?
3. Why is skipping Scan #2 safe when `has_mappings_locked()` returns `false` under `VmCowPages::m_lock`?
