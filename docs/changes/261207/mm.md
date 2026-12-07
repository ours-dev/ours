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
