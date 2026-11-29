# mm changes

## Refactor `VmPageList` and `VmPageSpliceList` with move-only RAII `Slot`, 16-slot chunks, and unified splice storage (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — make `Slot` move-only RAII (asserting `!is_page()` on destruction and overwrite, dropping unused `Tag::Borrowed` and `friend class VmPageSpliceList`), switch storage to 16-slot 128-byte `Node` chunks (`BTreeMap<PgOff, NodeOwner>` via `ustl::collections::Allocator<Node>`), return `Slot const *` from `lookup()`, take `Slot &` on `insert()` to avoid conditional use-after-move, and add `for_each()`, `for_each_in_range()`, `remove_in_range()`, `remove_all()`, `take_range_from()`, `pop_front_at()`, and `drain()`
- `kernel/mm/include/ours/mm/vm_page_splice_list.hpp`, `kernel/mm/vm_page_splice_list.cpp` — mark `VmPageSpliceList` `final`, replace duplicate `ktl::Vec<Held>` storage with an embedded `VmPageList`, enforce explicit `Initialized -> Finalized -> Processed` lifecycle states, add atomic `take_from()`, `insert()`, `finalize()`, and O(1) ascending `pop()`, and keep only `~VmPageSpliceList()` out-of-line in `.cpp`
- `kernel/mm/vm_cow_pages.cpp`, `kernel/mm/vm_object_paged.cpp` — replace all seven `next_slot()` loops and two-pass `reserve()` + `append_*()` splicing with `for_each()`, `for_each_in_range()`, `remove_in_range()`, `remove_all()`, `pages->take_from()`, and move-only `Slot` consumption
- `kernel/mm/tests/vm_page_list_smoke.cpp`, `kernel/mm/tests/BUILD.gn` — add host unit test covering `Slot` move semantics, 16-slot chunking, range walks/pruning, unaligned `take_from()`, and `VmPageSpliceList` destructor cleanup
- `kernel/tests/pager_test.cpp`, `kernel/tests/page_source_test.cpp`, `kernel/tests/page_queues_test.cpp`, `kernel/tests/page_reclaim_test.cpp`, `kernel/tests/vma_physical_test.cpp`, `kernel/tests/vmo_contiguous_test.cpp`, `kernel/tests/vmo_snapshot_test.cpp`, `kernel/tests/large_page_test.cpp` — update splice callers to `insert()` + `finalize()` + `is_initialized()` and adjust fault-injection sites for chunked `Collection` storage
- `docs/repairs/261129/mm.md` — remove resolved item 3 (`VmPageList` redundant B-tree traversals)

**Symptom**
Four structural issues spanned `VmPageList` and `VmPageSpliceList`: (1) `VmPageList::Slot` was a trivially copyable raw `usize`, so borrowing (`lookup()`) and ownership transfer (`VmPageSpliceList::pop()`) had the exact same type and silently allowed page leaks or double frees; (2) `VmPageList` stored one B-tree entry per 4 KiB page and exposed no range walk or mutating sweep, forcing seven hand-written `next_slot()` loops in `vm_cow_pages.cpp` with `O(k log N)` root-to-leaf descents and double `find()` + `erase()` per removal; (3) `VmPageSpliceList` duplicated sparse storage with `ktl::Vec<Held>`, requiring a two-pass count-then-`reserve()` dance in `take_pages_locked()` and lacking an explicit lifecycle state machine (an all-gap filled splice list still reported `is_fresh() == true`); (4) neither class had host unit tests.

**Cause**
`VmPageList` began as a thin flat map over `BTreeMap<PgOff, Slot>` when demand paging was first brought up, and `VmPageSpliceList` was added beside it as a flat `Vec<Held>` with `friend` access to `Slot`. Without RAII ownership on `Slot`, 16-slot chunking, and range transfer primitives on `VmPageList`, both callers and `VmPageSpliceList` had to re-implement sparse iteration, counting, and manual page-lifetime discipline.

**Change**
- Made `VmPageList::Slot` strictly move-only RAII (`~Slot()` and move-assignment assert `!is_page()`), with `lookup()` returning `Slot const *` (nullptr when empty) and `insert(PgOff, Slot &)` consuming `slot` only on `Status::Ok` so failed insertions preserve ownership without `bugprone-use-after-move`.
- Chunked `VmPageList` into 16-slot `Node` arrays (`sizeof(Node) == 128`, exact 128-byte slab, no padding) owned by `NodeOwner` via `ustl::collections::Allocator<Node>`, keeping `BTree::Node` in the 512-byte slab and maintaining the strict invariant that no empty chunk stays in `m_nodes`.
- Added single-descent `for_each_in_range()`, `remove_in_range()`, `remove_all()`, O(1) ascending `pop_front_at()`, and strong-OOM-safe `take_range_from()` (Phase 1 pre-allocates needed destination chunks and discards all on OOM before touching `source`; Phase 2 walks source and pre-allocated destination chunks in lockstep with zero destination tree lookups).
- Rebuilt `VmPageSpliceList` directly on `VmPageList` with an explicit `Initialized -> Finalized -> Processed` state machine:

```cpp
// kernel/mm/vm_cow_pages.cpp
return pages->take_from(m_pages, first, [&](PgOff const index, VmPageList::Slot &src) {
    m_lock.assert_held();
    auto const hides = shows_ancestor_page_locked(u64(index) << PAGE_SHIFT);
    if (src.is_zero_marker()) {
        if (!hides) {
            src.clear_zero_marker();
        }
        return VmPageList::Slot::zero_marker();
    }
    auto *const page = src.release_page();
    if (hides) {
        src = VmPageList::Slot::zero_marker();
    }
    unfile_page(page);
    return VmPageList::Slot::page(page);
});
```

**Reference**
Zircon `VmPageOrMarker`, `VmPageListNode`, `VmPageList`, and `VmPageSpliceList` (`zircon/kernel/vm/include/vm/vm_page_list.h`): move-only RAII slot ownership, 16-slot page-list nodes with no-empty-node invariant, range traversal/removal callbacks, and `VmPageSpliceList` built directly on `VmPageList` with explicit `Initialized -> Finalized -> Processed` states. Departed deliberately from Zircon's `VmPageSpliceList::AddPagesFrom()` partial-move-on-OOM behavior by pre-allocating destination chunks in `take_range_from()` to preserve strong exception safety on `take_pages()`.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 14 touched C++ files and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `vm_cow_pages.cpp`, `vm_object_paged.cpp`, `vm_page_splice_list.cpp`, and `vm_page_list_smoke.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 6.4s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.9s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.8s)` (including new `vm-page-list-smoke`)
- `python3 scripts/kshell_run.py --out out/mm-oop-review`: 9/9 QEMU suites passed (`VmoSnapshot.*`, `PageSource.*`, `Pager.*`, `PageReclaim.*`, `PageQueues.*`, `LargePage.*`, `VmoPin.*`, `VmoContiguous.*`, `VmaPhysical.*`).

**Deliberately not done**
Did not add sparse zero-interval sentinels (`IntervalType::Zero`), compressed-page references (`ReferenceValue`), or `VMPLCursor`, since this kernel does not yet have compression or sparse zero-interval tracking. Did not rewrite `ustl::collections::BTree::erase(iterator)` (tracked in `docs/repairs/260903/mm.md` item 10), though 16-slot chunking amortizes node erasures 16x.

**How it was found**
User requested a root-cause refactoring of `VmPageList` and `VmPageSpliceList` following the `kernel/mm` OOP review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did storing `Node` inline inside `ustl::collections::BTreeMap<PgOff, Node>` blow up B-tree node slab sizes, and why does `NodeOwner` keep `Node` at exactly 128 bytes and `BTree::Node` at 512 bytes?
2. How does `VmPageList::take_range_from()` preserve strong exception safety on OOM while performing zero B-tree lookups in the destination during Phase 2?
3. Why did `insert(PgOff, Slot &&)` trigger `bugprone-use-after-move` on error paths, and why is `insert(PgOff, Slot &)` the right signature for conditional ownership transfer?

## Promote `VmPageList::Slot` to standalone `VmPageOrMarker` (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — extract `VmPageList::Slot` to top-level `class VmPageOrMarker final` and rename internal chunk storage (`m_entries`, `entry_index`) from `slot` terminology
- `kernel/mm/include/ours/mm/types.hpp` — add forward declaration `class VmPageOrMarker;`
- `kernel/mm/include/ours/mm/vm_page_splice_list.hpp` — remove `using Slot = VmPageList::Slot;` and use `VmPageOrMarker` directly
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp`, `kernel/mm/vm_cow_pages.cpp` — switch all `VmPageList::Slot` references to `VmPageOrMarker`
- `kernel/mm/tests/vm_page_list_smoke.cpp`, `kernel/tests/pager_test.cpp`, `kernel/tests/page_source_test.cpp`, `kernel/tests/page_queues_test.cpp`, `kernel/tests/page_reclaim_test.cpp` — update tests to `VmPageOrMarker`

**Symptom**
Callers and `VmPageSpliceList` passed and returned a value named `VmPageList::Slot`, which describes a container position rather than the owned page-or-marker value being transferred.

**Cause**
The nested name `Slot` carried over from the pre-refactor flat map where it stood for a table slot, obscuring that it is an independent move-only tagged union shared by both `VmPageList` and `VmPageSpliceList`.

**Change**
Promoted `VmPageList::Slot` to a standalone `ours::mm::VmPageOrMarker` class in `vm_page_list.hpp`, dropped the `VmPageSpliceList::Slot` alias, and updated all kernel and test call sites:

```cpp
// kernel/mm/include/ours/mm/vm_page_list.hpp
class VmPageOrMarker final {
    using Self = VmPageOrMarker;
    ...
};
```

**Reference**
Zircon `VmPageOrMarker` (`zircon/kernel/vm/include/vm/vm_page_list.h`).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 10 touched C++ files and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `vm_cow_pages.cpp`, `vm_page_splice_list.cpp`, and `vm_page_list_smoke.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 30.3s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (6.1s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 5.1s)`

**Deliberately not done**
Kept the 16-entry `VmPageList::Node` chunk layout inside `BTreeMap` after confirming with the user that tuning B-tree `Order` alone cannot amortize per-page keys or eliminate intra-node binary searches.

**How it was found**
User feedback reviewing the `VmPageList` / `VmPageSpliceList` refactoring.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is `VmPageOrMarker` a better name than `VmPageList::Slot` for the value passed to `insert()` and returned by `pop()`?
2. Why can tuning `BTree::Order` lower tree height without eliminating the per-page key overhead that 16-entry `VmPageList::Node` chunks amortize?
3. Why does `VmPageOrMarker` stay 8 bytes instead of 16 bytes like `std::variant<std::monostate, VmPage *, ZeroMarker>`?

## Replace `VmPageSpliceList`'s embedded `VmPageList` with an inline window-chunk FIFO (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/vm_page_splice_list.hpp`, `kernel/mm/vm_page_splice_list.cpp` — replace the embedded `VmPageList` B-tree with one uniform 256-byte window `Chunk` (`CHUNK_CAPACITY = 29`, anchored at each chunk's first occupied relative index) stored inline (`m_inline`) with singly-linked overflow chunks, rename `insert()` to `append()` to reflect strictly ascending FIFO writes, pre-allocate overflow chunks in `take_from()` for strong OOM safety, and free consumed heap chunks eagerly during `pop()`
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — remove `take_range_from()`, `pop_front_at()`, and `<limits>` that only existed to back `VmPageSpliceList`
- `kernel/mm/tests/vm_page_list_smoke.cpp`, `kernel/tests/pager_test.cpp`, `kernel/tests/page_source_test.cpp`, `kernel/tests/page_queues_test.cpp`, `kernel/tests/page_reclaim_test.cpp`, `kernel/tests/vmo_snapshot_test.cpp` — switch splice builders to `append()`, cover multi-chunk overflow and abandoned-unfinalized cleanup on host, and add an overflow-chunk OOM test in `vmo_snapshot_test.cpp`

**Symptom**
Embedding a full `VmPageList` B-tree inside `VmPageSpliceList` forced two heap allocations (a 512-byte B-tree node plus a 128-byte chunk = 640 bytes), B-tree insertion, and B-tree erasure even for a 1-page pager supply, despite `VmPageSpliceList` living on the stack for microseconds and only ever performing strictly ascending write-once / read-once FIFO transfers.

**Cause**
A general-purpose B-tree optimizes for long-lived random lookup and arbitrary mutation. `VmPageSpliceList` never looks up randomly, never mutates out of order, and does not yet need Zircon's sparse `ZeroInterval` machinery that motivated modern Zircon to embed `VmPageList`. Meanwhile classic Zircon's `head_`/`middle_`/`tail_` split still broke every operation into three alignment-coupled branches and wasted prefix space on unaligned offsets.

**Change**
Replaced `VmPageSpliceList`'s backing store with a single uniform 256-byte window `Chunk` (`next`, `base`, `end`, `std::array<VmPageOrMarker, 29>` — exact 256-byte slab, zero padding):
- `m_inline` lives inline inside `VmPageSpliceList`, giving zero heap allocations for any run spanning up to 29 pages (including 4 KiB, 16 KiB, and 64 KiB supplies regardless of alignment).
- Each chunk anchors `base` at its first occupied relative index rather than forcing power-of-two alignment, so unaligned runs and leading gaps waste zero prefix slots and do not spuriously spill to the heap.
- Wider or sparse runs chain overflow chunks singly at `m_tail`; `take_from()` pre-allocates the exact overflow chunk count in Phase 1 (strong OOM safety) and transfers infallibly in Phase 2; `pop()` skips arbitrary gaps in O(1) and frees each consumed overflow chunk immediately.
- Removed `VmPageList::take_range_from()` and `pop_front_at()`, leaving `VmPageList` decoupled from `VmPageSpliceList`:

```cpp
// kernel/mm/include/ours/mm/vm_page_splice_list.hpp
struct Chunk final {
    Chunk *next = nullptr;
    usize base = 0;
    usize end = 0;
    std::array<VmPageOrMarker, CHUNK_CAPACITY> entries{};
};
static_assert(sizeof(Chunk) == 256,
              "Chunk must fit exactly in a 256-byte slab with no wasted padding");
```

**Reference**
Improved over both classic Zircon `VmPageSpliceList` (`head_`/`middle_`/`tail_` doubly-linked list) and modern Zircon `VmPageSpliceList` (embedded `VmPageList` in `zircon/kernel/vm/include/vm/vm_page_list.h`): avoids both modern Zircon's 640-byte heap/B-tree cost on small supplies and classic Zircon's 3-way alignment split and partial-move-on-OOM behavior.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 9 touched C++ files and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `vm_cow_pages.cpp`, `vm_page_splice_list.cpp`, and `vm_page_list_smoke.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 6.7s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.8s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review`: 5/5 QEMU suites passed (`VmoSnapshot.*`, `PageSource.*`, `Pager.*`, `PageReclaim.*`, `PageQueues.*`).

**Deliberately not done**
Did not add random-order `insert()` or `MutatePages()` on `VmPageSpliceList`: every producer fills in strictly ascending order, and naming the verb `append()` makes that FIFO invariant explicit.

**How it was found**
User questioned whether embedding a full `VmPageList` B-tree inside `VmPageSpliceList` matched its transient FIFO workload and asked for a first-principles improvement over Zircon.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does anchoring each `Chunk`'s `base` at its first occupied relative index (instead of aligning to `index & ~15`) prevent unaligned 16-page transfers from spilling to the heap and eliminate classic Zircon's `head_`/`middle_`/`tail_` 3-way split?
2. Why was `CHUNK_CAPACITY` chosen as `29` rather than `16` or `32`?
3. How does `VmPageSpliceList::take_from()` guarantee zero mutation of `source` on OOM while performing zero heap allocations for transfers up to 29 pages?

## Make `VmPageOrMarker`, `VmPageList`, and `VmPageSpliceList` extensible across kind, geometry, allocator, and gap-streaming axes (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — replace ad-hoc `ZERO_MARKER` bit checks in `VmPageOrMarker` with a unified 3-bit `enum class Kind : usize` (`Page = 0`, `ZeroMarker = 1`, leaving 6 spare kinds inside `PageFrame::ALIGNMENT == 64`); generalize `VmPageList` into `BasicVmPageList<FanOut = 16, Allocator = ustl::collections::Allocator>` with `FAN_OUT_SHIFT` derived via `std::countr_zero(FanOut)`, `std::has_single_bit` enforcement, and `MemoryResource &` constructor injection (`NodeGuard` RAII rollback, no per-node allocator pointer bloat)
- `kernel/mm/include/ours/mm/vm_page_splice_list.hpp` — generalize `VmPageSpliceList` into `BasicVmPageSpliceList<ChunkBytes = 256, Allocator = ustl::collections::Allocator>` deriving `CHUNK_CAPACITY` from `(ChunkBytes - sizeof(ChunkHeader)) / sizeof(VmPageOrMarker)` with zero hardcoded `29`, adding `MemoryResource &` injection, `mutate_entries()`, and resumable `consume(on_entry, on_gap)` streaming maximal coalesced gaps in O(entries + chunks); keep `class VmPageSpliceList final: public BasicVmPageSpliceList<>` forward-declarable
- `kernel/mm/tests/vm_page_list_smoke.cpp` — add host tests for custom `FanOut` (`8`/`32`), custom `ChunkBytes` (`128`/`256`/`512`), deterministic OOM rollback via `CountingResource` (chunk OOM, B-tree OOM, zero-alloc full-inline splice, overflow-chunk OOM), `mutate_entries()`, and resumable `consume()`

**Symptom**
Hardcoded constants (`CHUNK_CAPACITY = 29`, `PAGE_FAN_OUT = 16` + hand-written `FAN_OUT_SHIFT = 4`, ad-hoc `ZERO_MARKER = 1_bit`, and fixed `ustl::collections::Allocator` calls) froze geometry, allocator policy, and entry encoding, and `VmPageSpliceList` only exposed single-page `pop()` with no in-place mutation or coalesced-gap streaming hook.

**Cause**
Solving sizing and tagging with fixed magic numbers couples the implementation to one slab size, one architecture word width, one allocator, and two entry kinds, forcing future features (compressed references, sparse zero intervals, custom pools/NUMA allocators, host OOM testing) to rewrite the core containers.

**Change**
- Unified `VmPageOrMarker` tag encoding around `enum class Kind : usize` over `KIND_BITS = 3` (`encode()` / `payload()` / `kind()`).
- Parameterized `BasicVmPageList<FanOut, Allocator>` and `BasicVmPageSpliceList<ChunkBytes, Allocator>` with compile-time derived shifts/capacities and runtime `MemoryResource &` injection:

```cpp
// kernel/mm/include/ours/mm/vm_page_splice_list.hpp
static constexpr usize CHUNK_CAPACITY =
    (ChunkBytes - sizeof(ChunkHeader)) / sizeof(VmPageOrMarker);
```

- Added `mutate_entries()` and `consume(on_entry, on_gap)` on `BasicVmPageSpliceList`: because window-base chunks guarantee `entries[0]` and `entries[end - base - 1]` are always occupied, every gap reported to `on_gap(gap_start, gap_end)` is maximal without cross-chunk merging.

**Reference**
Zircon `VmPageOrMarker::kTypeBits`, `VmPageSpliceList::MutatePages()`, and `VmPageSpliceList::RemovePagesAndIterateGaps()` (`zircon/kernel/vm/include/vm/vm_page_list.h`), combined with C++23 compile-time geometry derivation and `MemoryResource` injection.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 3 touched C++ files and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `vm_cow_pages.cpp`, `vm_page_splice_list.cpp`, and `vm_page_list_smoke.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 6.1s)`
  - `dbg PASS (5.9s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.8s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.7s)`

**Deliberately not done**
Did not yet switch `VmCowPages::supply_pages_locked()` from `pop()` to `consume()` because `VmPageList` does not yet store sparse zero intervals; `consume()` is ready when zero intervals arrive.

**How it was found**
User feedback noting that hardcoded constants (`29`, `16`/`4`, fixed allocator, ad-hoc marker bit) hurt extensibility and requesting full support across all four extension axes.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does storing `NodeAllocator` once on `BasicVmPageList` (with `NodeGuard` RAII rollback during `insert()`) keep `BTree::Node` smaller than storing an allocator inside every `NodeOwner`?
2. Why does the window-base chunk invariant (`entries[0]` and `entries[end - base - 1]` always occupied) guarantee that every gap yielded by `consume(on_entry, on_gap)` is maximal without cross-chunk merging?
3. Why does keeping `class VmPageSpliceList final: public BasicVmPageSpliceList<>` preserve forward-declarability in `types.hpp` while still allowing callers to instantiate `BasicVmPageSpliceList<ChunkBytes, Allocator>`?

## Keep `VmPageList` and `VmPageSpliceList` as concrete non-template classes with derived constants (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — remove the `BasicVmPageList<FanOut, Allocator>` class template wrapper and restore concrete `class VmPageList final`, keeping `VmPageOrMarker::Kind`, derived `FAN_OUT_SHIFT = std::countr_zero(PAGE_FAN_OUT)`, and runtime `MemoryResource &` constructor injection
- `kernel/mm/include/ours/mm/vm_page_splice_list.hpp` — remove the `BasicVmPageSpliceList<ChunkBytes, Allocator>` class template and inheritance layer, restoring concrete `class VmPageSpliceList final` with derived `CHUNK_CAPACITY = (CHUNK_BYTES - sizeof(ChunkHeader)) / sizeof(VmPageOrMarker)`, runtime `MemoryResource &` injection, `mutate_entries()`, and `consume()`
- `kernel/mm/tests/vm_page_list_smoke.cpp` — update tests to use concrete `VmPageList` and `VmPageSpliceList` while keeping all `CountingResource` OOM, zero-alloc inline, `mutate_entries()`, and `consume()` checks

**Symptom**
Turning `VmPageList` and `VmPageSpliceList` into `BasicVmPageList<FanOut, Allocator>` and `BasicVmPageSpliceList<ChunkBytes, Allocator>` class templates introduced unnecessary template indirection and `Basic*` naming for single-instantiation kernel types.

**Cause**
Over-parameterizing compile-time constants into class template parameters instead of keeping concrete classes whose derived constants (`FAN_OUT_SHIFT`, `CHUNK_CAPACITY`) are computed cleanly from single named constants (`PAGE_FAN_OUT`, `CHUNK_BYTES`) with no raw magic literals.

**Change**
Collapsed `BasicVmPageList` back into `class VmPageList final` and `BasicVmPageSpliceList` back into `class VmPageSpliceList final`, retaining every non-template extensibility improvement (`VmPageOrMarker::Kind`, derived `FAN_OUT_SHIFT` and `CHUNK_CAPACITY`, `MemoryResource &` injection, `mutate_entries()`, and `consume()`):

```cpp
// kernel/mm/include/ours/mm/vm_page_splice_list.hpp
static constexpr usize CHUNK_BYTES = 256;
static constexpr usize CHUNK_CAPACITY =
    (CHUNK_BYTES - sizeof(ChunkHeader)) / sizeof(VmPageOrMarker);
```

**Reference**
None, this project's own design.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 3 touched C++ files and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `vm_cow_pages.cpp`, `vm_page_splice_list.cpp`, and `vm_page_list_smoke.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 5.9s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.4s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.7s)`

**Deliberately not done**
None.

**How it was found**
User pushed back on introducing unnecessary `Basic*` class templates and asked for plain concrete classes with derived constants and no magic literals.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is deriving `CHUNK_CAPACITY` from `(CHUNK_BYTES - sizeof(ChunkHeader)) / sizeof(VmPageOrMarker)` on a concrete class better than either hardcoding `29` or introducing a `BasicVmPageSpliceList<ChunkBytes>` class template?
2. Why does runtime `MemoryResource &` constructor injection give allocator flexibility and host OOM testing without making `VmPageList` or `VmPageSpliceList` a class template?
3. What changes if `CHUNK_BYTES` is later changed from `256` to `512` or `ChunkHeader` gains a new field?

## Remove redundant PMM/VMM passkey types and `layer_keys.hpp` headers (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/priv/layer_keys.hpp` — delete header defining `NodeLayerKey` and `ZoneLayerKey`
- `kernel/mm/include/ours/mm/test/layer_keys.hpp` — delete header defining `test::LayerKeys` backdoor factory
- `kernel/mm/include/ours/mm/pm_node.hpp` — remove `NodeLayerKey` parameter from `alloc_frames()` and `free_frames()`
- `kernel/mm/pm_node.cpp` — remove `NodeLayerKey` parameters and `ZoneLayerKey{}` call arguments
- `kernel/mm/include/ours/mm/pm_zone.hpp` — remove `#include <ours/mm/priv/layer_keys.hpp>` and `ZoneLayerKey` parameter from `alloc_frames()`, `free_frames()`, and `adopt()`
- `kernel/mm/pm_zone.cpp` — remove `ZoneLayerKey` parameters from `alloc_frames()`, `free_frames()`, and `adopt()`
- `kernel/mm/include/ours/mm/pm_frame.hpp` — remove `PipelineKey` class and parameter from `make_block()`, `split()`, and `clear_block()`
- `kernel/mm/pmm.cpp` — remove `priv::Pipeline::node_key()`, `zone_key()`, and `block_key()` along with their passkey arguments while keeping `wire_key()` for `WireKey`
- `kernel/mm/include/ours/mm/vm_object_paged.hpp` — remove `ViewGroupKey` class and parameter from `add_sibling_view_locked()`, `remove_sibling_view_locked()`, `promote_next_view_locked()`, and `operate_views_locked()`
- `kernel/mm/vm_object_paged.cpp` — remove `ViewGroupKey` parameters from `promote_next_view_locked()` and `operate_views_locked()`
- `kernel/mm/vm_cow_pages.cpp` — remove `VmObjectPaged::ViewGroupKey{}` call arguments
- `kernel/tests/pm_zone_test.cpp` — remove `#include <ours/mm/test/layer_keys.hpp>` and `mm::test::LayerKeys::zone()` arguments
- `kernel/tests/pm_node_test.cpp` — remove `#include <ours/mm/test/layer_keys.hpp>` and `mm::test::LayerKeys::{node,zone}()` arguments
- `kernel/tests/page_reclaim_test.cpp` — remove `#include <ours/mm/test/layer_keys.hpp>` and `mm::test::LayerKeys::zone()` arguments
- `.agents/skills/kernel-design/references/mm.md` — document the removal of `NodeLayerKey`, `ZoneLayerKey`, `test::LayerKeys`, `PipelineKey`, and `ViewGroupKey`, keeping only `WireKey` and `FrameBuddyKey`

**Symptom**
Five passkey types (`NodeLayerKey`, `ZoneLayerKey`, `test::LayerKeys`, `PipelineKey`, `ViewGroupKey`) added extra parameter noise across `PmNode`, `PmZone`, `PmFrame`, `Pmm`, `VmObjectPaged`, `VmCowPages`, and three kernel test files without enforcing an actual visibility boundary.

**Cause**
Zero production translation units outside `kernel/mm/` include `pm_node.hpp` or `pm_zone.hpp`, and `test/layer_keys.hpp` exposed a public factory that any file could include anyway; `PipelineKey` and `ViewGroupKey` likewise gated already-internal APIs rather than an externally reachable invariant.

**Change**
Deleted `priv/layer_keys.hpp` and `test/layer_keys.hpp`, removed `NodeLayerKey`, `ZoneLayerKey`, `PipelineKey`, and `ViewGroupKey` from all method signatures and call sites, and updated `.agents/skills/kernel-design/references/mm.md` so only the two invariant-protecting passkeys (`WireKey` and `FrameBuddyKey`) remain:

```cpp
// kernel/mm/include/ours/mm/pm_zone.hpp
[[nodiscard]]
auto alloc_frames(usize order) -> ustl::Option<PmFrame &>;
[[nodiscard]]
auto free_frames(PmFrame &frame) -> FreeOutcome;
auto adopt(PmFrame &frame, usize order) -> void;
```

**Reference**
None, this project's own design.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 12 modified C++ files and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `pm_node.cpp`, `pm_zone.cpp`, `pmm.cpp`, `vm_object_paged.cpp`, and `vm_cow_pages.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 1.2s)`
  - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.9s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.6s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=PmNode.*" "ktest sel=PmZone.*" "ktest sel=PageReclaim.*" "ktest sel=VmoSnapshot.*"`:
  - `PmNode.*`: 6 passed, 0 failed, 15 skipped
  - `PmZone.*`: 1 passed, 0 failed, 0 skipped
  - `PageReclaim.*`: 1 passed, 0 failed, 0 skipped
  - `VmoSnapshot.*`: 1 passed, 0 failed, 0 skipped

**Deliberately not done**
Kept `WireKey` and `FrameBuddyKey` intact because they guard `PmFrame`'s `Reserved`/`Role::Pmm` invariants on the public `pm_frame.hpp` header with no test backdoor.

**How it was found**
User asked about the redundant `*LayerKey` in PMM and requested removing the unnecessary passkeys and updating the design doc.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did `test/layer_keys.hpp` undermine the compile-time encapsulation that `NodeLayerKey` and `ZoneLayerKey` were supposed to provide?
2. What distinguishes `WireKey` and `FrameBuddyKey` (kept) from `NodeLayerKey`, `ZoneLayerKey`, `PipelineKey`, and `ViewGroupKey` (removed)?
3. If `PmNode` and `PmZone` headers are only included inside `kernel/mm/` and `kernel/tests/`, why is header placement (`priv/`) or build-target visibility a cleaner boundary than passing empty key tags on every call?

## Redesign `PageQueues` with sleepable `Mutex`, lock-free `mark_accessed`/`take_accessed`, and batched splice reconcile (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/pm_frame.hpp` — split `page::VmmBody::queue` into `u8 list_queue` (physical list/counter slot guarded by `PageQueues::m_lock`) and `mutable u64 logical_queue` (atomic `PageKind` + 60-bit monotonic generation accessed via `std::atomic_ref<u64>`, fitting within the existing 32-byte `BODY_SIZE` and 64-byte `PageFrame`)
- `kernel/mm/pmm.cpp` — assert both `list_queue == 0` and `logical_queue == 0` in `prepare_free()`
- `kernel/mm/include/ours/mm/page_queues.hpp` — downgrade `m_lock` from `sync::SpinLock` to sleepable `sync::Mutex`, add `m_aging_lock`, `RECONCILE_BATCH_SIZE = 256`, 64-bit monotonic `m_lrugen`/`m_mrugen`, and `generation_count(usize age)`
- `kernel/mm/page_queues.cpp` — make `mark_accessed()`, `take_accessed()`, and `kind_of()` lock-free; walk contiguous 2 MiB leaf descriptors directly via `&first[i]`; implement bounded batched reconcile with O(1) range `splice()` in `rotate_reclaimable_queues()` and lazy promotion in `oldest_reclaimable()`
- `kernel/tests/page_queues_test.cpp` — add coverage for `generation_count()`, full-ring folding age clamping, and lazy promotion of a lock-free accessed page during `reclaim(1)`
- `benches/kernel/mm/page_queues_bench.cpp` — add `pagequeues.bench` measuring `harvest-2m-leaf`, `mark-accessed-512-cold`, `mark-accessed-512-hot`, and `rotate-fold-2048`
- `benches/kernel/mm/BUILD.gn` — add `page-queues-bench` source set
- `benches/kernel/BUILD.gn` — wire `mm:page-queues-bench` into `//benches/kernel:commands`
- `docs/perf/261129/page-queues.md` — record baseline and Stage 1–3 measurements with raw CSVs in `docs/perf/261129/page-queues/`
- `docs/repairs/261129/mm.md` — remove resolved repair item 1 (`PageQueues::take_accessed()`)

**Symptom**
`PageQueues` held an IRQ-disabled `SpinLock` (`m_lock`) across every queue operation, causing `take_accessed()` to acquire `m_lock` and call `phys_to_frame()` 512 times per 2 MiB leaf while nested inside `PageTable::m_lock` (705 us/leaf median on QEMU), and forcing `advance_lru_locked()` to walk every page in the oldest generation under the IRQ-disabled spinlock to rewrite `vmm.queue`.

**Cause**
A single `u8 queue` field conflated physical list/counter membership with logical generation age, while calling `mark_accessed()` directly under `PageTable::m_lock` forced `PageQueues::m_lock` to be an `IrqSave` `SpinLock` that could not sleep or release between batches.

**Change**
Separated `page::VmmBody` into physical `u8 list_queue` (owned by sleepable `sync::Mutex m_lock`) and atomic `u64 logical_queue` (`(gen << 4) | PageKind`, accessed lock-free via `std::atomic_ref<u64>`). `mark_accessed()`, `take_accessed()`, and `kind_of()` no longer touch `m_lock`; `remove()` clears `logical_queue` to `None` before unlinking via `list_queue`, preventing both use-after-free resurrection and `m_sizes[]` bucket corruption. `rotate_reclaimable_queues()` serializes rotations under `m_aging_lock` and drains the oldest slot in 256-page batches under `m_lock`, using O(1) `List::splice()` for contiguous runs of unaccessed pages and promoting accessed pages to their target slots while preserving exact per-generation `m_sizes`:

```cpp
// kernel/mm/page_queues.cpp
auto PageQueues::mark_accessed_at(VmPage *const page, u64 const mru) -> void {
    auto *const vmm = page->try_as<page::VmmBody>();
    if (vmm == nullptr) {
        return;
    }
    auto logical = atomic_logical(*vmm);
    auto current = logical.load(std::memory_order_acquire);
    while (decode_kind(current) == PageKind::Reclaimable) {
        if (decode_gen(current) >= mru) {
            return;
        }
        auto const desired = encode_logical(PageKind::Reclaimable, mru);
        if (logical.compare_exchange_weak(current, desired, std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
            return;
        }
    }
}
```

**Reference**
Zircon `PageQueues` lock-free accessed-bit update (`MarkAccessedDeferredCount`) with sleepable `lock_` and deferred LRU list reconciliation in `zircon/kernel/vm/page_queues.cc`.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 6 touched C++ files, `scripts/format_gn.py` on both touched `BUILD.gn` files, and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `page_queues.cpp`, `pmm.cpp`, and `page_queues_bench.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 1.3s)`
  - `dbg PASS (6.2s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.7s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=PageQueues.*" "ktest sel=PageReclaim.*"`:
  - `PageQueues.*`: 1 passed, 0 failed, 0 skipped
  - `PageReclaim.*`: 1 passed, 0 failed, 0 skipped
- `pagequeues.bench csv samples=25` (full report in `docs/perf/261129/page-queues.md`):
  - `harvest-2m-leaf`: 705000 ns -> 23750 ns (29.68x faster, -96.6%)
  - `mark-accessed-512-cold`: 2253000 ns -> 12000 ns (187.75x faster, -99.5%)
  - `mark-accessed-512-hot`: 701000 ns -> 10000 ns (70.10x faster, -98.6%)
  - `rotate-fold-2048`: 114000 ns (unbounded IRQ-off SpinLock) -> 4040000 ns (Stage 1) -> 324000 ns (Stage 2) -> 170000 ns (Stage 3, 8 preemptible IRQ-on Mutex batches of 256 pages)

**Deliberately not done**
Did not yet add adaptive aging or MGLRU policy heuristics; per-generation `m_sizes` and `generation_count(age)` are preserved so those can be layered on directly.

**How it was found**
User asked for first-principles redesigns across `kernel/mm/` and instructed not to discard per-generation count extensibility or future optimization ceilings.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does separating `vmm.list_queue` (owned by `m_lock`) from `vmm.logical_queue` (atomic `std::atomic_ref<u64>`) prevent `remove()` from corrupting `m_sizes[]` when `mark_accessed()` ran concurrently without holding `m_lock`?
2. Why can `take_accessed()` safely run lock-free inside `PageTable::m_lock` without risking use-after-free or lock-order inversion with sleepable `PageQueues::m_lock`?
3. Why did Stage 1's per-page `unlink() + push_back()` make `rotate-fold-2048` 35x slower than baseline, and how did O(1) range `splice()` in Stage 2 and raising `RECONCILE_BATCH_SIZE` to 256 in Stage 3 recover it while keeping interrupts enabled?

## Redesign `ProtectionRanges` with zero-alloc single-regime fast path and local `O(K + log N)` coalesce (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/protection_ranges.hpp` — add inline `m_default_flags` single-regime fast path (empty `m_regions`), runtime `MemoryResource &` constructor, direct `flags_at(VirtAddr)` lookup, 16-byte `Region{base, mmuf}` (dropping redundant `end`), and single-pass `Enumerator` without `make_enumerator()` pre-scan
- `kernel/mm/protection_ranges.cpp` — keep `init()` and full-window `update()` allocation-free, lazily materialize `m_regions` on the first partial split, collapse back to inline mode (`m_regions.clear()`) when coalescing returns to 1 regime, and replace whole-tree `coalesce()` with local `O(K + log N)` interior erasure and boundary merges
- `kernel/mm/vm_mapping.cpp` — switch `VmMapping::page_fault()` to `m_protection_ranges.flags_at(va)`
- `kernel/mm/tests/protection_ranges_smoke.cpp` — verify zero-alloc `init()`, zero-alloc full-window `update()`, `flags_at()`, collapse-to-zero-live-bytes on restore and `PendingUpdate` abort, and OOM split rollback
- `benches/kernel/mm/protection_ranges_bench.cpp` — add host microbenchmark measuring `init-single`, `lookup-single`, `protect-full`, `protect-guard-512`, and `lookup-1025-regimes`
- `benches/kernel/mm/BUILD.gn` — add `protection-ranges-bench` host executable target
- `benches/BUILD.gn` — wire `kernel/mm:protection-ranges-bench` into `//benches:benches`
- `docs/perf/261129/protection-ranges.md` — record baseline vs Stage 1 statistics and raw CSVs in `docs/perf/261129/protection-ranges/`

**Symptom**
Every `VmMapping::create()` allocated a 632-byte `BTree` node on the heap inside `ProtectionRanges::init()`, every `VmMapping::page_fault()` walked that heap tree just to fetch a single uniform `MmuFlags`, and carving 512 alternating guard pages took 1.90 ms because `coalesce()` swept the entire `BTree` on every `update()`.

**Cause**
`ProtectionRanges` always populated `m_regions` with an initial 24-byte `Region{base, end, mmuf}` on `init()` instead of storing the uniform single-regime flags inline, and ran a full-window linear scan in `coalesce()` instead of locally merging only the modified range's neighbours.

**Change**
Kept `m_regions` empty whenever a mapping has one uniform regime (`m_default_flags` inline), shrinking `Region` to `{VirtAddr base; MmuFlags mmuf;}` (16 bytes) so `end` is derived from the next region's `base` or `m_end`, and replacing whole-window `coalesce()` with local boundary merges plus automatic collapse back to inline mode when a single region remains:

```cpp
// kernel/mm/include/ours/mm/protection_ranges.hpp
[[nodiscard]]
FORCE_INLINE
auto flags_at(VirtAddr const addr) const -> MmuFlags {
    DEBUG_ASSERT(m_base < m_end, "flags_at before init");
    DEBUG_ASSERT(addr >= m_base && addr < m_end, "address escapes the window");
    if (m_regions.empty()) {
        return m_default_flags;
    }
    return region_containing(addr)->mmuf;
}
```

**Reference**
Zircon `VmMapping::ProtectionRanges` single-region inline fast path (`zircon/kernel/vm/include/vm/vm_address_region.h`).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 5 touched C++ files, `scripts/format_gn.py` on both touched `BUILD.gn` files, `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `protection_ranges.cpp` and `vm_mapping.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 23.0s)`
  - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.8s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.7s)` (includes `protection-ranges-smoke`)
- `out/mm-oop-review/host/obj/benches/kernel/mm/protection-ranges-bench csv rounds=30` (full report in `docs/perf/261129/protection-ranges.md`):
  - `init-single`: 45.4 ns -> 4.53 ns (10.02x faster, -90.0%), 1 -> 0 allocs, 632 -> 0 live heap bytes/mapping
  - `lookup-single`: 8.07 ns -> 3.49 ns (2.31x faster, -56.8%)
  - `protect-full`: 14.6 ns -> 6.92 ns (2.12x faster, -52.7%)
  - `protect-guard-512`: 1904104 ns -> 141938 ns (13.42x faster, -92.5%)

**Deliberately not done**
Kept `BTree` for the multi-region fallback rather than switching to a flat vector so mappings with thousands of guard pages retain `O(log N)` update and lookup complexity.

**How it was found**
First-principles review of `kernel/mm/` data structures identifying per-mapping heap allocation and quadratic whole-tree coalescing in `ProtectionRanges`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does dropping `Region::end` from `ProtectionRanges::Region` both shrink each entry by 33% and eliminate iterator-invalidation re-lookup bugs during `prepare_update()` boundary splits?
2. Why must `PendingUpdate` still keep old permissions visible until `commit()` even when `prepare_update()` lazily materializes `m_regions` from inline single-regime mode?
3. Why did we keep `BTree` (rather than a sorted small vector) for the multi-regime fallback once a mapping splits?

## Add `PmZone` per-CPU frame cache (PCP) and skip `thread->get_resource_lock()` on policy-less fast path (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/pm_zone.hpp` — implement cache-line-aligned `FramePcpuCache<NUM_PCPU_ORDERS>` (LIFO `push_front`/`pop_front`, tail `pop_back`, relaxed `cached_frames`), raise `MAX_PCPU_CACHE_ORDER = 3` (`PCPU_ORDER0_BATCH = 16`, `PCPU_ORDER0_HIGH = 64` with derived per-order helpers), add `init_all_pcpu_caches()`, `drain_local_pcpu()`, and `drain_local_all_zones()`
- `kernel/mm/pm_zone.cpp` — serve orders `0..3` through `CpuLocal::Pinned<PcpuCache, IrqSave>` with zero `m_lock` and zero `LOCK` ops on fast path, batch refill/drain under `m_lock`, bypass PCP at or below `normal_low_floor()`, clear frame role before caching, drain local PCP on buddy miss / `free_block_profile()` / `count_free_frames()`, and register `CPU_HOTPLUG_HOOK(PmZonePcpuCache, ...)` for CPU offline
- `kernel/mm/init_pmm.cpp` — call `PmZone::init_all_pcpu_caches()` at the start of `init_cache()` once `CpuLocal` is live
- `kernel/mm/page_queues.cpp` — drain local PCP via `PmZone::drain_local_all_zones()` at the end of `reclaim()` and `dedup_zero_pages()` when `freed != 0` so reclaimed frames immediately become visible to `MemoryWatchdog` and all CPUs
- `kernel/mm/include/ours/mm/alloc_state.hpp` — add atomic `has_policy()` updated in `replace_policy()`
- `kernel/mm/pmm.cpp` — pass `m_flags` into `resolve_home()` and skip `thread->get_resource_lock()` whenever `Gaf::ThisNode` is set or `!thread->alloc_state().has_policy()`
- `benches/kernel/mm/pmm_pcpu_bench.cpp` — add `pmm.bench` measuring `single-order0-pair`, `single-order0-burst`, `single-order2-pair`, and 4-CPU `smp-order0-burst`
- `benches/kernel/mm/BUILD.gn` — add `pmm-pcpu-bench` source set
- `benches/kernel/BUILD.gn` — wire `mm:pmm-pcpu-bench` into `//benches/kernel:commands`
- `docs/perf/261129/pmm-pcpu.md` — record baseline, Stage 1, and Stage 2 statistics with raw CSVs in `docs/perf/261129/pmm-pcpu/`
- `docs/repairs/261129/mm.md` — remove resolved repair item 1 (`AllocationRun::begin()` locking `thread->get_resource_lock()` for `Gaf::ThisNode`)

**Symptom**
Every low-order `alloc_frames()` and `free_frames()` hit `PmZone::m_lock` (`SpinLock + IrqSave`) and `FrameBuddy`, serializing all 4 CPUs on one zone lock, and every node-less `alloc_frames()` additionally took `thread->get_resource_lock()` even for `Gaf::ThisNode` or threads with no placement policy.

**Cause**
`PmZone::MAX_PCPU_CACHE_ORDER` was left at 0 with an empty placeholder `FramePcpuCache`, and `resolve_home()` unconditionally called `thread_policy()` without checking `Gaf::ThisNode` or whether the thread had a policy installed.

**Change**
Enabled `PmZone`'s per-CPU frame cache for orders `0..3` via `CpuLocal::Pinned<PcpuCache, IrqSave>` (LIFO fast path, batch refill/drain, watermark bypass at `normal_low_floor()`, local drain on miss/diagnostics/reclaim/CPU offline), and skipped `thread->get_resource_lock()` when `Gaf::ThisNode` or `!has_policy()`:

```cpp
// kernel/mm/pm_zone.cpp
if (order <= MAX_PCPU_CACHE_ORDER && m_pcpu_ready.load(std::memory_order_acquire)) {
    CpuLocal::Pinned<PcpuCache, IrqSave> pcpu{m_frame_cache};
    if (auto taken = pcpu->pop_front(order)) {
        return taken;
    }
    ...
}
```

**Reference**
Linux per-CPU pagesets (`mm/page_alloc.c`: `rmqueue_pcplist()`, `free_unref_page_commit()`, `drain_zone_pages()`) and `__alloc_pages_noprof()` skipping `get_task_policy()` on `__GFP_THISNODE`.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 7 touched C++ files, `scripts/format_gn.py` on both touched `BUILD.gn` files, `clang-tidy` on `pm_zone.cpp`, `init_pmm.cpp`, `page_queues.cpp`, `pmm.cpp`, and `pmm_pcpu_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 0.3s)`
  - `dbg PASS (5.9s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.7s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.7s)`
- `kshell_run.py`: `PmZone.*`, `PmNode.*`, `VmoContiguous.*`, and `PageReclaim.*` all passed (`0 failed`).
- `pmm.bench csv samples=25` (full report in `docs/perf/261129/pmm-pcpu.md`):
  - `single-order0-pair`: 40845 ns -> 28714 ns (Stage 1) -> 26808 ns (Stage 2, 1.52x faster, -34.4%)
  - `single-order0-burst`: 40179 ns -> 29850 ns (Stage 1) -> 27837 ns (Stage 2, 1.44x faster, -30.7%)
  - `single-order2-pair`: 41324 ns -> 29025 ns (Stage 1) -> 26853 ns (Stage 2, 1.54x faster, -35.0%)
  - `smp-order0-burst`: 32978 ns -> 26585 ns (Stage 1) -> 25827 ns (Stage 2, 1.28x faster, -21.7%)

**Deliberately not done**
Did not add remote-CPU IPI draining (`drain_all_pcpu()`) on OOM yet; local draining on buddy miss, reclaim, diagnostics, and CPU offline covers all single-node and pressure paths without adding IPI lock-order constraints.

**How it was found**
First-principles review of `PmZone` (`MAX_PCPU_CACHE_ORDER = 0`) combined with repair item 1 in `docs/repairs/261129/mm.md`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did `PageReclaim.*` fail before we drained local PCP in `PageQueues::reclaim()`, and why is draining at reclaim exit better than scanning every CPU's PCP cache inside `approx_free_frame_count()` on every `alloc_frames()`?
2. Why must `PmZone::free_frames()` bypass PCP when `m_free_frames <= normal_low_floor()` and call `frame.clear_role()` before pushing a frame into PCP?
3. Why is `AllocState::has_policy()` safe to read without `thread->get_resource_lock()` when `set_thread_policy()` is called only by the owning thread?

## Early-stop `AllocPolicy::nth_node()` via `ustl::BitSet::find_nth_set()` (2026-11-29)

**Files**
- `system/lib/ustl/include/ustl/bitset.hpp` — add `constexpr auto find_nth_set(Size n, Index fallback) const noexcept -> Index` skipping whole 64-bit words via `ustl::popcount()` and exiting immediately at the `n`th set bit via `ustl::countr_zero()`
- `kernel/mm/include/ours/mm/priv/alloc_policy.hpp` — replace `AllocPolicy::nth_node()` full-mask `for_each()` scan with `nodes.find_nth_set(n, INVALID_NODE_ID)` and reuse a single `round.count()` result in `AllocPolicy::place()`
- `kernel/mm/tests/alloc_request_smoke.cpp` — add `bitset_find_nth_set()` covering empty masks, multi-word (`BitSet<130>`) boundaries, and out-of-range fallback
- `benches/kernel/mm/alloc_policy_bench.cpp` — add host microbenchmark for 32-node `AllocPolicy::Kind::Interleave` placement (`interleave-first-of-32`, `interleave-cycle-32`)
- `benches/kernel/mm/BUILD.gn` — register `alloc-policy-bench` host target with `-DMM_NUMA=1`
- `benches/BUILD.gn` — wire `alloc-policy-bench` into `//benches:benches`
- `docs/perf/261129/alloc-policy-interleave.md` — performance report with baseline and stage-1 CSV samples
- `docs/perf/261129/alloc-policy-interleave/baseline.csv` — baseline host samples (30 rounds)
- `docs/perf/261129/alloc-policy-interleave/stage-1.csv` — stage-1 host samples (30 rounds)
- `docs/repairs/261129/mm.md` — delete resolved `AllocPolicy::nth_node()` repair item

**Symptom**
`AllocPolicy::nth_node()` called `nodes.for_each(...)` over every set bit in the `NodeMask` even after `seen == n` had already found the target node, making `AllocPolicy::Kind::Interleave` pay a full-mask walk on every placement.

**Cause**
`ustl::BitSet::for_each()` had no early-exit mechanism and no rank-selection primitive, and `AllocPolicy::place()` checked `round.any()` before calling `round.count()` separately.

**Change**
Added `ustl::BitSet::find_nth_set(Size n, Index fallback)` using `ustl::popcount()` to skip whole words and `ustl::countr_zero()` to stop as soon as `n` reaches zero, and switched `AllocPolicy::nth_node()` to call it:

```cpp
// system/lib/ustl/include/ustl/bitset.hpp
[[nodiscard]]
constexpr auto find_nth_set(Size n, Index fallback) const noexcept -> Index {
    for (Size word_index = 0; word_index < WORD_COUNT; ++word_index) {
        auto word = m_words[word_index];
        auto const word_bits = static_cast<Size>(ustl::popcount(word));
        if (n >= word_bits) {
            n -= word_bits;
            continue;
        }
        while (n > 0) {
            word &= word - Word{1};
            n -= 1;
        }
        auto const bit = static_cast<Size>(ustl::countr_zero(word));
        return static_cast<Index>(word_index * BITS_PER_WORD + bit);
    }
    return fallback;
}
```

**Reference**
Linux `interleave_nodes()` / `next_node_in()` (`mm/mempolicy.c`).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 4 touched C++ files, `scripts/format_gn.py` on both touched `BUILD.gn` files, `clang-tidy` on `alloc_request_smoke.cpp` and `alloc_policy_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `out/mm-oop-review/host/obj/kernel/mm/tests/alloc-request-smoke`: `ok` (including multi-word `bitset_find_nth_set`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 33.2s)`
  - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 5.3s)`
- `alloc-policy-bench csv rounds=30` (full report in `docs/perf/261129/alloc-policy-interleave.md`):
  - `interleave-first-of-32`: 11.3 ns -> 0.43 ns (26.37x faster, -96.2%)
  - `interleave-cycle-32`: 11.3 ns -> 4.06 ns (2.79x faster, -64.1%)

**Deliberately not done**
Did not add architecture-specific `PDEP`/`TZCNT` intrinsics; the portable `popcount` + bit-clearing loop is `constexpr`, works across all architectures and word counts, and already cuts `interleave-cycle-32` by 64.1%.

**How it was found**
Repair item 2 in `docs/repairs/261129/mm.md` from the PMM review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does `find_nth_set()` skip whole 64-bit words with `ustl::popcount(word)` before clearing individual bits?
2. Why did `interleave-first-of-32` drop 26.37x while `interleave-cycle-32` dropped 2.79x?
3. What prevents the compiler from constant-folding `AllocPolicy::place()` in `alloc_policy_bench.cpp`?

## Skip redundant per-page `RangeOp::Unmap` in `VmCowPages::take_pages_locked()` (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — add `VmCowPages::CowUnmap { Required, AlreadyUnmapped }`, pass it explicitly to `cow_page()`, and update the outdated comment on `cow_page()` unmapping behavior
- `kernel/mm/vm_cow_pages.cpp` — pass `CowUnmap::AlreadyUnmapped` from `take_pages_locked()` after its upfront `range_change_locked(offset, len, RangeOp::Unmap)` and `CowUnmap::Required` from `Cursor::require_owned_page()`, gating `cow_page()`'s per-page `RangeOp::Unmap` on `unmap == CowUnmap::Required`
- `benches/kernel/mm/cow_take_pages_bench.cpp` — add `cowtakepages.bench` kernel microbenchmark measuring 64-page clone `take_pages()` with 1, 4, and 8 active read-only mappings
- `benches/kernel/mm/BUILD.gn` — register `cow-take-pages-bench` kernel source_set
- `benches/kernel/BUILD.gn` — link `mm:cow-take-pages-bench` into `//benches/kernel:commands`
- `docs/perf/261129/cow-take-pages-unmap.md` — performance report with baseline and stage-1 CSV samples
- `docs/perf/261129/cow-take-pages-unmap/baseline.csv` — baseline QEMU samples (25 rounds)
- `docs/perf/261129/cow-take-pages-unmap/stage-1.csv` — stage-1 QEMU samples (25 rounds)
- `docs/repairs/261129/mm.md` — delete resolved `take_pages_locked()` redundant unmap repair item

**Symptom**
Calling `take_pages()` on a mapped COW clone repeated `range_change_locked(at, PAGE_SIZE, RangeOp::Unmap)` inside `cow_page()` for every inherited page even though `take_pages_locked()` had already unmapped `[offset, offset + len)` up front under the same held lock, causing latency to grow linearly with the number of active mappings.

**Cause**
`cow_page()` had no parameter distinguishing write-fault forks (which must unmap stale read-only mappings of the inherited frame) from `take_pages_locked()` (which already unmapped the entire target range while holding `m_lock`, preventing any fault from re-mapping a page in the range until the lock is released).

**Change**
Added an explicit `CowUnmap` parameter to `VmCowPages::cow_page()` so `take_pages_locked()` passes `CowUnmap::AlreadyUnmapped` and `Cursor::require_owned_page()` passes `CowUnmap::Required`:

```cpp
// kernel/mm/vm_cow_pages.cpp
if (unmap == CowUnmap::Required) {
    // Every mapping of this offset may still point at the inherited frame.
    range_change_locked(offset, PAGE_SIZE, RangeOp::Unmap);
}
```

**Reference**
Zircon `VmCowPages::TakePagesLocked()` (`zircon/kernel/vm/vm_cow_pages.cc`).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 3 touched C++ files, `scripts/format_gn.py` on both touched `BUILD.gn` files, `clang-tidy` on `vm_cow_pages.cpp` and `cow_take_pages_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=VmoSnapshot.*"`: `ok, 1 ran, 1 passed, 0 skipped`.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 1.7s)`
  - `dbg PASS (5.7s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.7s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.7s)`
- `cowtakepages.bench csv samples=25` (full report in `docs/perf/261129/cow-take-pages-unmap.md`):
  - `take-64-1map`: 1659 us -> 1593 us (1.04x, -4.0%, within noise)
  - `take-64-4maps`: 1790 us -> 1575 us (1.14x faster, -12.0%)
  - `take-64-8maps`: 2007 us -> 1610 us (1.25x faster, -19.8%)

**Deliberately not done**
Did not remove the upfront frame zeroing inside `cow_page()`'s `alloc_pages()` call (`docs/repairs/260930/mm.md`), keeping this change focused strictly on eliminating redundant unmap walks.

**How it was found**
Repair item 1 in `docs/repairs/261129/mm.md` from the VMO & COW review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is no concurrent page fault able to re-establish a mapping of `[offset, offset + len)` between `take_pages_locked()`'s upfront `RangeOp::Unmap` and `cow_page()`?
2. Why does `take-64-8maps` show a larger relative speedup (-19.8%) than `take-64-1map` (-4.0%)?
3. Why is passing an explicit `enum class CowUnmap` preferable to a `bool` or silently skipping unmap whenever `request == nullptr`?

## Add sparse zero intervals to `VmPageList` and batch zero gaps in `supply_pages_locked()` (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — add `VmPageOrMarker::Kind::ZeroIntervalStart` and `Kind::ZeroIntervalEnd` within the existing 3-bit tag, `is_zero()`, `clear_zero()`, `num_zero_intervals()`, `is_zero(index)`, `zero_interval_end_of(start)`, interval-aware `lookup()` / `has_content_in()` / `insert()`, `insert_zero_range()` with neighbor coalescing, `replace_zero_with_page()` and `clear_zero_range()` with `ChunkBatch` OOM rollback, and interval-count accounting in `remove_in_range()` / `remove_all()` / `take_all_from()` / `drain()`
- `kernel/mm/vm_cow_pages.cpp` — switch `supply_pages_locked()` from per-page `pop()` to `VmPageSpliceList::consume(on_entry, on_gap)` using `insert_zero_range()`, update `find_content()` to check `slot->is_zero()`, update `Cursor::require_owned_page()` to call `replace_zero_with_page()` with OOM cleanup, and migrate zero intervals in `merge_into_only_child_locked()`
- `kernel/mm/tests/vm_page_list_smoke.cpp` — add `test_sparse_zero_intervals()` covering 4096-page O(1)-chunk insertion, lookup/content queries, chained coalescing, start/end/interior page splits, `clear_zero_range()` around real pages, and deterministic `CountingResource` OOM rollback
- `benches/kernel/mm/vm_page_list_bench.cpp` — add host microbenchmark measuring 4096-page zero-range insertion (time, allocations, live bytes), zero-range lookups, interior splits, and non-interval real-page lookups
- `benches/kernel/mm/BUILD.gn` — register `vm-page-list-bench` host executable
- `benches/BUILD.gn` — wire `vm-page-list-bench` into `//benches:benches`
- `docs/perf/261129/vm-page-list-intervals.md` — performance report with baseline and stage-1 CSV samples
- `docs/perf/261129/vm-page-list-intervals/baseline.csv` — baseline host samples (30 rounds)
- `docs/perf/261129/vm-page-list-intervals/stage-1.csv` — stage-1 host samples (30 rounds)

**Symptom**
Recording an $N$-page contiguous zero range (such as a sparse file gap in `VmCowPages::supply_pages_locked()`) inserted $N$ separate `ZeroMarker` entries across $\lceil N / 16 \rceil$ heap chunks and B-tree leaves (51.2 KiB and 292 heap allocations for a 16 MiB range), and `supply_pages_locked()` looped page-by-page through `VmPageSpliceList::pop()`.

**Cause**
`VmPageOrMarker` only had `Page` and single-page `ZeroMarker` kinds, and `VmPageList` had no range-level zero representation or splitting primitives.

**Change**
Added `ZeroIntervalStart` and `ZeroIntervalEnd` endpoints to `VmPageOrMarker::Kind` so any contiguous multi-page zero range `[start, end]` stores only its two endpoints with zero interior chunks, backed by a `ChunkBatch` RAII rollback guard for atomic OOM-safe interval insertion, splitting, and clearing, and switched `VmCowPages::supply_pages_locked()` to `VmPageSpliceList::consume(on_entry, on_gap)`:

```cpp
// kernel/mm/include/ours/mm/vm_page_list.hpp
enum class Kind : usize {
    Page = 0,
    ZeroMarker = 1,
    ZeroIntervalStart = 2,
    ZeroIntervalEnd = 3,
};
```

**Reference**
Zircon `VmPageOrMarker::Type::Interval` (`IntervalZeroStart` / `IntervalZeroEnd`) and `VmPageList` sparse intervals (`zircon/kernel/vm/include/vm/vm_page_list.h`).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 4 touched C++ files, `scripts/format_gn.py` on both touched `BUILD.gn` files, `clang-tidy` on `vm_cow_pages.cpp`, `vm_page_list_smoke.cpp`, and `vm_page_list_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `out/mm-oop-review/host/obj/kernel/mm/tests/vm-page-list-smoke`: `ok` (all 48 checks passed, including OOM rollback and chained coalescing).
- `python3 scripts/kshell_run.py --out out/mm-oop-review`: `PageSource.*`, `Pager.*`, `VmoSnapshot.*`, `PageReclaim.*`, and `PageQueues.*` all passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 2.5s)`
  - `dbg PASS (5.7s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.9s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.7s)`
- `vm-page-list-bench csv rounds=30` (full report in `docs/perf/261129/vm-page-list-intervals.md`):
  - `zero-range-4096`: 64,271 ns -> 145.5 ns (441.73x faster, -99.8%), 292 -> 3 allocs (-99.0%), 51,200 -> 768 bytes (66.67x smaller, -98.5%)
  - `lookup-in-zero-4096`: 17.3 ns -> 7.79 ns (2.21x faster, -54.8%)
  - `split-zero-4096`: 16.0 ns -> 207.0 ns (lazy chunk allocation on split), 51,200 -> 26,368 live bytes (-48.5%)
  - `lookup-pages-1024`: 12.1 ns -> 15.9 ns (+3.8 ns on 50%-miss empty-slot guard)

**Deliberately not done**
Did not yet expose a user-facing `VmObjectPaged::zero_range()` / `decommit()` API; `VmPageList::insert_zero_range()` and `clear_zero_range()` are ready when those operations are added.

**How it was found**
First-principles analysis of `VmPageList` metadata density and the earlier `VmPageSpliceList::consume()` gap-iteration preparation.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does the strict pairing invariant (every `ZeroIntervalStart` is immediately followed by its matching `ZeroIntervalEnd` with no entries in between) allow `lookup(index)` to detect an interior zero using only `find_prev_occupied(index)` without scanning ahead?
2. Why does `VmPageList::lookup()` return the interval's `ZeroIntervalStart` pointer directly for an interior index instead of allocating or holding a global static sentinel object?
3. Why did `Cursor::require_owned_page()` previously assume replacing a zero marker with a page could never fail, and why must it now free the newly allocated frame if `replace_zero_with_page()` returns `Status::OutOfMem`?

## Upgrade `VmAspace` lock to writer-fair `sync::RwLock` for concurrent page faults (2026-11-29)

**Files**
- `kernel/include/ours/lockdep.hpp` — add `ours::SharedGuard<LockType>` with `TA_SCOPED_CAPABILITY`, `TA_ACQUIRE_SHARED`, `TA_RELEASE`, and lockdep class tracking shared with exclusive `Guard<LockType>`
- `kernel/include/ours/sync/types.hpp` — forward-declare `sync::RwLock`
- `kernel/include/ours/sync/rwlock.hpp` — define sleepable, writer-fair `sync::RwLock` with exclusive (`acquire`/`release`/`assert_held`) and shared (`acquire_shared`/`release_shared`/`assert_held_shared`) capabilities
- `kernel/kernel/sync/rwlock.cpp` — implement single-word atomic reader/writer fast paths, writer-fair slow-path parking (`WRITER_WAITING`, `HAS_WAITERS`) on separate reader/writer `task::WaitQueue`s under `m_slow_lock`, and `Scheduler::unpark_thread()` wakeup outside locks
- `kernel/mm/include/ours/mm/vm_aspace.hpp` — replace `sync::Mutex m_lock` with `sync::RwLock m_lock`, return `sync::RwLock &` from `get_lock()`, and remove the mutable `m_last_fault` cache
- `kernel/mm/include/ours/mm/vm_area_or_mapping.hpp` — return `sync::RwLock &` from `get_lock()`
- `kernel/mm/include/ours/mm/vm_area.hpp` — annotate `find_mapping_locked()` with `TA_REQUIRES_SHARED(get_lock())`
- `kernel/mm/include/ours/mm/vm_mapping.hpp` — annotate `page_fault()`, `vmo_locked()`, `for_each_protection_range_locked()`, `widen_present_locked()`, `remap_locked()`, and `map_block_locked()` with `TA_REQUIRES_SHARED(get_lock())`
- `kernel/mm/vm_aspace.cpp` — acquire `SharedGuard` in `page_fault_internal()`, `find_mapping()`, `for_each_node()`, `harvest_accessed()`, `root_vma()`, and `vdso()`, removing `m_last_fault` and its counters
- `kernel/mm/vm_area.cpp` — acquire `SharedGuard` in `VmArea::dump()`
- `kernel/mm/vm_mapping.cpp` — acquire `SharedGuard` in `VmMapping::vmo()`, re-query `arch_aspace.query()` under `paged->lock()` inside `page_fault()` to handle concurrent same-VA faults cleanly, and tolerate racing `AlreadyExists` in physical `widen_present_locked()`
- `kernel/object/process_dispatcher.cpp` — switch `mapping.get_lock().assert_held()` to `assert_held_shared()` inside the `for_each_node()` map-info visitor
- `kernel/tests/rwlock_stress.cpp` — add `RwLockStress.ReadersWritersAndConcurrentFaults` verifying 4-thread `sync::RwLock` exclusion/liveness and concurrent same-VA page faults racing `protect()` toggles
- `kernel/tests/BUILD.gn` — register `rwlock_stress` kernel test
- `benches/kernel/mm/aspace_fault_bench.cpp` — add `aspacefault.bench` measuring `single-fault-64`, `smp-fault-disjoint-vmos`, and `smp-find-mapping`
- `benches/kernel/mm/BUILD.gn` — register `aspace-fault-bench` kernel source_set
- `benches/kernel/BUILD.gn` — link `mm:aspace-fault-bench` into `//benches/kernel:commands`
- `docs/perf/261129/vm-aspace-rwlock.md` — performance report with baseline and stage-1 CSV samples
- `docs/perf/261129/vm-aspace-rwlock/baseline.csv` — baseline QEMU SMP samples (25 rounds)
- `docs/perf/261129/vm-aspace-rwlock/stage-1.csv` — stage-1 QEMU SMP samples (25 rounds)

**Symptom**
`VmAspace::m_lock` was an exclusive `sync::Mutex`, so concurrent page faults on disjoint VMOs in the same address space serialized completely (`smp-fault-disjoint-vmos` took 66,949 ns/fault vs 10,687 ns/fault single-threaded, 6.3x slower) and `harvest_accessed()` stalled all faults during aging. In addition, `page_fault_internal()` wrote to a shared mutable `m_last_fault` `Arc` on every cache miss.

**Cause**
`sync::RwLock` was an unimplemented stub (`kernel/kernel/sync/rwlock.cpp` had an empty body), `lockdep` lacked a `SharedGuard`, and `VmAspace` used exclusive locking for both read-only walks/faults and mutating VMA operations.

**Change**
Implemented a writer-fair sleepable `sync::RwLock` and `ours::SharedGuard`, switched `VmAspace::m_lock` to `sync::RwLock` with shared locking on page faults, lookups, tree dumps, and accessed-bit harvests, removed the mutable `m_last_fault` cache in favor of read-only VMA tree walks, and added a post-`paged->lock()` page-table re-query in `VmMapping::page_fault()` so two CPUs faulting the same VA concurrently resolve cleanly without spurious `AlreadyExists`:

```cpp
// kernel/mm/vm_aspace.cpp
SharedGuard guard{get_lock()};
if (!!(m_flags & Flags::Destroyed)) {
    return Status::NotFound;
}
m_root_vma->get_lock().assert_held_shared();
auto *const mapping = m_root_vma->find_mapping_locked(vmf.va);
```

**Reference**
Zircon `VmAspace::lock_` (`CriticalMutex` / shared-fault concurrency) and Linux `mmap_lock` (`mmap_read_lock()` / `mmap_write_lock()` in `include/linux/mmap_lock.h`).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 14 new/updated C++ files, `scripts/format_gn.py` on all 3 touched `BUILD.gn` files, `clang-tidy` on all 7 modified/added translation units, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=RwLockStress.*" "ktest sel=LargePage.*"`: both passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 23.8s)`
  - `dbg PASS (5.7s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.8s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.7s)`
- `aspacefault.bench csv samples=25` (full report in `docs/perf/261129/vm-aspace-rwlock.md`):
  - `single-fault-64`: 10,687 ns -> 10,968 ns (0.97x, +2.6%, within noise)
  - `smp-fault-disjoint-vmos`: 66,949 ns -> 25,363 ns (2.64x faster, -62.1%)
  - `smp-find-mapping`: 560.0 ns -> 272.0 ns (2.06x faster, -51.4%)

**Deliberately not done**
Did not add per-VMA locks or RCU-based lockless page faults; `VmAspace` `sync::RwLock` already eliminates address-space serialization across concurrent faults while keeping the lock-order hierarchy simple (`VmAspace::m_lock` -> `VmObject::lock()` -> `PageTable::m_lock`).

**How it was found**
First-principles concurrency analysis of `VmAspace::m_lock` during the `kernel/mm/` architecture review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did `VmAspace::m_last_fault` have to be removed (rather than updated under `SharedGuard`) when `page_fault_internal()` switched to a shared lock?
2. Why does `VmMapping::page_fault()` re-query `arch_aspace.query(va, ...)` after acquiring `paged->lock()` when `VmAspace::m_lock` is held shared?
3. Why does `sync::RwLock::release_wake_slowpath()` clear `WRITER_WAITING` when waking the last queued writer while leaving `HAS_WAITERS` set if readers are still queued?
