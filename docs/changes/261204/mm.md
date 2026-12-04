# mm changes

## Walk existing ancestor pages instead of every window offset in `VmCowPages` clone and teardown (2026-12-04)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — declare `is_shadowed_below_locked(u64 leaf_offset, VmCowPages const *ancestor)`
- `kernel/mm/vm_cow_pages.cpp` — implement `is_shadowed_below_locked()` with `m_pages.is_empty()` short-circuit, rewrite `release_viewed_pages_locked()` to walk hidden ancestor `VmPageList` ranges top-down via `remove_in_range()` (stack-bounded with zero heap allocation), and rewrite `create_clone_locked()`'s share-count pass to walk hidden ancestor `VmPageList` ranges via `for_each_in_range()`
- `benches/kernel/mm/cow_clone_bench.cpp` — add `cowclone.bench` measuring `sparse-16m-clone`, `sparse-16m-destroy`, `sparse-64m-destroy`, and `dense-256-destroy`
- `benches/kernel/mm/BUILD.gn` — register `cow-clone-bench` kernel source_set
- `benches/kernel/BUILD.gn` — link `mm:cow-clone-bench` into `//benches/kernel:commands`
- `docs/perf/261204/cow-sparse-walk.md` — performance report with baseline and stage-1 CSV samples in `docs/perf/261204/cow-sparse-walk/`
- `docs/repairs/260930/mm.md` — delete resolved repair item 1 (last remaining item in the file)

**Symptom**
Creating or destroying a clone leaf over a large sparse window held the shared `HierarchyState` mutex for milliseconds (`sparse-64m-destroy`: 1,530 us for only 16 committed pages) because both `create_clone_locked()` and `release_viewed_pages_locked()` probed every 4 KiB offset in `[0, m_parent_limit)`.

**Cause**
Both functions looped page-by-page from `0` to `m_parent_limit` calling `find_content()`, doing $O(\text{window\_pages} \times \text{depth})$ B-tree lookups even when almost all offsets in the window were empty holes.

**Change**
Replaced both per-offset loops with ancestor `VmPageList` range walks that touch only pages actually stored in each hidden ancestor's visible window. In `release_viewed_pages_locked()`, ancestors are processed strictly top-down (furthest ancestor first, down to `m_parent`) using a 32-entry stack buffer with a zero-allocation top-down batch fallback for deeper chains, so freeing a last-viewer page from a nearer hidden ancestor never unshadows a page in a higher ancestor before the higher ancestor is inspected:

```cpp
// kernel/mm/vm_cow_pages.cpp
window.node->m_pages.remove_in_range(
    first, last, [&](PgOff const idx, VmPageOrMarker &slot) {
        if (!slot.is_page()) {
            return;
        }
        auto const leaf_offset = (static_cast<u64>(idx) << PAGE_SHIFT) - window.start;
        if (is_shadowed_below_locked(leaf_offset, window.node)) {
            return;
        }
        auto *const page = slot.page();
        auto &vmm = page->as<page::VmmBody>();
        if (vmm.share_count > 0) {
            vmm.drop_share();
            return;
        }
        auto *const taken = slot.release_page();
        DEBUG_ASSERT(taken == page, "the page left a slot other than the one it was found in");
        free_page(taken);
    });
```

**Reference**
Zircon `VmCowPages::ReleaseOwnedPagesRangeLocked()` (`zircon/kernel/vm/vm_cow_pages.cc`), which iterates each ancestor's `VmPageList` within the visible window rather than stepping through every page offset.

**Verification**
- `scripts/format_cpp.py --check` on all 3 touched C++ files, `scripts/format_gn.py` on both touched `BUILD.gn` files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on `vm_cow_pages.cpp` and `cow_clone_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=VmoSnapshot.*" "ktest sel=LargePage.*" "ktest sel=PageReclaim.*"`: all passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 0.2s)`
  - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.8s)`
- `cowclone.bench csv samples=25` (full report in `docs/perf/261204/cow-sparse-walk.md`):
  - `sparse-16m-clone`: 456.0 us -> 11.0 us (41.45x faster, -97.6%)
  - `sparse-16m-destroy`: 427.0 us -> 13.0 us (32.85x faster, -97.0%)
  - `sparse-64m-destroy`: 1530 us -> 12.0 us (127.50x faster, -99.2%)
  - `dense-256-destroy`: 37.0 us -> 35.0 us (1.06x, -5.4%)

**Deliberately not done**
Did not maintain an interval tree of shadowed sub-ranges across intermediate ancestors; `is_shadowed_below_locked()` short-circuits on `node->m_pages.is_empty()` in O(1) and only runs for pages that actually exist in a hidden ancestor's window, keeping the code small and allocation-free.

**How it was found**
Repair item 1 in `docs/repairs/260930/mm.md` (`release_viewed_pages_locked()`) and matching per-offset loop in `create_clone_locked()`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must `release_viewed_pages_locked()` visit hidden ancestors strictly top-down (furthest ancestor first) instead of bottom-up?
2. Why does `release_viewed_pages_locked()` use `VmPageList::remove_in_range()` instead of `for_each_in_range()` plus `stop_viewing_locked()`?
3. Why does `is_shadowed_below_locked()` stop at `node == ancestor` instead of calling `find_content()` all the way to the root?
