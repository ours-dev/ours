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
