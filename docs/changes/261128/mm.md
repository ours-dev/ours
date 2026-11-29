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

## Keep bootstrap slab caches and `EarlyMem::BOOTMEM` out of reclaimed `.init*` sections (2026-11-28)

**Files**
- `kernel/mm/object_cache.cpp` — remove `INIT_DATA` from `BOOTSTRAP_SELF_CACHE` and `BOOTSTRAP_NODE_CACHE`
- `kernel/mm/include/ours/mm/early_mem.hpp` — convert `EarlyMem` into a non-constructible `class final`, encapsulate `BOOTMEM` privately in `.bss` (removing `INIT_DATA`), and add `EarlyMem::attach()`
- `kernel/mm/early_mem.cpp` — remove `INIT_CODE` from `free_frames_phys_range()` and clear `BOOTMEM = nullptr` in `reclaim_init_area()` before freeing `.init*`
- `kernel/mm/init_pmm.cpp` — attach bootmem through `EarlyMem::attach(bootmem)` instead of writing a public global pointer

**Symptom**
Latent live use-after-free after boot finishes (`EarlyMem::reclaim_init_area()` in `kernel/top/main.cpp:62`). Any post-boot `MemCache::create()`, `~MemCache()`, `GLOBAL_CACHES` walk, or late `EarlyMem` query reads or writes `.init.data` frames that have already been unwired and handed back to the buddy allocator, and an out-of-line emission of `free_frames_phys_range()` would execute out of `.init.text` while freeing it.

**Cause**
`EarlyMem::reclaim_init_area()` returns `[KERNEL_INIT_START, KERNEL_INIT_END)` (both `.init.text` and `.init.data`) to the buddy allocator once boot completes. Three objects with post-boot lifetimes had been placed in those sections: (1) `BOOTSTRAP_SELF_CACHE` and `BOOTSTRAP_NODE_CACHE` are pointed to permanently by `SELF_CACHE`/`NODE_CACHE` and remain linked on `GLOBAL_CACHES`; (2) `EarlyMem::BOOTMEM` lived in `.init.data` and was never cleared before reclaim, so every `BOOTMEM == nullptr` guard read reused RAM instead of `nullptr`; and (3) `free_frames_phys_range()` was marked `INIT_CODE` despite being called by non-`INIT_CODE` `EarlyMem::reclaim_init_area()`. Meanwhile `EarlyMem` exposed `BOOTMEM` as a public mutable field of a `struct`, letting callers bypass lifecycle invariants.

**Change**
Removed `INIT_DATA` from `BOOTSTRAP_SELF_CACHE`, `BOOTSTRAP_NODE_CACHE`, and `EarlyMem::BOOTMEM`, and removed `INIT_CODE` from `free_frames_phys_range()`. Encapsulated `EarlyMem::BOOTMEM` as a private member with `EarlyMem::attach()` and cleared it in `reclaim_init_area()` right before freeing `.init*` (not in `do_handoff()`, because `platform/mmio.cpp`'s `KernelRamSnapshot` hook still reads `EarlyMem::visit_usable()` at `InitLevel::Vmm`):

```cpp
// kernel/mm/early_mem.cpp (EarlyMem::reclaim_init_area)
BOOTMEM = nullptr;
free_frames_phys_range(start, end);
```

Rejected clearing `BOOTMEM` in `EarlyMem::do_handoff()` because `kernel/platform/mmio.cpp:87` snapshots usable RAM from `EarlyMem` at `InitLevel::Vmm` before `reclaim_init_area()` runs; `retire_bootmem()` already prevents late allocations in that window while keeping `visit_usable()` working.

**Reference**
Linux `free_initmem()` (`mm/init.c`) and `__initdata` section rules: any data still reachable from live lists or global pointers after `free_initmem()` must live in normal `.bss`/`.data`, never `.init.data`.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` and `clang-tidy -p out/mm-oop-review` on all four touched files: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 27.5s)`
  - `dbg PASS (6.1s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.9s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.7s)`

**Deliberately not done**
Did not replace the pre-existing ternary operators in `early_mem.hpp` or remove `EarlyMem::deallocate()` in this commit; keeping this change focused on the `.init*` UAF and `BOOTMEM` encapsulation keeps the bug fix isolated and easy to revert or bisect.

**How it was found**
Audit of `.init*` lifetime boundaries during the `kernel/mm` review (`.agents/tasks/mm-oop-review/REVIEW.md`, H1 and M6), cross-checking `EarlyMem::reclaim_init_area()` against all `INIT_DATA` / `INIT_CODE` symbols in `kernel/mm/`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why could `EarlyMem::BOOTMEM` not be cleared in `EarlyMem::do_handoff()` even though all free memory has already been handed to the buddy allocator?
2. Why was `EarlyMem::BOOTMEM == nullptr` still unsafe after boot even if `reclaim_init_area()` cleared `BOOTMEM` while `BOOTMEM` itself remained in `INIT_DATA`?
3. Why does `FORCE_INLINE` not make calling an `INIT_CODE` helper from `EarlyMem::reclaim_init_area()` safe?

## Fix `Stack` teardown leak, boot-stack bounds, and permission ceiling (2026-11-28)

**Files**
- `kernel/mm/include/ours/mm/stack.hpp` — mark `Stack` `final`, declare out-of-line `~Stack()`, mark `init()` `[[nodiscard]]`, mark `init_first()` `INIT_CODE`, and add `size()`
- `kernel/mm/stack.cpp` — destroy `m_stack` from `VmAspace::kernel_aspace()->root_vma()` in `~Stack()`, derive boot stack bounds directly from `KERNEL_STACK`/`KERNEL_STACK_END`, tighten `init()` ceiling to `VmaFlags::Read | VmaFlags::Write`, and add double-init assertions
- `kernel/arch/x86/kernel/start.S` — remove unused `KERNEL_STACK_BOTTOM` extern and write

**Symptom**
Every exited kernel/user thread permanently leaked its 4-page `VmoFlags::Pinned` kernel stack mapping, page tables, kernel VA range, and backing frames. Separately, the boot thread's `Stack::init_first()` produced an empty range `[KERNEL_STACK_END, KERNEL_STACK_END)`, breaking stack-bounds checks in `faults.cpp`, `sampler`, and `lockup_detector`. Finally, kernel stacks were mapped with a `VmaFlags::PermMask` (`Exec | Share`) ceiling.

**Cause**
`Stack::init()` registers a `VmMapping` inside `VmAspace::kernel_aspace()->root_vma()->m_subvmas`, which holds its own `Arc<VmMapping>`. Because `~Stack()` was defaulted, destroying a `Stack` only dropped its own `Arc` (refcount 2 -> 1), leaving the mapping live in the kernel root VMA forever. Meanwhile, `start.S` stored `KERNEL_STACK_END` (the top) into `KERNEL_STACK_BOTTOM`, and nothing ever initialized `KERNEL_STACK_SIZE` (which stayed `0`), while both globals also lived in `INIT_DATA`.

**Change**
Implemented an idempotent `~Stack()` (idempotence is required because `Thread::destroy()` invokes `this->~Self()` before `ThreadCache::put(this)` destroys it again):

```cpp
Stack::~Stack() {
    if (m_stack) {
        auto rvma = VmAspace::kernel_aspace()->root_vma();
        DEBUG_ASSERT(rvma);
        auto _ = rvma->destroy_child(*m_stack);
        m_stack = {};
    }
    m_base = {};
    m_size = 0;
}
```

Replaced `KERNEL_STACK_BOTTOM`/`KERNEL_STACK_SIZE` with direct linker symbol references `KERNEL_STACK` and `KERNEL_STACK_END` in `Stack::init_first()`, and narrowed `Stack::init()`'s VMA ceiling from `VmaFlags::PermMask` to `VmaFlags::Read | VmaFlags::Write`.

**Reference**
Zircon `KernelStack::Teardown()` (`zircon/kernel/kernel/owned_wait_queue.cc` / `zircon/kernel/kernel/thread.cc` -> `vm_kernel_stack`): destroys the kernel stack's `VmMapping` explicitly when the thread is reaped rather than relying on dropping the caller's mapping pointer alone.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` and `clang-tidy -p out/mm-oop-review` on `stack.hpp` and `stack.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 1.4s)`
  - `dbg PASS (5.7s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.8s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.7s)`

**Deliberately not done**
Did not add unmapped guard pages below kernel stacks (separate hardening feature) and did not touch `Thread::destroy()`'s double destructor invocation (`kernel/kernel/task/thread.cpp:510-512`), which is outside `kernel/mm/`.

**How it was found**
`kernel/mm` OOP and lifetime review (`.agents/tasks/mm-oop-review/REVIEW.md`, H6), verified by cross-checking `stack.cpp`, `start.S`, `VmaSet::insert()`, and `Thread::destroy()`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did `~Stack() = default;` leak the stack VMO even though `m_stack` is an `ustl::Arc<VmMapping>`?
2. Why must `Stack::~Stack()` clear `m_stack` and stay idempotent given `Thread::destroy()` today?
3. Why was `Stack::top()` accidentally right for the boot thread even though `m_base` held `KERNEL_STACK_END` and `m_size` was `0`?

## Guard `VmMapping::m_vmo` and `VmAspace::m_root_vma` under the address-space lock (2026-11-28)

**Files**
- `kernel/mm/include/ours/mm/vm_aspace.hpp` — make `get_lock()` `const` and annotate `m_root_vma` with `TA_GUARDED(m_lock)`
- `kernel/mm/vm_aspace.cpp` — lock `m_lock` in `root_vma()` and when installing `m_root_vma` in `init()` (preserving `create_root()`'s status), and use `mapping.vmo_locked()` in `harvest_accessed()`
- `kernel/mm/include/ours/mm/vm_area_or_mapping.hpp` — make `get_lock()` `const`
- `kernel/mm/include/ours/mm/vm_mapping.hpp` — annotate `m_vmo` with `TA_GUARDED(get_lock())`, add `vmo_locked() TA_REQUIRES(get_lock())`, and pass `VmObject &` into `range_change_locked_object()`
- `kernel/mm/vm_mapping.cpp` — lock `get_lock()` in `vmo()`, define `vmo_locked()`, and assert `object.lock().assert_held()` in `range_change_locked_object()` without reading `m_vmo` unlocked
- `kernel/mm/vm_object.cpp` — pass `*this` to `mapping.range_change_locked_object()`
- `kernel/object/process_dispatcher.cpp` — call `mapping.vmo_locked()` under the aspace lock in `info_maps`, and return `Status::NotFound` if `mapping->vmo()` is empty in `read_memory()`

**Symptom**
Latent data race, use-after-free, and null-pointer dereference whenever a thread runs `ProcessDispatcher::read_memory()` (or `VmAspace::root_vma()`) concurrently with `unmap()` or `VmAspace::destroy()`.

**Cause**
The invariant is that every non-null `Arc` copied out of `VmMapping::m_vmo` or `VmAspace::m_root_vma` must see a stable pointer whose refcount cannot drop to zero mid-copy. Both `VmMapping::destroy()` (`m_vmo = {}`) and `VmAspace::destroy()` (`root = ustl::move(m_root_vma)`) mutate those `Arc`s under `m_aspace->m_lock`, yet `VmMapping::vmo()` and `VmAspace::root_vma()` copied them without taking `m_lock`. Worst interleaving: `read_memory()` finds `mapping`, drops `m_lock`, and enters `mapping->vmo()`; concurrently `destroy()` clears `m_vmo = {}` and drops the last reference to the `VmObject` right as `vmo()` loads the raw pointer before incrementing its refcount (UAF) — or clears it first so `read_memory()` immediately dereferences null in `vmo->size()`.

**Change**
Chose Option A (user decision) over making `m_vmo` immutable until `~VmMapping()`, preserving immediate VMO release on unmap so lingering `Arc<VmMapping>` handles cannot pin a program's image pages. Annotated both members `TA_GUARDED` so `-Wthread-safety` enforces lock coverage statically:

```cpp
// kernel/mm/vm_mapping.cpp
auto VmMapping::vmo() const -> ustl::Arc<VmObject> {
    Guard<sync::Mutex> guard{get_lock()};
    return m_vmo;
}

auto VmMapping::vmo_locked() const -> ustl::Arc<VmObject> {
    return m_vmo;
}
```

In `VmMapping::range_change_locked_object()`, passed `VmObject &object` from `VmObject::range_change_locked()` so the callback verifies `object.lock().assert_held()` directly without reading `m_vmo` outside `get_lock()`.

**Reference**
Zircon `VmMapping::vmo()` (`zircon/kernel/vm/vm_mapping.cc`) and `VmAspace::RootVmar()` (`zircon/kernel/vm/vm_aspace.cc`), which enforce lock protection on mapping/aspace state rather than reading mutable `fbl::RefPtr` members unlocked.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all touched `kernel/mm` files and `clang-tidy -p out/mm-oop-review` on all touched `.cpp` files: 0 diagnostics in `kernel/mm` and on changed lines.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 23.1s)`
  - `dbg PASS (5.9s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.8s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.7s)`

**Deliberately not done**
Did not defer dropping `m_vmo` outside `m_aspace->get_lock()` in `VmMapping::destroy()` (M9); keeping this commit focused on closing the data race and null dereference.

**How it was found**
Concurrency review of `kernel/mm` (`.agents/tasks/mm-oop-review/REVIEW.md`, H2), tracing `VmMapping::vmo()`'s unlocked comment against `VmMapping::destroy()`'s `m_vmo = {}` and `ProcessDispatcher::read_memory()`.

**The user's prediction**
User selected Option A (guard `m_vmo` under `get_lock()` with `vmo_locked()` for locked callers and null-checked `vmo()` for `read_memory()`).

**Three questions you should be able to answer**
1. Why is copying an `ustl::Arc<T>` concurrently with `m_vmo = {}` a use-after-free even though `Arc`'s reference count itself is atomic?
2. Why did `VmMapping::range_change_locked_object()` not need `get_lock()` to assert the VMO lock once `VmObject &` was passed in?
3. What is the lifetime trade-off between Option A (`m_vmo = {}` under `get_lock()` in `destroy()`) and Option B (keeping `m_vmo` immutable until `~VmMapping()`)?

## Fix `VmCowPages` destructor race, opt-in reclaimable filing, and detach eviction (2026-11-28)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — replace opt-out `Fill::{Content,ZeroFork,Written}` with opt-in `Fill::{Anonymous,ZeroFork,Reclaimable}`, add private `insert_new_page_locked()`, annotate `file_page_locked()` with `TA_REQUIRES(m_lock)`, and document `m_parent`'s lock invariant
- `kernel/mm/vm_cow_pages.cpp` — unconditionally lock `m_lock` in `~VmCowPages()` before reading `m_parent`; pre-allocate both raw `VmCowPages` slots in `create_clone_locked()` so OOM never runs `~VmCowPages()` under `m_lock`; guard `add_share()` with `found.owner->is_hidden()`; make `Reclaimable` filing opt-in from `supply_pages_locked()` only; eagerly move `Reclaimable` pages to `Anonymous` in `detach_source_locked()` and defend in `reclaim_page()`

**Symptom**
Three correctness bugs in `VmCowPages`: (1) two sibling nodes dying concurrently could race in `~VmCowPages()` vs `merge_into_only_child_locked()`, reading a non-atomic `Arc` (`m_parent`) while the surviving sibling's `m_parent` was being overwritten under `m_lock`; (2) writing over a zero marker in a pager-backed VMO filed the freshly allocated zero page as `Reclaimable`, allowing the reclaimer to evict the writer's data and refetch the original zero content (silent data loss); (3) after `detach_source_locked()`, previously supplied pages remained on the `Reclaimable` ring and could still be evicted into unrecoverable holes whose subsequent reads fail permanently. Separately, `create_clone_locked()` incremented `share_count` on pages owned by non-hidden ancestors that never decrement it.

**Cause**
`~VmCowPages()` tested `if (m_parent)` before acquiring `m_lock` specifically as a workaround for `create_clone_locked()`'s OOM path: `create_clone_locked()` called `make_node()` twice while holding `m_lock`, so if the second allocation failed, `hidden_node`'s destructor ran under `m_lock` and relied on `m_parent == nullptr` to skip locking. Meanwhile, `file_page_locked()` used an opt-out rule (`m_page_source && Fill::Written != fill`), so every write path that passed `Fill::ZeroFork` or `Fill::Content` silently filed dirty or zero-fork pages as `Reclaimable`, and `detach_source_locked()` detached the source without moving existing pages off the reclaimable queues.

**Change**
Eliminated the root cause of `~VmCowPages()` running under `m_lock` without adding any flag field: `create_clone_locked()` now allocates both raw cache slots upfront via `VmCowPagesCache::allocate()` and returns the first via `VmCowPagesCache::deallocate()` on second OOM (running no destructor), constructing both nodes only after both slots succeed. With no destructor ever running under `m_lock`, `~VmCowPages()` locks `m_lock` unconditionally before inspecting `m_parent`:

```cpp
// kernel/mm/vm_cow_pages.cpp
ASSERT(m_lock.holder() != task::Thread::Current::get(),
       "the last reference to a VmCowPages was released with its tree's lock held");
{
    Guard guard{m_lock};
    if (m_parent) {
        m_parent->lock().assert_held();
        release_viewed_pages_locked();
        if (m_sibling_hook.is_linked()) {
            m_parent->m_children.erase(*this);
        }
        if (m_parent->is_hidden() && 1 == m_parent->m_children.size()) {
            m_parent->merge_into_only_child_locked();
        }
    }
}
```

Flipped `Fill` to opt-in (`Anonymous`, `ZeroFork`, `Reclaimable`) with `supply_pages_locked()` as the sole `Fill::Reclaimable` caller (via private `insert_new_page_locked()`), moved all `Reclaimable` pages in `m_pages` to `Anonymous` inside `detach_source_locked()` (with a matching `is_detached()` fallback to `set_anonymous()` in `reclaim_page()`), and restricted `create_clone_locked()`'s `add_share()` loop to `found.owner->is_hidden()`.

**Reference**
Zircon `VmCowPages::~VmCowPages()` (`zircon/kernel/vm/vm_cow_pages.cc`), which ensures destruction and tree-unlink invariants never race with hidden-node merging (`MergeContentWithChildLocked`), and `VmCowPages::DetachSourceLocked()` / `PageQueues`, where detached pager pages are no longer evictable because the source can no longer supply them.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `vm_cow_pages.hpp` and `vm_cow_pages.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 2.0s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.7s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.6s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review` on `VmoSnapshot.*`, `PageReclaim.*`, `PageSource.*`, `Pager.*`, `PageQueues.*`: all 5 suites passed (0 failed, 0 skipped).

**Deliberately not done**
Did not annotate `VmCowPages::m_parent` with `TA_GUARDED(m_lock)` because `find_content()` and `Cursor` walk ancestor nodes that Clang's `-Wthread-safety` cannot tie to `this->m_lock` (same constraint documented on `m_pages`).

**How it was found**
`kernel/mm` concurrency and reclaim review (`.agents/tasks/mm-oop-review/REVIEW.md`, H3 and H4), followed by stepping back from a flag workaround to remove the in-lock destructor call at its source.

**The user's prediction**
User prompted stepping back from a per-node flag to find a cleaner root-cause invariant (pre-allocating raw slots before construction in `create_clone_locked()` and making `Reclaimable` filing opt-in), then approved the resulting design.

**Three questions you should be able to answer**
1. Why does pre-allocating both raw slots with `VmCowPagesCache::allocate()` / `deallocate()` eliminate the deadlock without needing any flag on `VmCowPages`?
2. Why is `Fill::ZeroFork` safe even when a pager-backed VMO replaces its own zero marker on a write?
3. What happens if a `PageQueues` reclaimer picks a page right before `detach_source_locked()` runs and calls `reclaim_page()` right after?

## Refactor `MemCache`, `SlabBody` state machine, and `ObjectCache<T>` (2026-11-28)

**Files**
- `kernel/mm/include/ours/mm/pm_frame.hpp` — add `page::SlabState { Active, Partial, Full }` inside `page::SlabBody`'s existing 2-byte tail padding (0 extra bytes on `PageFrame`)
- `kernel/mm/include/ours/mm/object_cache.hpp` — make `MemCache` `final` with explicit `Options : u32`, replace empty `ObjectCache` scope + `Instance` + dead `AddInitHook` + ambiguous `get(Gaf, NodeId, ...)` with instantiable `template <typename T> class ObjectCache final` and explicit `get_on_node()`
- `kernel/mm/object_cache.cpp` — fold `slab.hpp` into private `MemCache::SlabHandle` using `std::memcpy` for free links; encapsulate `NodeCache` and `CpuCache` with `TA_GUARDED`; hold `LocalLock(IrqSave) -> NodeCache::m_lock` across local active-slab pops; route remote-node allocations directly to target `NodeCache`; handle `SlabState` explicitly in `return_object()` (fixing 1-object slab leaks); unlink `GLOBAL_CACHES` in `~MemCache()`; run `~Self()` in `create()` error path; implement `Options::CacheAlign`
- `kernel/mm/slab.hpp` — deleted (previously included only by `object_cache.cpp`)
- `kernel/mm/BUILD.gn` — remove `slab.hpp` from `sources`
- `kernel/mm/include/ours/mm/vm_area.hpp`, `kernel/mm/vm_area.cpp`, `kernel/mm/vm_aspace.cpp`, `kernel/mm/vm_mapping.cpp`, `kernel/mm/include/ours/mm/vm_cow_pages.hpp`, `kernel/mm/vm_cow_pages.cpp`, `kernel/mm/vm_object_paged.cpp`, `kernel/include/ours/task/thread.hpp`, `kernel/kernel/task/thread.cpp` — switch to instantiable `ObjectCache<T>` instances and narrow `friend class ObjectCache<T>`

**Symptom**
Six correctness bugs and structural OOP issues in the slab allocator: (1) allocating with a foreign `nid` locked the requested node's `NodeCache` while mutating a local-node `active` slab (and parked displaced slabs onto the wrong node's list); (2) `CpuCache::active_slab()` dropped `LocalLock(IrqSave)` before taking an object, leaving a window where an IRQ on the same CPU drained and cleared the slab while another CPU freed and destroyed it (UAF); (3) 1-object slabs (`kmalloc-4096`) transitioned directly from full to empty in `free()`, matching `if (was_full)` and leaking onto `partials` forever; (4) `~MemCache()` left `GLOBAL_CACHES` linked; (5) `MemCache::create()` freed raw storage without running `~Self()` on `init()` failure; (6) `Options::CacheAlign` was ignored, `free_slot()` cast `u8 *` to `void **` (strict-aliasing UB), and `ObjectCache::Instance::get(Gaf, NodeId, Args...)` could silently hijack integer first constructor arguments.

**Cause**
Slab lifecycle state (`Active`, `Partial`, `Full`) was inferred indirectly from `!has_object()` and `is_linked()` across three loosely coordinated layers (`CpuCache`, `NodeCache`, and free functions in `slab.hpp`), with `CpuCache::m_lock` released before `NodeCache::m_lock` was taken and `NodeCache` pointers chosen from the caller's `nid` instead of the slab's own owner. Meanwhile `ObjectCache` wrapped a static-only `Instance` template and a non-functional `AddInitHook` option that still required manual `GKTL_INIT_HOOK` macros.

**Change**
Unified slab transitions into an explicit `page::SlabState` state machine owned by `MemCache::NodeCache` under `NodeCache::m_lock`, with strict lock order `CpuCache::m_lock (LocalLock, IrqSave) -> NodeCache::m_lock (SpinLock, IrqSave)` on the local fast path:

```cpp
// kernel/mm/object_cache.cpp
auto MemCache::CpuCache::allocate_from_active() -> void * {
    Guard<sync::LocalLock, IrqSave> guard{m_lock};
    if (!m_active) {
        return nullptr;
    }
    auto exhausted = false;
    auto *const node_cache = SlabHandle::node_cache(m_active);
    auto *const object = node_cache->take_from_active(m_active, &exhausted);
    if (exhausted) {
        m_active = nullptr;
    }
    return object;
}
```

Remote-node allocations (`nid != current_node()`) bypass `CpuCache` via `NodeCache::take_object_direct()`. `NodeCache::return_object()` switches directly on `SlabState`, immediately returning empty 1-object `Full` slabs for lock-free destruction when `m_num_partials >= min_partial`. `ObjectCache<T>` is now a concrete instantiable class with `get()` and `get_on_node()`, and `slab.hpp` was folded into `MemCache::SlabHandle`.

**Reference**
Linux SLUB (`mm/slub.c`, `kmem_cache_alloc_node`, `deactivate_slab`, `calculate_alignment`) for cache-line sub-line packing (`SLAB_HWCACHE_ALIGN`), keeping remote-node allocations from displacing the local CPU slab, and protecting per-slab state transitions under the slab's owning node lock.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 10 touched `kernel/mm` files and edited lines of `thread.hpp`/`thread.cpp`, plus `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on all 6 edited MM `.cpp` files: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 23.5s)`
  - `dbg PASS (6.3s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.8s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review` on `PmNode.*` (6 passed, 15 skipped, 0 failed), `VmoSnapshot.*` (1 passed), `ThreadJoin.*` (1 passed).

**Deliberately not done**
Left `MemCache::Options::Folio`, `MemCache::alias()`, and `GLOBAL_CACHES` intact as intentional planned extension scaffolding.

**How it was found**
`kernel/mm` concurrency and OOP review (`.agents/tasks/mm-oop-review/REVIEW.md`, H5 and M3), stepping back to replace the split state inference with an explicit `SlabState` state machine and instantiable `ObjectCache<T>`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Under the lock order `LocalLock(IrqSave) -> NodeCache::m_lock`, what stops a same-CPU IRQ and a remote-CPU `free()` from destroying `CpuCache::m_active` mid-allocation?
2. Why did the old `if (was_full) ... else if (is_empty && is_linked ...)` in `MemCache::free()` leak 1-object slabs permanently, and how does switching on `SlabState` fix it?
3. Why does `ObjectCache<T>::get_on_node()` need a separate name from `get(Gaf, Args...)`?

## Replace `SparseMemMap` with a fixed 3-level radix tree and fix `MmuBody` boot lifetime (2026-11-28)

**Files**
- `kernel/mm/include/ours/mm/priv/sparse_memmap.hpp` — replace `MemSection` bitfield pointer packing, variable-level leaves, dead anonymous namespace, and `SparseMemMap::Impl` with a fixed-depth 3-level 9+9+9 radix tree (`L2Table -> L1Table -> L0Table -> PmFrame *`)
- `kernel/mm/sparse_memmap.cpp` — implement `init()`, `ensure_section()`, half-open `add_range()`, and `dump()` with proper in-place value-construction of `PmFrame` arrays on the `EarlyMem` path
- `kernel/mm/include/ours/mm/types.hpp` — remove dead `class MemSection;` forward declaration
- `kernel/mm/memmap_init.cpp` — call `frame->become<page::MmuBody>()` instead of bare `frame->stamp_role(role)` for boot page-table reservations
- `kernel/mm/init_pmm.cpp` — update comment referencing `MemMap::Impl::allocate()`

**Symptom**
Multiple latent memory-corruption and C++23 lifetime bugs in the default sparse memory model: (1) `INDEX_BITS` evaluated to `13` (0..8191) while every section table held only 512 entries (9 bits), causing an out-of-bounds read/write at physical addresses `>= 64 GiB`; (2) `MemSection::memmap()` constructed a `FrameSpan` of length `PAGE_SIZE / sizeof(FrameSpan *) = 512` instead of `FRAMES_PER_SECTION = 32768`; (3) `descend()` promoted large ranges to L1/L2 terminal leaves without alignment checks while `pfn_to_frame()`/`frame_to_pfn()` only handled L0 masks; (4) `add_range()` used `phys_to_secnum(end) + 1` on a half-open range `[start, end)`, wasting a 2 MiB `PmFrame` array on every section-aligned end; (5) heap-allocated tables ignored `PAGE_SIZE` alignment required by 58-bit pointer packing, and `MemSection::has_map()` was inverted (`== nullptr`); (6) boot-allocated `PmFrame` arrays were zeroed raw bytes without beginning C++ lifetimes for non-trivial `ListMemberHook<AutoUnlinkMode>`, and `memmap_init.cpp` stamped `Role::Mmu` without starting a `page::MmuBody` lifetime.

**Cause**
`SparseMemMap` attempted to pack state/type/level bits into a 64-bit `MemSection` bitfield and support variable-level huge leaf sections even though no external code touched `MemSection` and every lookup masked only L0 offsets (`PFN_SECTION_MASK`).

**Change**
Replaced `MemSection` and `descend()` with a fixed-depth 3-level radix tree (`ENTRIES_PER_TABLE = 512`, `INDEX_BITS = 9`, `TREE_LEVELS = 3`, covering 54-bit physical address space = 16 PiB) enforced by `static_assert`s:

```cpp
// kernel/mm/include/ours/mm/priv/sparse_memmap.hpp
auto section_frames(SecNum secnum) const -> PmFrame * {
    if (!m_root || secnum >= MAX_SECTIONS) {
        return nullptr;
    }
    auto *const l1 = m_root->entries[index_at<2>(secnum)];
    if (!l1) {
        return nullptr;
    }
    auto *const l0 = l1->entries[index_at<1>(secnum)];
    if (!l0) {
        return nullptr;
    }
    return l0->entries[index_at<0>(secnum)];
}
```

`add_range()` now handles half-open `[start, end)` via `phys_to_secnum(end - 1) + 1`, `allocate_array<T>()` placement-value-constructs each element on the `EarlyMem` path, and `stamp_reserved_frames()` initializes boot page-table descriptors through `frame->become<page::MmuBody>()`.

**Reference**
Linux `SPARSEMEM_EXTREME` (`mm/sparse.c`, `__section_nr` / `mem_section` two-level directory): fixed-depth pointer directory indexed by section number rather than variable-depth huge descriptor leaves.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 5 touched files and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `sparse_memmap.cpp`, `memmap_init.cpp`, `init_pmm.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 26.1s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 5.0s)`

**Deliberately not done**
Kept `SparseMemMap::remove_range()` declared to match `VflatMemMap` for future memory hot-remove work; did not touch `VflatMemMap`.

**How it was found**
`kernel/mm` review (`.agents/tasks/mm-oop-review/REVIEW.md`, H7 and M6), stepping back from patching `MemSection` bitfields to replace the variable-level directory with a fixed-depth radix tree.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did `INDEX_BITS = (64 - 27 + 3) / 3 = 13` silently pass on QEMU today, and at what physical address would it first index out of bounds?
2. Why does value-constructing `PmFrame` via `new (&storage[i]) PmFrame()` satisfy C++23 object-lifetime rules when `std::memset(storage, 0, ...)` does not?
3. Why was `frame->stamp_role(Role::Mmu)` unsafe without `frame->become<page::MmuBody>()`?

## Invert `FreeMemoryGate` and `MemoryReclaimer` signal ownership and fix `MemoryWatchdog::look()` (2026-11-28)

**Files**
- `kernel/mm/include/ours/mm/pmm.hpp` — replace `set_free_memory_signal(..., sync::Event *, ...)` and `set_reclaim_signal(sync::Event *)` with `WatchSignal::{Disarm, Arm}`, `set_free_memory_gate()`, `wait_for_free_memory_signal()`, `clear_free_memory_signal()`, and `wake_free_memory_watcher()`
- `kernel/mm/pmm.cpp` — move the watcher `sync::Event` (manual-reset) inside `FreeMemoryGate`, remove `RECLAIM_SIGNAL` and call `MemoryReclaimer::get().wake()` directly, and route `FreeMemoryGate::admit()`'s slow `free < level` path through `shut()` so `Refusing -> Open` transitions cannot tear
- `kernel/mm/include/ours/mm/memory_reclaimer.hpp`, `kernel/mm/memory_reclaimer.cpp` — add `MemoryReclaimer::wake()`, double-start guard `m_started`, and `final` qualifiers
- `kernel/mm/include/ours/mm/memory_watchdog.hpp`, `kernel/mm/memory_watchdog.cpp` — remove duplicate `m_signal`, delegate waiting/waking to `FreeMemoryGate`, guard `start()` against double-start, mark classes `final`, and keep `m_lock` held across non-OOM looks so `OutOfMemory` never skips `reclaim_superseding()`
- `kernel/tests/memory_pressure_test.cpp`, `kernel/tests/pm_node_test.cpp` — update tests to `set_free_memory_gate()` and remove stack-allocated `watched`/`rejected` `sync::Event` locals

**Symptom**
Three concurrency bugs across PMM pressure gating and the watchdog: (1) disarming `set_free_memory_signal(..., nullptr, ...)` or `set_reclaim_signal(nullptr)` returned without waiting for CPUs that had already exchanged the raw `sync::Event *` and were about to call `event->signal()` (UAF on stack-allocated `sync::Event watched` in `memory_pressure_test.cpp`); (2) `FreeMemoryGate::admit()` returned `Status::OutOfMem` on unsynchronized loads of `m_state` and `m_delay_level`, so a concurrent `Refusing(low) -> Open(high)` transition could falsely fail allocations on an open gate; (3) `MemoryWatchdog::look()` unconditionally dropped and re-acquired `m_lock` even when not at `OutOfMemory`, allowing memory dropping to `OutOfMemory` in that gap to declare `DelayedAllocations::Refuse` without running `reclaim_superseding()`.

**Cause**
Both `FreeMemoryGate` and `RECLAIM_SIGNAL` borrowed raw `sync::Event *` pointers from callers even though each had only one real production consumer (`MemoryWatchdog` and `MemoryReclaimer`, both immortal singletons inside `kernel/mm`). Meanwhile `admit()` split `Open` and `Refusing` handling across unlocked and locked paths, and `look()` split its OOM check into two separate `Guard{m_lock}` scopes.

**Change**
Inverted ownership so no raw `sync::Event *` ever crosses into global PMM state: `FreeMemoryGate` now owns an immortal manual-reset `sync::Event m_signal` plus `std::atomic<bool> m_armed` (manual-reset so a `MemoryWatchdog` parked on `Hold`'s mutex cannot steal an `AutoUnsignal` wakeup from `check_signal()`), and `observe_pressure()` calls `MemoryReclaimer::get().wake()` directly. In `FreeMemoryGate::admit()`, removed the unlocked `Refusing` early return so every `free < level` slow path verifies `(m_state, m_delay_level, free)` atomically under `m_watcher_lock` in `shut()`:

```cpp
// kernel/mm/pmm.cpp
auto FreeMemoryGate::admit() -> Status {
    auto const state = m_state.load(std::memory_order_acquire);
    if (state == State::Shut) {
        return Status::ShouldWait;
    }
    auto const level = m_delay_level.load(std::memory_order_relaxed);
    if (level == 0 || approx_free_frame_count() >= level) {
        return Status::Ok;
    }
    return shut();
}
```

In `MemoryWatchdog::look()`, kept a single `Guard{m_lock}` for the non-OOM path and unlocked only once when `found == MemoryPressure::OutOfMemory` needs `m_reclaimer.reclaim_superseding(frames)`.

**Reference**
Zircon `PmmNode::InitReclamation()` / `MemoryWatchdog` (`zircon/kernel/vm/pmm_node.cc`, `zircon/kernel/object/memory_watchdog.cc`): keeping pressure signaling and gate state inside PMM-owned synchronization primitives rather than passing transient stack events into global PMM state.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 6 `kernel/mm` files and edited lines of `memory_pressure_test.cpp`/`pm_node_test.cpp`, plus `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `pmm.cpp`, `memory_reclaimer.cpp`, `memory_watchdog.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 26.8s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.9s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review` on `MemoryPressure.*` (3 passed, 0 failed, including 40,000 gate-race rounds), `PageReclaim.*` (1 passed), `PmNode.*` (6 passed, 15 skipped, 0 failed).

**Deliberately not done**
Kept `MemoryReclaimer::take_node_target()` public because `kernel/tests/pm_node_test.cpp` tests `Pause` behavior through it directly.

**How it was found**
`kernel/mm` concurrency review (`.agents/tasks/mm-oop-review/REVIEW.md`, H8), followed by stepping back from an in-flight spin-drain wrapper to eliminate borrowed raw `sync::Event *` pointers altogether.

**The user's prediction**
User pushed back on adding a synchronization wrapper around borrowed `sync::Event *` pointers and asked for a cleaner replacement design; ownership inversion removed both raw pointers and the duplicate watchdog event.

**Three questions you should be able to answer**
1. Why does owning `m_signal` inside `FreeMemoryGate` eliminate the disarm UAF without adding any lock or spin-wait drain?
2. Why did `GATE.m_signal` have to be manual-reset (`Options::None`) instead of `AutoUnsignal` once `MemoryWatchdog` and `check_signal()` shared it?
3. What interleaving in `FreeMemoryGate::admit()` caused a false `Status::OutOfMem` on an open gate before routing `Refusing` through `shut()`?

## Separate `PageRequest` waiter offset from primary range and clean up `PageSource` (2026-11-28)

**Files**
- `kernel/mm/include/ours/mm/page_request.hpp` — add immutable `m_waiter_offset` and `covers_waiter_first_page()` on `PageRequest`, guard `overlaps()` against empty ranges, add transparent `u64` overload to `ByEnd`, replace `PageSource::Flags` bitmask with `State { Active, Detached, Closed }`, remove `send_request_locked()`, and mark `PageRequest`/`AnonymousPageRequest`/`MultiPageRequest` `final`
- `kernel/mm/page_request.cpp` — release `PageRequest::m_source` outside `m_lock` in `wait()`, `cancel()`, and `request_pages()`; remove `EndIsPast` and duplicate `upper_bound()` search; attribute failures via `covers_waiter_first_page()` so heir promotion never corrupts failure status; guard `on_pages_supplied()`/`on_pages_failed()` against zero-length/wrapping ranges; remove ternaries in `trim_to_request()`

**Symptom**
When a primary `PageRequest` for `[0, 8192)` was cancelled and an overlap `heir` faulting on `[4096, 8192)` was promoted, overwriting `heir.m_offset` with `0` caused `resolve_requests_locked()` to misattribute failures on `[0, 4096)` to `heir` and silently drop failures on `[4096, 8192)`. Separately, `populate_request_locked()` overwrote `request->m_source` while holding `this->m_lock` (risking a nested `~PageSource()` lock acquisition on a reused request), and `~PageRequest()` re-acquired `m_source->m_lock` even after a normally completed `wait()`.

**Cause**
`PageRequest::m_offset` was overloaded to represent both the provider-facing primary window (which changes on heir promotion) and the waiting thread's own fault page (which must stay fixed for failure attribution). `m_source` was also retained on completed requests until the next `request_pages()` call.

**Change**
Split the waiter's own fault offset (`m_waiter_offset`) from the provider-facing window (`m_offset`, `m_len`), evaluating failure attribution through `covers_waiter_first_page(offset, end)` for both primaries (including promoted heirs) and overlaps:

```cpp
// kernel/mm/page_request.cpp
if (Status::Ok != status) {
    if (request.covers_waiter_first_page(offset, end)) {
        request.m_status = status;
    }
    for (auto &waiter: request.m_overlap) {
        if (waiter.covers_waiter_first_page(offset, end)) {
            waiter.m_status = status;
        }
    }
}
```

Moved `m_source` out to a stack local in `PageRequest::wait()` and `cancel()` (plus a defensive move before `Guard{m_lock}` in `request_pages()`), replaced `PageSource::Flags` with `enum class State : u8`, and folded `send_request_locked()` into `populate_request_locked()` using a transparent `ByEnd` comparator.

**Reference**
Zircon `PageSource` / `PageRequest` (`zircon/kernel/vm/page_source.cc`): keeping the waiter's requested offset distinct from the provider-facing batch range when transferring a cancelled primary to an overlapping waiter.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `page_request.hpp` and `page_request.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 24.8s)`
  - `dbg PASS (5.9s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.7s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review` on `PageSource.*` (1/1 passed), `Pager.*` (1/1 passed), `PageReclaim.*` (1/1 passed).

**Deliberately not done**
Did not change `MultiPageRequest::wait(bool suspendable)`'s kill-interruptibility behavior for `suspendable = false`, which depends on the broader thread-kill/wait policy outside `kernel/mm`.

**How it was found**
`kernel/mm` review (`.agents/tasks/mm-oop-review/REVIEW.md`, H9), tracing `cancel_request_locked()`'s heir promotion against `resolve_requests_locked()`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did overwriting `heir.m_offset = request->m_offset` break failure attribution in `resolve_requests_locked()` for both `[0, 4096)` and `[4096, 8192)`?
2. Why is moving `m_source` to a local in `PageRequest::wait()` safe even though `complete_request_locked()` signals `m_event` under `m_lock`?
3. What extra lock acquisition did clearing `m_source` at the end of `wait()` eliminate on every completed page fault?

## Refactor VMM reservations, remove `Builder`/dual RTTI, add `ProtectionRanges::PendingUpdate`, and fix range rounding (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/types.hpp` — fix `resolve_page_range()` to expand `[base, base + size)` outward to page boundaries with overflow checks, returning `ustl::Option<PageRange>`
- `kernel/mm/include/ours/mm/protection_ranges.hpp`, `kernel/mm/protection_ranges.cpp` — replace friend-gated 3-step `prepare_update`/`apply_update`/`coalesce` protocol with RAII `ProtectionRanges::PendingUpdate`, mark `ProtectionRanges` `final`, and drop `friend class VmMapping`
- `kernel/mm/include/ours/mm/vm_area_or_mapping.hpp`, `kernel/mm/vm_area_or_mapping.cpp` — delete `VmAreaOrMapping::Builder` and `TYPE_TAG`/`rc_type_tag()`
- `kernel/mm/include/ours/mm/vm_area.hpp`, `kernel/mm/vm_area.cpp` — remove `TYPE_TAG`/`rc_type_tag()`, call `VmArea::create()` and `VmMapping::create()` directly without `Builder`/`downcast`, rewrite `VmArea::reserve()` to create a VMO-less `VmMapping::create_reserved()` and stamp permissions atomically under one lock with rollback, lock `get_lock()` in `VmArea::dump()`, and use overflow-safe `resolve_page_range()`
- `kernel/mm/include/ours/mm/vm_mapping.hpp`, `kernel/mm/vm_mapping.cpp` — remove `TYPE_TAG`/`rc_type_tag()` and dead `m_policy`, make constructor private (`friend class ObjectCache<VmMapping>`), add `create_reserved()` supporting `m_vmo == nullptr`, skip zero-permission holes in `map_paged()` and `map_physical()`, adopt `ProtectionRanges::PendingUpdate` in both `protect_locked()` and `unmap_locked()`, and use `resolve_page_range()` in `map()`, `protect()`, `unmap()`
- `kernel/mm/include/ours/mm/vm_object.hpp`, `kernel/mm/vm_object.cpp`, `kernel/mm/include/ours/mm/vm_object_paged.hpp`, `kernel/mm/vm_object_paged.cpp`, `kernel/mm/include/ours/mm/vm_object_physical.hpp` — remove redundant `CommitOptions`, dead `commit_range_pinned()`, and unused `VmObject::m_children`; make `as<Derived>(VmObject *)` null-safe; expand and validate ranges in `VmObjectPaged::commit_range()` via `resolve_page_range()`
- `kernel/mm/init_vmm.cpp`, `kernel/object/process_dispatcher.cpp` — adapt to `ustl::Option<PageRange>` and guard null `m_vmo` for reserved mappings
- `kernel/tests/bti_test.cpp`, `kernel/tests/memory_pressure_test.cpp`, `kernel/tests/page_source_test.cpp`, `kernel/tests/vmo_pin_test.cpp`, `kernel/tests/vmo_snapshot_test.cpp` — drop removed `CommitOptions::None` argument from `commit_range()` calls

**Symptom**
Multiple structural and correctness issues across the VMM layer: (1) `VmArea::reserve()` allocated a dummy 0-byte `VmObjectPaged` (`HierarchyState` + `VmCowPages` + `VmObjectPaged`) for every pre-mapped boot region, dropped `get_lock()` between `create()` and `protect()`, missed `is_active()`, and leaked the mapping if `protect()` failed; (2) `VmMapping::map_paged()` and `map_physical()` committed pages and installed zero-permission PTEs into unmapped interior holes; (3) `resolve_page_range(base, size)` (and 3 copy-pasted copies in `VmMapping`) rounded `base` down and `size` up independently, silently dropping trailing pages on unaligned cross-page spans like `[0x1800, 0x2800)` and overflowing near `usize::max()`; (4) `VmObjectPaged::commit_range()` ignored `CommitOptions::Pin` and skipped page-alignment checks, leaving unaligned cross-page commits incomplete; (5) `VmAreaOrMapping::Builder` forced a redundant upcast/downcast and dual RTTI (`TYPE_TAG` beside `is_mapping()`); (6) `ProtectionRanges` exposed a manual 3-step friend protocol that `protect_locked()` bypassed.

**Cause**
Over-indirected abstractions (`VmAreaOrMapping::Builder`, `CommitOptions`, friend-gated 3-step `ProtectionRanges`) coexisted with missing core invariants (`VmMapping` had no VMO-less reserved mode, and page-range alignment had no single overflow-safe source of truth).

**Change**
Refactored the VMM abstractions from first principles:
- Added `VmMapping::create_reserved()` (`m_vmo == nullptr`) and rewrote `VmArea::reserve()` under a single `Guard{get_lock()}` with `destroy()` rollback on `protect_locked()` failure.
- Replaced `ProtectionRanges`'s friend-only `prepare_update`/`apply_update`/`coalesce` protocol with RAII `ProtectionRanges::PendingUpdate`, used by both `unmap_locked()` and `protect_locked()`.
- Deleted `VmAreaOrMapping::Builder`, `TYPE_TAG`/`rc_type_tag()`, `VmObject::CommitOptions`, `commit_range_pinned()`, `VmObject::m_children`, and `VmMapping::m_policy`.
- Fixed `resolve_page_range()` to expand `[base, base + size)` outward without overflow and routed `VmMapping::{map, protect, unmap}`, `VmArea::{unmap, protect, reserve}`, and `VmObjectPaged::commit_range()` through it; skipped `!(mmuf & MmuFlags::PermMask)` holes in `map_paged()` and `map_physical()`.

```cpp
// kernel/mm/include/ours/mm/types.hpp
constexpr auto resolve_page_range(VirtAddr const base, usize const size)
    -> ustl::Option<PageRange> {
    if (size == 0) {
        return ustl::NONE;
    }
    auto const raw_base = std::to_underlying(base);
    if (size > ~usize{0} - raw_base) {
        return ustl::NONE;
    }
    auto const raw_end = raw_base + size;
    if (raw_end > ~usize{0} - (PAGE_SIZE - 1)) {
        return ustl::NONE;
    }
    auto const aligned_base = raw_base & ~(PAGE_SIZE - 1);
    auto const aligned_end = (raw_end + (PAGE_SIZE - 1)) & ~(PAGE_SIZE - 1);
    return ustl::some(PageRange{VirtAddr{aligned_base}, aligned_end - aligned_base});
}
```

**Reference**
Zircon `VmMapping::ProtectLocked()` / `VmAddressRegion::ReserveSpace()` (`zircon/kernel/vm/vm_mapping.cc`, `vm_address_region.cc`): keeping protection-range updates transactional under lock and avoiding dummy VMO allocation / redundant builder wrappers.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 15 touched `kernel/mm` files and edited test lines, plus `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on all 7 edited MM `.cpp` files: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 30.8s)`
  - `dbg PASS (6.4s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.2s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 5.5s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review` on all 11 VMA/VMO suites (`VmaPhys.*`, `VmaPhysical.*`, `VmaSeal.*`, `VmaUndo.*`, `VmaWx.*`, `VmAddress.*`, `VmoContiguous.*`, `VmoPin.*`, `VmoSnapshot.*`, `LargePage.*`, `Bti.*`): all 11 passed (0 failed, 0 skipped).

**Deliberately not done**
Left `VmObject::Builder` (declared in `vm_object.hpp:403` and named in `mm.md:239`) untouched pending user decision.

**How it was found**
`kernel/mm` OOP and first-principles review (`.agents/tasks/mm-oop-review/REVIEW.md`, H10, H12 range rounding, M1, M6, M8).

**The user's prediction**
User instructed refactoring from first principles rather than patching symptoms on top of broken VMM abstractions.

**Three questions you should be able to answer**
1. Why did `VmArea::reserve()` previously need a dummy 0-byte `VmObjectPaged`, and what makes `m_vmo == nullptr` safe in `VmMapping::protect_locked()` and `unmap_locked()`?
2. Why does `ProtectionRanges::PendingUpdate` make two-phase updates safer than exposing `prepare_update()` / `apply_update()` / `coalesce()` via `friend class VmMapping`?
3. Why did rounding `base` down and `size` up independently drop the trailing page for `[0x1800, 0x2800)`?

## PageQueues: drop MruRunner and LruRunner scaffolding and tighten lock invariants (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/page_queues.hpp` — delete `MruRunner`/`LruRunner`, mark `PageQueues final` and non-copyable/non-movable, rename `start_runners()` to `start_aging()`, make `m_lrugen` plain `u32 TA_GUARDED(m_lock)`, add `TA_GUARDED`/`TA_REQUIRES` across queue fields and locked helpers, drop unused `lru_queue()`, `get_lock()`, and out-of-line ctor/dtor
- `kernel/mm/page_queues.cpp` — delete `MruRunner`/`LruRunner` classes and heap allocation, run `run_aging()` directly on `PageQueues` with `std::atomic<bool> m_started` rollback on spawn/resume failure, guard null `page.get_object()` in `adopt_first_locked()`
- `kernel/tests/page_queues_test.cpp` — update `check_aging_start_failure()` to call `start_aging()` and inject `{AllocationSite::Object, AllocationSite::Frame}`

**Symptom**
Every `PmNode` embedded two `ustl::Arc<>` pointers (`m_mru_runner` and `m_lru_runner`) for private nested classes `PageQueues::MruRunner` and `PageQueues::LruRunner`, forcing an out-of-line `~PageQueues()` and `<ustl/rc.hpp>` in the header. `MruRunner` was an empty dead class never instantiated anywhere; `LruRunner` was misnamed (running the MRU aging loop), allocated on the kernel heap during boot solely to wrap a `PageQueues *` and `Thread *`, and carried an unused three-state shutdown handshake (`request_shutdown()` / `state()`). Meanwhile, `m_queues`, `m_last_age_time`, `m_aging_period`, and all `*_locked()` helpers lacked Clang thread-safety annotations, `m_lrugen` was atomic despite being accessed exclusively under `m_lock`, `lru_queue()` was dead, and `adopt_first_locked()` passed `page.get_object()` straight to `Arc::try_adopt()` without checking for null.

**Cause**
The aging thread was wrapped in reference-counted runner scaffolding copied from an earlier multi-runner skeleton, even though `PageQueues` lives inside `PmNode` for the lifetime of the kernel (identical to `MemoryWatchdog` and `MemoryReclaimer`) and only needs one aging thread.

**Change**
- Deleted `PageQueues::MruRunner`, `PageQueues::LruRunner`, `m_mru_runner`, `m_lru_runner`, `lru_queue()`, private `get_lock()`, and the out-of-line `PageQueues()` / `~PageQueues()` definitions; dropped `<ustl/rc.hpp>` and `<ours/task/types.hpp>` from `kernel/mm/include/ours/mm/page_queues.hpp` and `<heap/new.hpp>` from `kernel/mm/page_queues.cpp`.
- Marked `PageQueues final` and explicitly non-copyable / non-movable.
- Moved the aging loop directly onto `PageQueues::run_aging()` and replaced `start_runners()` with `start_aging()`, guarded by `std::atomic<bool> m_started{false}` (returning `Status::BadState` on double start and rolling back to `false` if `Thread::spawn()` or `resume()` fails so retry remains safe).
- Converted `m_lrugen` to plain `u32 TA_GUARDED(m_lock)`, annotated `m_queues`, `m_last_age_time`, `m_aging_period` with `TA_GUARDED(m_lock)` and all `*_locked()` helpers (including `mru_queue_locked()`) with `TA_REQUIRES(m_lock)`.
- Guarded `page.get_object() == nullptr` in `adopt_first_locked()` before calling `Arc<VmCowPages>::try_adopt()`.
- Updated `kernel/tests/page_queues_test.cpp::check_aging_start_failure()` to call `start_aging()` and inject `{AllocationSite::Object, AllocationSite::Frame}` (the actual allocation sites in `Thread::spawn()` now that the unnecessary heap allocation is gone).

```cpp
// kernel/mm/page_queues.cpp
auto PageQueues::start_aging(Duration const period) -> Status {
    if (m_started.exchange(true, std::memory_order_acq_rel)) {
        return Status::BadState;
    }
    {
        Guard<sync::SpinLock, IrqSave> guard{m_lock};
        m_aging_period = period;
        m_last_age_time = time::SteadyClock::now();
    }
    auto *const thread = task::Thread::spawn(
        "page-aging",
        [](void *const self) -> i32 {
            static_cast<Self *>(self)->run_aging();
            return 0;
        },
        this, task::DEFAULT_PRIORITY);
    if (thread == nullptr) {
        m_started.store(false, std::memory_order_release);
        return Status::OutOfMem;
    }
    auto _ = thread->detach();
    auto const status = thread->resume();
    if (status != Status::Ok) {
        m_started.store(false, std::memory_order_release);
    }
    return status;
}
```

**Reference**
`MemoryWatchdog::start()` and `MemoryReclaimer::start()` (`kernel/mm/memory_watchdog.cpp`, `kernel/mm/memory_reclaimer.cpp`), and Zircon `PageQueues` (`zircon/kernel/vm/page_queues.cc`): owning the aging thread directly on the immortal queue object rather than heap-allocating refcounted runner wrappers.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on `page_queues.hpp`, `page_queues.cpp`, and `page_queues_test.cpp`, plus `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/' kernel/mm/page_queues.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 25.1s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.7s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=PageQueues.*" "ktest sel=PageReclaim.*"`: both passed (1/1 each, 0 failed, 0 skipped).

**Deliberately not done**
Did not optimize `PageQueues::take_accessed()` acquiring `m_lock` 512 times per 2 MiB leaf (recorded separately as a performance item rather than changed silently during structural refactoring).

**How it was found**
`kernel/mm` OOP and first-principles review (`.agents/tasks/mm-oop-review/REVIEW.md`, M2).

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why is `m_mrugen` still `std::atomic<u32>` while `m_lrugen` can be a plain `u32 TA_GUARDED(m_lock)`?
2. Why does `start_aging()` roll `m_started` back to `false` when `Thread::spawn()` returns null?
3. Why did removing `MruRunner` and `LruRunner` allow removing the out-of-line `~PageQueues()` and `AllocationSite::Heap` from `check_aging_start_failure()`?

## CpuLocal: align to embed-first layout with max-distance guard, move growth outside Dyn::m_lock with full rollback, and fix concurrency and UB (2026-11-29)

**Files**
- `kernel/arch/x86/kernel/include/ours/arch/cpu_local.hpp` — update `HAS_RESERVED_WINDOW` documentation to reflect embed-first chunk 0 with virtual-window growth and paged fallback
- `kernel/mm/include/ours/mm/cpu_local.hpp` — fold `CPU_LOCAL` and `CPU_LOCAL_SPECIAL` from `cpu_local_defs.hpp`, drop `<tuple>`, replace `STATES` with `std::atomic<CpuMask> ONLINE_UNITS`, fix `relocate()` pointer-provenance arithmetic in integer space, privatize `PerCpu(VirtAddr, usize)` (`friend class CpuLocal`), validate size/overflow/alignment in `allocate<T>()`, simplify `Pinned<T, Option>` with an explicit two-member `Pair` struct for `IrqSaveAndPreemptDisable`, mark `ScopedInstall`/`PerCpu`/`Pinned` `final`, delete `CpuLocal::free()` and `CpuLocal::bootstrap()`
- `kernel/mm/include/ours/mm/cpu_local_defs.hpp` — delete two-macro header included only by `cpu_local.hpp`
- `kernel/mm/cpu_local.cpp` — implement embed-first `Mapper::build_embedded()` (physmap default with `ARCH_CPU_LOCAL_CHUNK_SLOT` max-distance guard and group-frame rollback) with `build_paged()` fallback; unify growth via `map_slot()`/`map_chunk()` with full `unmap_chunk()` rollback on partial failure; replace monotonic `m_next_slot` with `u64 m_slot_mask` (`reserve_slot()`/`release_slot()`); move metadata-page allocation and chunk mapping (`prepare_chunk()`) completely outside `Dyn::m_lock`; add `TA_GUARDED`/`TA_REQUIRES`; remove dead `m_c2u`/`m_n2g`; set `ONLINE_UNITS` atomically right after `attach_to_unit()` in `init_early()` and `init_percpu()`
- `kernel/mm/object_cache.cpp` — replace the lone `CpuLocal::free(ustl::move(cache.m_cpu_caches))` call with `cache.m_cpu_caches.reset()`
- `kernel/tests/cpu_local_test.cpp`, `kernel/tests/BUILD.gn` — add `CpuLocal.GrowsIntoVirtualWindowAndRollsBackOnOom` covering degenerate sizes, dynamic growth from embedded chunk 0 into the reserved virtual window, per-CPU isolation, `Pinned` savers, and frame-OOM rollback under `MM_TEST_ALLOC_FAILURE`

**Symptom**
`CpuLocal` had drifted from the settled embed-first design (`mm.md`) by defaulting chunk 0 to page-table-mapped `Dense` while leaving the physmap fallback (`Scattered`) non-growable and missing both a max-distance guard and rollback on `order > MAX_FRAME_ORDER` (and initializing `min_base` with `NumericLimits<VirtAddr>::max()`, which evaluates to `0` for strong-typedef `VirtAddr`). On dynamic growth, `Dyn::allocate()` held `Guard<SpinLock, IrqSave> m_lock` across `O(MAX_CPU)` PMM allocations and `ArchVmAspace::map()` calls (which can trigger synchronous TLB shootdown IPIs on `UndoOnFailure` while IRQs are disabled); `build_dense()` leaked mapped frames and wedged the virtual slot forever on mid-loop OOM; and metadata-page OOM leaked the entire mapped chunk. Separately, `STATES` was a non-atomic `CpuMask` written concurrently in `init_percpu()` while read by `has_unit()`, `relocate()` performed out-of-bounds pointer arithmetic before the `asm` barrier, `PerCpu(VirtAddr, usize)` was public, `allocate<T>()` skipped overflow/alignment validation, and `PinnedSaver<IrqSaveAndPreemptDisable>` relied on `std::tuple` destruction order.

**Cause**
`Mapper` and `Dyn` coupled slot reservation with page allocation under a single IRQ spinlock and treated failure paths as fatal boot-only events even though `Dyn::grow()` runs dynamically at runtime.

**Change**
- Switched `Mapper::init()` to try `build_embedded()` first (one zeroed physmap buddy block per node group, verified against `ARCH_CPU_LOCAL_CHUNK_SLOT` max-distance, freeing all prior group frames on any error) and fall back to `build_paged()` in slot 0 when embedded exceeds the distance guard or cannot claim contiguous blocks. Both layouts share `map_chunk()` (mapping each unit at `slot + m_unit_offset[unit]`) and `unmap_chunk()` (querying, unmapping, and freeing every previously mapped block on mid-loop OOM).
- Split `Dyn::allocate()` into O(1) slot reservation (`reserve_slot()`) under `m_lock`, lock-free `prepare_chunk(slot_idx)` outside `m_lock` (allocating the metadata page first, then `map_slot()`, freeing metadata on map failure), and short locked commit (`m_dynchunks.push_back()` + `publish_locked()`), releasing the slot on failure.
- Replaced `STATES[Online/Offline]` with lock-free `std::atomic<CpuMask> ONLINE_UNITS`, moved `relocate()` arithmetic into `usize` before `asm("" : "+r"(address))`, privatized `PerCpu(VirtAddr, usize)`, validated `allocate<T>()`, and replaced `std::tuple` in `PinnedSaver<IrqSaveAndPreemptDisable>` with an explicit two-member `Pair` template struct.

```cpp
// kernel/mm/cpu_local.cpp
auto CpuLocal::Dyn::prepare_chunk(usize const slot_idx) -> DynChunk * {
    auto const frame = alloc_frames(ALLOC_GROW);
    if (!frame) {
        return nullptr;
    }
    if (Status::Ok != m_mapper->map_slot(slot_idx, ALLOC_GROW)) {
        free_frames(*frame);
        return nullptr;
    }
    // ... construct DynChunk in frame ...
}
```

**Reference**
Linux `pcpu_embed_first_chunk()` / `pcpu_page_first_chunk()` (`mm/percpu.c`) and `.agents/skills/kernel-design/references/mm.md` (`CpuLocal`): embed-first physmap chunk 0 with a `max_distance` guard so both embedded and paged layouts can grow into the reserved virtual window.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on `arch/cpu_local.hpp`, `cpu_local.hpp`, `cpu_local.cpp`, `object_cache.cpp`, `cpu_local_test.cpp`; `scripts/format_gn.py kernel/tests/BUILD.gn`: clean.
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/' kernel/mm/cpu_local.cpp`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 1.4s)`
  - `dbg PASS (5.9s, 46 passed, 5 skipped, 0 failed, 0 error lines)` — confirmed boot log `mm: cpu-local chunk 0 embedded in physmap (1472 KiB span, 1 groups)`
  - `rel PASS (4.9s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.7s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review` on `CpuLocal.*` (1/1 passed), `PmNode.*` (6/6 passed, 15 NUMA/fault-injection skipped), and `Hotplug.*` (1/1 passed).

**Deliberately not done**
Did not trim excess tail pages from the buddy-rounded `build_embedded()` group allocation or `replica_span()`, which remains tracked as a memory-footprint item in `docs/repairs/261112/mm.md`.

**How it was found**
`kernel/mm` OOP and first-principles review (`.agents/tasks/mm-oop-review/REVIEW.md`, H11, M8) plus settled-design comparison against `mm.md`.

**The user's prediction**
User selected Option B to align the implementation with the settled embed-first `mm.md` design rather than loosening the design document.

**Three questions you should be able to answer**
1. Why can a dynamic chunk mapped into `ARCH_CPU_LOCAL_VIRT_BASE` resolve through the exact same `handle + CPU_OFFSETS[cpu]` equation even when chunk 0 is embedded in the physmap?
2. What breaks in SMP if `Dyn::m_lock` (`SpinLock + IrqSave`) is held across `ArchVmAspace::map()` when `UndoOnFailure` triggers a TLB shootdown?
3. Why did `build_embedded()` silently fail the `max_distance` check when `min_base` was initialized with `ustl::NumericLimits<VirtAddr>::max()`?

## PMM core and PageFrame: pure role-slot container, cursor-free memmap hole init, and single PMM contract (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/pm_frame.hpp`, `kernel/mm/pm_frame.cpp` — strip all 14 VMM/Slab forwarding methods and dead `m_references`/`get()`/`put()` from `PageFrame`, move VMM ownership/share invariants onto typed `page::VmmBody` (`VmCowPages *owner`, full 64-bit `PgOff pgoff`, drop dead `num_users`/`num_mappings`), replace `stamp_role(Role)` with `clear_role()`, gate `make_block()`/`split()`/`clear_block()` behind `PipelineKey` with `order <= MAX_FRAME_ORDER` and `is_head()` checks, add `BODY_ALIGNMENT` check in `become<Body>()`, remove `page::Flags::Count` and the empty `cmd_dump_frame` command stub
- `kernel/mm/include/ours/mm/early_mem.hpp`, `kernel/mm/early_mem.cpp` — filter `count_present_frames(start, end, nid)` by `nid` instead of `bootmem::ANY_NODE`, replace ternary expressions with explicit `if` statements
- `kernel/mm/include/ours/mm/pm_zone.hpp`, `kernel/mm/pm_zone.cpp` — pass `nid` into `count_present_frames()`, fix `ASSERT(num_present_frames > 0)`, publish shared `PmZone::zone_type_for_pfn(Pfn)` from `create_all()`'s `ZONE_BOUNDS`
- `kernel/mm/memmap_init.cpp` — replace fragile `hole_start_pfn` cursor and hardcoded `(ZoneType::Normal, 0)` tail with a two-pass walk (usable regions first, then every uninitialized descriptor in every present memmap chunk stamped Reserved under `zone_type_for_pfn(pfn)` and `hole_node_for_pfn(pfn, ztype)`)
- `kernel/mm/include/ours/mm/pmm.hpp`, `kernel/mm/pmm.cpp` — remove dead/redundant wrappers (`get_frames<T>()`, `get_frames_n<T>()`, `alloc_frames_n()`, `free_frames(VirtAddr)`, `min_phys_addr()`, `min_pfn()`, `MIN_PHYS_ADDR`, undefined `cpu_to_node()`), fix `constexpr` -> `inline` and drop `extern "C"` on `priv::MAX_PHYS_ADDR`, add `priv::Pipeline::block_key()`, bounds-check `n` and `align_order` before `get_order(n)` in `alloc_frames_contiguous()` and free surplus pages via `free_block()` with a single `observe_pressure()`
- `kernel/mm/node_table.cpp` — bounds-check `state < NodeState::Count` and clear `NodeState::Memory` when `NodeState::Online` is cleared
- `kernel/mm/init_pmm.cpp`, `kernel/mm/init_vmm.cpp` — remove unused `<arch/x86/cache.hpp>` includes and `MIN_PHYS_ADDR` assignment
- `kernel/mm/page_queues.cpp`, `kernel/mm/vm_cow_pages.cpp`, `kernel/mm/object_cache.cpp`, `kernel/lib/heap/src/kmalloc.cpp` — access `VmmBody` and `SlabBody` directly through `as<>()`/`try_as<>()` and drop the two dead `frame->get()`/`slab->put()` calls in `SlabHandle`
- `kernel/tests/page_queues_test.cpp`, `kernel/tests/pm_node_test.cpp`, `kernel/tests/pm_zone_test.cpp`, `kernel/tests/vmo_snapshot_test.cpp` — adapt tests to `VmmBody`, `clear_role()`, `mm::split_block()`, and removed `get_frames*` wrappers

**Symptom**
Three foundational PMM abstractions had drifted from their true invariants: (1) `PageFrame` mixed a clean `as<Body>()`/`try_as<Body>()` payload interface with 14 VMM/Slab forwarding methods, an unused refcount (`m_references`), dead `VmmBody::num_users`/`num_mappings`, a 32-bit `vmo_index` that truncated `PgOff` at 16 TiB, an unrestricted `stamp_role(Role)` that bypassed `become<Body>()`, and unguarded `make_block()`/`split()`/`clear_block()`; (2) `EarlyMem::count_present_frames()` ignored `nid` (over-counting interleaved NUMA zones), `PmZone::create_all()` panicked on valid 1-frame zones (`> 1`), and `init_memmap()` inferred holes via a `hole_start_pfn` cursor that misattributed cross-zone/cross-node gaps and stamped trailing chunk padding as `(ZoneType::Normal, 0)`; (3) `pmm.hpp` kept zero-production-caller wrappers (`get_frames*`, `alloc_frames_n`, `free_frames(VirtAddr)`, `min_*`) that swallowed `ktl::Result` errors, `alloc_frames_contiguous()` invoked `get_order(n)` before validating `n` and called public `free_frames()` per surplus page, and `node_table.cpp` omitted `NodeState` bounds checks and allowed `Memory` to remain set on offline nodes.

**Cause**
Incremental patches accumulated role-specific helpers, legacy refcount/wrapper shims, and cursor-based boot heuristics instead of keeping each type to a single source of truth.

**Change**
- Made `PageFrame` a `final` pure physical-frame container + typed role slot (`become<Body>()`, `as<Body>()`, `try_as<Body>()`, `clear_role()`, passkey-gated `PipelineKey` block transitions) and placed VMM state and share invariants directly on `page::VmmBody` (24 bytes, full 64-bit `PgOff`, typed `VmCowPages *owner`).
- Made `PmZone::zone_type_for_pfn(Pfn)` the single source of truth for physical zone classification and rewrote `init_memmap()` as a cursor-free two-pass walk over usable regions followed by uninitialized chunk holes, plus per-node `EarlyMem::count_present_frames(start, end, nid)`.
- Collapsed `pmm.hpp` onto the `PmFrame *` / `ktl::Result` contract, hardened `alloc_frames_contiguous()` bounds and single pressure observation, and enforced `NodeState` invariants in `node_table.cpp`.

```cpp
// kernel/mm/memmap_init.cpp
auto const chunk_limit = ustl::round_up(max_end_pfn, MemMap::FRAMES_PER_MEMMAP_CHUNK);
for (auto chunk_start = Pfn{0}; chunk_start < chunk_limit;
     chunk_start += MemMap::FRAMES_PER_MEMMAP_CHUNK) {
    if (!pfn_valid(chunk_start)) {
        continue;
    }
    for (auto pfn = chunk_start; pfn < chunk_start + MemMap::FRAMES_PER_MEMMAP_CHUNK; ++pfn) {
        auto *const frame = pfn_to_frame(pfn);
        if (!!(frame->flags() & page::Flags::Initialized)) {
            continue;
        }
        auto const ztype = PmZone::zone_type_for_pfn(pfn);
        auto const nid = hole_node_for_pfn(pfn, ztype);
        frame->init(ztype, pfn_to_secnum(pfn), nid);
        frame->mark_reserved(priv::MemmapInit::wire_key());
    }
}
```

**Reference**
Zircon `vm_page_t` (`zircon/kernel/vm/include/vm/page.h`, per-state union payloads with no Linux-style generic `_refcount`) and `.agents/skills/kernel-design/references/mm.md` (`PmFrame`/`PmZone`/`PmNode` single-owner passkey model).

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all edited files (plus `scripts/format_cpp.py` on `vmo_snapshot_test.cpp`) and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on all 11 edited MM `.cpp` files: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 1.3s)`
  - `dbg PASS (6.3s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.8s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.7s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review` on 8 suites: `PmNode.*` (6/6 passed), `PmZone.*` (1/1 passed), `PageQueues.*` (1/1 passed), `PageReclaim.*` (1/1 passed), `VmoSnapshot.*` (1/1 passed), `VmoContiguous.*` (1/1 passed), `VmoPin.*` (1/1 passed), `CpuLocal.*` (1/1 passed).

**Deliberately not done**
Did not yet touch VMO/VMM flag duplication (`M7`), remaining `VmAspace`/`VmObject`/`VmCowPages` `friend` cleanup (`M5`), `CpuNodeMap`/`AllocPolicy`/`InitStage` encapsulation (`M6`), or the 4 observed performance notes (to be filed in `docs/repairs/`).

**How it was found**
`kernel/mm` OOP and first-principles review (`.agents/tasks/mm-oop-review/REVIEW.md`, H12, M4, M8, M9).

**The user's prediction**
User pushed back on a symptom-level patch list and asked to redesign `PageFrame`, boot memmap initialization, and `pmm.hpp` from first principles.

**Three questions you should be able to answer**
1. Why is `clear_role()` (which only writes `Role::None`) strictly safer than `stamp_role(Role)`?
2. Why did the old `hole_start_pfn` cursor in `init_memmap()` misattribute cross-zone holes and trailing padding, and how does `PmZone::zone_type_for_pfn(Pfn)` eliminate that entire class of bugs?
3. Why did removing `PageFrame::m_references` / `get()` / `put()` also eliminate two dead atomic RMWs per slab creation/destruction?

## VMO, VmCowPages, and VmAspace: single-owner flags, passkey view groups, container invariants, and dead VMM cleanup (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/vm_object.hpp`, `kernel/mm/vm_object.cpp` — keep `VmObject::m_flags` to view-level flags (`Resizable`), expose `uses_large_pages()` and `is_pinned()` virtual queries, make `Type : u8`, move non-shared base fields to `private`, remove `friend auto as(Self *)`, unused `as(Arc<VmObject>)`, and empty `VmObject::Builder`
- `kernel/mm/include/ours/mm/vm_object_paged.hpp`, `kernel/mm/vm_object_paged.cpp` — mark `VmObjectPaged final`, make constructor/destructor private (`friend class ObjectCache<VmObjectPaged>`), replace mutual `friend class VmCowPages` with `ViewGroupKey`-gated view-list verbs, delegate `uses_large_pages()`/`is_pinned()` to `m_cow_pages`, validate `size <= MAX_SIZE`, page alignment, and `Pinned | Lazy` in `create()` and `Pinned | LargePages` / `MAX_SIZE` in `with_source()`, stop copying parent flags onto clones/slices
- `kernel/mm/include/ours/mm/vm_object_physical.hpp`, `kernel/mm/vm_object_physical.cpp` — add `base + size` overflow check in `create()`, override `is_pinned() -> true`, remove redundant `lookup_range()`
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp`, `kernel/mm/vm_cow_pages.cpp` — add `uses_large_blocks()`, `is_pinned()`, `attach_view_locked()`, and `detach_view_locked()`; drop `friend class VmObjectPaged`, dead `size_locked()`, `Cursor::is_type_reference()`, `Cursor::convert_reference_to_page()`, and `Cursor::create_dirty_request()`; fix wraparound bounds checks in `find_block_locked()`, `fill_block_locked()`, `unpin_range_locked()`, and `nr_pages_in_locked()`
- `kernel/mm/include/ours/mm/vm_page_list.hpp` — mark `VmPageList`/`Slot` `final`, make `VmPageList` non-copyable/non-movable, assert `m_slots.empty()` in `~VmPageList()`, give `Tag` `: u8` base, remove unused `get_page()`
- `kernel/mm/include/ours/mm/vmas_flags.hpp`, `kernel/mm/include/ours/mm/vm_aspace.hpp`, `kernel/mm/vm_aspace.cpp` — remove dead `VmasFlags` (`OomIgnored`/`AreaMergeable`/`Shared`/`Active`), make `VmasKind : u8`, mark `VmAspace final`, privatize `VmAspace` ctor/dtor (`friend class ObjectCache<VmAspace>` / `RefCounted`), drop unused `friend class VmArea`, `Usage`/`get_memory_usage()`, `accessed_fault()`, `sync_kernel_aspace()`, `KERNEL_ASPACE_LOCK`, and 3 unincremented counters
- `kernel/mm/include/ours/mm/vm_area_or_mapping.hpp`, `kernel/mm/vm_area_or_mapping.cpp`, `kernel/mm/include/ours/mm/vm_area.hpp`, `kernel/mm/vm_area.cpp`, `kernel/mm/vm_mapping.cpp` — drop dead `VmaFlags` (`Area`/`Share`/`Pinned`/`Anonymous`/`Mergeable`), unused `VmaSet::upper_bound()` and `VmaSet::Enumerator(VmArea &)`, unused `friend` declarations (`VmObject`, `VmaSet`), route `VmArea::create_mapping()` through `vmo->uses_large_pages()` and `VmMapping::map_physical()` through `vmo->lookup_contiguous()`

**Symptom**
Storage residency (`Pinned`) and block granularity (`LargePages`/`LargeBlocks`) were stored in both `VmObject::m_flags` and `VmCowPages::m_flags` and had drifted: `create_clone()` copied parent flags verbatim onto clones whose `VmCowPages` started with `Flags::None`, `with_source()` accepted `LargePages` and oversized lengths, `create()` accepted `Pinned | Lazy` and unaligned/oversized lengths, and `VmObjectPhysical::create()` skipped `base + size` overflow checks. Meanwhile `VmObjectPaged` and `VmCowPages` were mutual friends reaching into each other's internals, `VmObjectPaged` and `VmAspace` exposed public constructors on factory-only `RefCounted` objects, `VmPageList` was implicitly copyable despite owning raw `VmPage *` pointers and lacked an empty-on-destruction assert, `VmCowPages` had `offset + size` wraparound checks, and `VmAspace`/`VmaFlags`/`VmasFlags`/`VmObject` carried dead scaffolding (`VmObject::Builder`, `Usage`, `accessed_fault`, `sync_kernel_aspace`, `KERNEL_ASPACE_LOCK`, 3 dead counters, 9 dead flag bits).

**Cause**
View objects duplicated backing-store flags instead of querying `VmCowPages`, and broad `friend` declarations stood in for narrow lifecycle verbs.

**Change**
- Made `VmCowPages` the sole runtime owner of `Pinned` and `LargeBlocks`, exposed via virtual `VmObject::is_pinned()` / `uses_large_pages()`, and restricted `VmObject::m_flags` to view-level `Resizable` (with clones and slices passing `VmoFlags{}`).
- Replaced the mutual `friend` between `VmObjectPaged` and `VmCowPages` with `VmCowPages::{attach_view_locked, detach_view_locked}` and `VmObjectPaged::ViewGroupKey`-gated view-group verbs; privatized `VmObjectPaged` and `VmAspace` constructors/destructors and pruned unused `friend`s.
- Hardened `VmPageList` (non-copyable + empty-on-dtor assert) and VMO/COW creation and range checks against overflow and invalid flag combinations; deleted all verified dead VMM flags, counters, methods, and `VmObject::Builder`.

```cpp
// kernel/mm/vm_cow_pages.cpp
auto VmCowPages::attach_view_locked(VmObjectPaged &view) -> void {
    if (m_representative == nullptr) {
        m_representative = &view;
        return;
    }
    m_representative->lock().assert_held();
    m_representative->add_sibling_view_locked(view, VmObjectPaged::ViewGroupKey{});
}
```

**Reference**
Zircon `VmObjectPaged` / `VmCowPages` (`zircon/kernel/vm/vm_object_paged.cc`, `vm_cow_pages.cc`): keeping storage/residency state strictly on `VmCowPages` and keeping `VmPageList` non-copyable with an empty-on-destruction invariant.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 17 edited C++ files and `clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on all 8 edited `.cpp` files: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 24.2s)`
  - `dbg PASS (6.1s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.1s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.7s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review` on 10 suites (`VmoSnapshot.*`, `VmoPin.*`, `VmoContiguous.*`, `LargePage.*`, `VmaSeal.*`, `VmaUndo.*`, `VmaPhysical.*`, `VmAddress.*`, `PageSource.*`, `Pager.*`): 10/10 passed, 0 failed, 0 skipped.

**Deliberately not done**
Did not touch the remaining PMM/helper encapsulation items (`CpuNodeMap`, `AllocState`, `AllocRequest`, `AllocPolicy`, `ZoneCandidates`, `PageTableDeposits`, `InitStage`, `AllocationFailure`, dead headers `memory_model_defs.hpp`/`vm_page.hpp`/`mod.hpp`, `vmm.cpp` undeclared wrappers) or file the 4 observed performance items into `docs/repairs/` — reserved for the final cleanup step.

**How it was found**
`kernel/mm` OOP and first-principles review (`.agents/tasks/mm-oop-review/REVIEW.md`, M5, M7, M8, M9).

**The user's prediction**
User approved removing `VmObject::Builder` alongside the single-source-of-truth VMO/COW/VMM refactor.

**Three questions you should be able to answer**
1. Why did copying `m_flags` verbatim in `VmObjectPaged::create_clone()` cause state drift, and how does delegating `uses_large_pages()` / `is_pinned()` to `VmCowPages` eliminate it permanently?
2. How does `VmObjectPaged::ViewGroupKey` break the mutual `friend` cycle between `VmObjectPaged` and `VmCowPages` without opening `m_views` to the rest of the kernel?
3. Why must `VmPageList` be non-copyable and assert `m_slots.empty()` in its destructor?

## Tighten helper encapsulation, drop dead headers/wrappers, and file perf repairs (2026-11-29)

**Files**
- `kernel/mm/include/ours/mm/cpu_node_map.hpp`, `kernel/mm/cpu_node_map.cpp` — replace private inheritance from `CpuLocal::Current<PmNode *>` with a private `Slot = CpuLocal::Current<PmNode *, SlotTag>` member alias, mark `CpuNodeMap` `final`, pass `node_online_mask()` in `claim_possible()`, and validate `find_node(new_nid)` before removing the CPU from `old_nid` in `move()`
- `kernel/mm/include/ours/mm/alloc_state.hpp`, `kernel/mm/pmm.cpp` — mark `AllocState` `final`, replace deprecated `volatile u16 m_disable_count` with `std::atomic<u16>` plus overflow/underflow asserts, add `replace_policy()` and drop `friend set_thread_policy()`, remove dead `if constexpr (MEMORY_ALLOCATION_POLICY)`, and switch `pmm.cpp` to `AllocRequest::resolve()`
- `kernel/mm/include/ours/mm/priv/alloc_policy.hpp` — mark `AllocPolicy` `final`, give `Kind` underlying type `u8`, and remove dead `MEMORY_ALLOCATION_POLICY`, `Kind::Local`, `Kind::NumPolicies`, `local()`, and `kind()`
- `kernel/mm/include/ours/mm/priv/alloc_request.hpp`, `kernel/mm/tests/alloc_request_smoke.cpp`, `kernel/tests/pm_node_test.cpp` — make `resolve_request()` static factory `AllocRequest::resolve()`, drop `friend resolve_request()`, and update all kernel and host-test call sites
- `kernel/mm/include/ours/mm/priv/zone_candidates.hpp`, `kernel/mm/include/ours/mm/pm_node.hpp` — mark `ZoneCandidates` and `Iterator` `final`, borrow `AllocRequest const &` instead of copying by value, delete rvalue `AllocRequest const &&` overloads (with `[[nodiscard]]` on `ZoneList::candidates()`), and remove unused `ZoneList::for_each_zone_if()`
- `kernel/mm/include/ours/mm/page_table_deposits.hpp` — mark `PageTableDeposits` `final` and make `reserve()`, `withdraw()`, `discard()`, and `discard_all()` `static`
- `kernel/mm/include/ours/mm/init_stage.hpp`, `kernel/mm/init_pmm.cpp`, `kernel/mm/include/ours/mm/init.hpp` — give `InitStage` underlying type `u8`, remove dead `Vmm`/`All`, move `INIT_STAGE` into `namespace priv`, assert monotonic progression in `set_init_stage()`, and remove dead `InitContext`, `InitArea`, and `free_init_area()`
- `kernel/mm/include/ours/mm/priv/alloc_failure.hpp`, `kernel/mm/alloc_failure.cpp` — make header self-contained, mark `AllocationFailure` `final`, and move file-scope `OWNER`/`ACTIVE_FAILURE` into private static members
- `kernel/mm/include/ours/mm/vmm.hpp`, `kernel/mm/vmm.cpp` — remove dead `get_kernel_size()`, `get_kernel_phys_base()`, `get_virt_addr_bits()`, `phys_to_virt()`, and undeclared `switch_context()`/`set_active_aspace()`; replace misleading `constexpr` with `inline` on runtime-global readers
- `kernel/mm/include/ours/mm/types.hpp`, `kernel/mm/include/ours/mm/cfg.hpp`, `kernel/mm/init_vmm.cpp`, `kernel/mm/include/ours/mm/vm_object.hpp` — delete dead `Vpn`, `FrameQueue`, `OURS_CONFIG_KASLR`, `FRAME_DESC_SIZE`, `FRAME_DESC_SHIFT`, `PRESET_VMA_MMU_FLAGS`, and leftover `VmObject::Builder` forward declaration
- `kernel/mm/include/ours/mm/memory_model_defs.hpp`, `kernel/mm/include/ours/mm/vm_page.hpp`, `kernel/mm/include/ours/mm/mod.hpp` (deleted), plus includer updates in `kernel/mm/include/ours/mm/vm_page_list.hpp`, `kernel/mm/include/ours/mm/vm_object.hpp`, `kernel/mm/include/ours/mm/page_queues.hpp`, `kernel/mm/init_vmm.cpp`, `kernel/platform/pc/interrupt.cpp`, `kernel/kernel/task/thread.cpp`
- `docs/repairs/261129/mm.md` — file five observed `kernel/mm` performance hotspots for future data-driven benchmarking

**Symptom**
Several PMM/VMM helper classes carried weak encapsulation or minor correctness/lifetime hazards: `CpuNodeMap::move()` removed a CPU from its old node before checking whether `new_nid` existed (stranding the CPU with a stale `local_node()` cache on an absent target), `claim_possible()` passed `node_possible_mask()` instead of `node_online_mask()`, `AllocState::m_disable_count` used deprecated `volatile u16++`/`--` without overflow/underflow guards, `AllocState`/`AllocRequest` relied on `friend` free functions instead of member verbs/static factories, `ZoneCandidates` copied `AllocRequest` by value without guarding temporaries, `INIT_STAGE` sat writable in `ours::mm` with no monotonicity guard, `vmm.hpp` marked runtime-global readers `constexpr`, and three forwarding/empty headers (`memory_model_defs.hpp`, `vm_page.hpp`, `mod.hpp`) plus several zero-caller wrappers lingered in the tree.

**Cause**
Incremental refactors left behind legacy free functions, private inheritance for per-CPU storage, broad `friend` declarations, and forwarding headers whose only purpose was preserving old include paths.

**Change**
Tightened each helper's ownership and invariants directly at its class boundary and removed all verified zero-caller headers, macros, enums, and wrappers:

```cpp
// kernel/mm/cpu_node_map.cpp
auto CpuNodeMap::move(CpuNum const cpu, NodeId const new_nid) -> void {
    DEBUG_ASSERT(cpu < MAX_CPU);
    DEBUG_ASSERT(new_nid < MAX_NODES);
    auto *const target = find_node(new_nid);
    if (!target) {
        return;
    }

    auto const old_nid = CPU_TO_NODE[cpu].load(std::memory_order_relaxed);
    if (old_nid < MAX_NODES) {
        if (auto *const old_node = find_node(old_nid)) {
            old_node->remove_cpu(cpu);
        }
    }
    CPU_TO_NODE[cpu].store(new_nid, std::memory_order_relaxed);
    target->add_cpu(cpu);
    Slot::for_cpu(cpu) = target;
}
```

Recorded the five performance hotspots surfaced during the `kernel/mm` review in `docs/repairs/261129/mm.md` rather than optimizing them silently.

**Reference**
None, this project's own design.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-format --dry-run -Werror` on all 26 edited C++ files: 0 violations.
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='kernel/mm/'` on `cpu_node_map.cpp`, `pmm.cpp`, `init_pmm.cpp`, `init_vmm.cpp`, `vmm.cpp`, and `alloc_failure.cpp` (with `-UMM_TEST_ALLOC_FAILURE -DMM_TEST_ALLOC_FAILURE=1`): 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 26.4s)`
  - `dbg PASS (5.9s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (185 passed, 0 failed, 4.8s)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review`: `PmNode.*` (6 passed, 15 skipped, 0 failed), `LargePage.*` (1/1 passed), `CpuLocal.*` (1/1 passed), `PageQueues.*` (1/1 passed), `VmoSnapshot.*` (1/1 passed).

**Deliberately not done**
Did not optimize any of the five performance hotspots observed during the review; each is filed in `docs/repairs/261129/mm.md` to be benchmarked and reviewed with the user before changing code.

**How it was found**
Final cleanup pass of the `kernel/mm` OOP and first-principles review (`.agents/tasks/mm-oop-review/REVIEW.md`).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did `CpuNodeMap::move()` risk stranding a CPU with a stale `local_node()` pointer when `new_nid` had no node object, and why does validating `find_node(new_nid)` first fix both `old_node` membership and the per-CPU cache?
2. Why does `ZoneCandidates` delete `ZoneCandidates(Zones, AllocRequest const &&)` once `m_request` becomes a `const &` member?
3. Why was `constexpr` on `get_zero_page()` / `get_kernel_virt_base()` / `get_phys_addr_bits()` misleading even though Clang accepted it?
