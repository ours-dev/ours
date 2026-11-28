# mm changes

## Fix naming drift, typos, and clang-tidy/clang-format baseline across `kernel/mm` (2026-11-28)

**Files**
- `kernel/mm/include/ours/mm/priv/sparse_memmap.hpp` — rename `Type::Interminal` -> `NonTerminal`, `mark_interminal()` -> `mark_non_terminal()`, `is_termianl()` -> `is_terminal()`, and add `[[nodiscard]]` on const queries
- `kernel/mm/sparse_memmap.cpp` — update renamed `MemSection` calls and stop forwarding `f` inside `descend()`'s loop (`bugprone-use-after-move`)
- `kernel/mm/include/ours/mm/object_cache.hpp` — rename `MemCache::Option` -> `Options` (`m_option` -> `m_options`) and add `override` to `~MemCache()`
- `kernel/mm/object_cache.cpp` — update `MemCache::Options` signatures and calls
- `kernel/lib/heap/src/kmalloc.cpp` — update `MemCache::Options::CacheAlign` call site
- `kernel/mm/include/ours/mm/vm_object.hpp` — rename `SupplyOption` -> `SupplyOptions`, change `committed_pages()` byte offsets from `u64` to `usize`, and add `override` to `~VmObject()`
- `kernel/mm/include/ours/mm/vm_object_paged.hpp` — update `SupplyOptions` and change `create_slice()`, `create_clone()`, and `committed_pages()` byte offsets to `usize`
- `kernel/mm/vm_object_paged.cpp` — match updated signatures and fix copy-paste panic message (`"VmArea"` -> `"VmObjectPaged"`)
- `kernel/mm/include/ours/mm/vm_area.hpp` — change `map_vmo()` `vmo_ofs` from `u64` to `usize` and drop redundant `virtual` on `destroy() override`
- `kernel/mm/vm_area.cpp` — match `map_vmo()` `usize` offset and format two pre-existing hunks
- `kernel/mm/include/ours/mm/vm_area_or_mapping.hpp` — add `override` to `~VmAreaOrMapping()`
- `kernel/mm/include/ours/mm/vm_mapping.hpp` — add `override` to `~VmMapping()` and drop redundant `virtual` on `destroy() override`
- `kernel/mm/include/ours/mm/vm_aspace.hpp` — rename `AlsrConfig`/`m_alsr_config` -> `AslrConfig`/`m_aslr_config` and add `override` to `~VmAspace()`
- `kernel/mm/vm_aspace.cpp` — fix `"Entrollment"` typo
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — add `override` to `~VmCowPages()` and `[[nodiscard]]` to `writable_here()`
- `kernel/mm/vm_cow_pages.cpp` — update `MultiPageRequest` calls to `anonymous()`/`read()`
- `kernel/mm/include/ours/mm/page_request.hpp` — rename `get_anonymous()`/`get_read()` -> `anonymous()`/`read()`
- `kernel/mm/include/ours/mm/pm_zone.hpp` — rename `FramePcpuCache::lists_` -> `m_lists`
- `kernel/mm/include/ours/mm/alloc_state.hpp` — add `[[nodiscard]]` to `is_enabled()` and `policy_turn()`
- `kernel/mm/include/ours/mm/stack.hpp` — add `[[nodiscard]]` to `top()` and `base()`
- `kernel/mm/stack.cpp` — fix `"Allcoated"` log typo
- `kernel/mm/init_pmm.cpp` — fix `"None-{}"` log typo to `"Node-{}"`
- `kernel/mm/pm_node.cpp` — fix `"None-{}"` log typo to `"Node-{}"`
- `kernel/mm/init_vmm.cpp` — rename `entrol_preset_vma` -> `enroll_preset_vma` and fix formatting
- `kernel/mm/vmm.cpp` — pass `nullptr` instead of `0` to `ArchVmAspace::query()`
- `kernel/mm/early_mem.cpp` — fix two pre-existing `clang-format` hunks
- `kernel/mm/include/ours/mm/pmm.hpp` — remove stray blank line flagged by `clang-format`
- `kernel/tests/pager_test.cpp` — update `VmObject::SupplyOptions::Default` call site
- `kernel/tests/page_source_test.cpp` — update `VmObject::SupplyOptions::Default` call sites
- `kernel/tests/page_queues_test.cpp` — update `VmObject::SupplyOptions::Default` call site
- `kernel/tests/page_reclaim_test.cpp` — update `VmObject::SupplyOptions::Default` call site

**Symptom**
Running `clang-tidy` across `kernel/mm/` reported 30 unique diagnostics, including a live `bugprone-use-after-move` in `SparseMemMap::descend()` (`kernel/mm/sparse_memmap.cpp:188`), a private-member naming violation (`lists_` in `pm_zone.hpp:30`), 7 `modernize-use-override` warnings, 1 `modernize-use-nullptr` warning, and 20 `modernize-use-nodiscard` warnings. Four files in `kernel/mm/` also failed `clang-format --dry-run -Werror`, and multiple identifiers (`entrol_preset_vma`, `is_termianl`, `Interminal`, `AlsrConfig`, `SupplyOption`, `MemCache::Option`, `get_anonymous`/`get_read`) and `u64` VMO byte offsets drifted from `modern-cpp-development` and `kernel-design/references/mm.md`.

**Cause**
In `SparseMemMap::descend()`, `ustl::function::invoke(ustl::forward<F>(f), level, begin)` sits inside a nested loop that invokes `f` once per section span; if a caller ever passes a move-only or rvalue functor, the first iteration moves from `f` and subsequent iterations invoke a moved-from object. The remaining defects were accumulated naming/style drift: misspelled symbols and log messages, singular `*Option` bitmask enums (violating the `*Options` rule), `get_` accessor prefixes, `u64` byte offsets left behind after `mm.md` standardized VMO offsets on `usize`, and missing `override`/`[[nodiscard]]`/`nullptr` annotations. Clearing this baseline first ensures all subsequent OOP and correctness fixes land on clean names and zero static-analysis noise.

**Change**
In `kernel/mm/sparse_memmap.cpp:188`:

```cpp
// Before:
auto status = ustl::function::invoke(ustl::forward<F>(f), level, begin);

// After:
auto status = ustl::function::invoke(f, level, begin);
```

Renamed `MemCache::Option` to `MemCache::Options`, `VmObject::SupplyOption` to `VmObject::SupplyOptions`, `MultiPageRequest::get_anonymous()`/`get_read()` to `anonymous()`/`read()`, `MemSection::Type::Interminal`/`mark_interminal()`/`is_termianl()` to `NonTerminal`/`mark_non_terminal()`/`is_terminal()`, `FramePcpuCache::lists_` to `m_lists`, `VmAspace::AlsrConfig`/`m_alsr_config` to `AslrConfig`/`m_aslr_config`, and `entrol_preset_vma` to `enroll_preset_vma`. Unified byte offsets in `VmArea::map_vmo()`, `VmObject::committed_pages()`, `VmObjectPaged::create_slice()`, and `VmObjectPaged::create_clone()` to `usize`, replaced `0` with `nullptr` in `vmm.cpp:36`, added missing `override`/`[[nodiscard]]` annotations, fixed log typos, and formatted the four non-clean files.

**Reference**
None, this project's own naming and style conventions (`.agents/skills/language/modern-cpp-development/SKILL.md`, `.agents/skills/kernel-design/references/mm.md`, `.clang-tidy`, `.clang-format`).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 89 `kernel/mm/` files plus all 5 external touched files: 94/94 clean.
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review` across all 32 built `kernel/mm/*.cpp` files plus all 5 external touched files: 0 diagnostics (down from 30).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 1.4s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.8s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.7s)`

**Deliberately not done**
No behavior, concurrency, or OOP structural refactors were mixed into this step (including the `SparseMemMap::INDEX_BITS` bug and `VmAreaOrMapping::Builder` removal). Keeping naming and tooling hygiene in its own commit keeps the diff mechanical and lets every later fix build on the corrected names and a zero-warning `clang-tidy` baseline.

**How it was found**
Full-module review of `kernel/mm/` (`.agents/tasks/mm-oop-review/REVIEW.md`) using `clang-format --dry-run -Werror` and `clang-tidy -p out/ktest-oop` across `kernel/mm/*.cpp`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is `std::forward<F>(f)` inside a loop a bug even when current callers pass an lvalue lambda?
2. Why does the repo require naming and static-analysis baseline fixes to land before structural OOP refactors and concurrency fixes?
3. Why does `VmObject` type byte offsets as `usize` rather than `VirtAddr` or `u64`?
