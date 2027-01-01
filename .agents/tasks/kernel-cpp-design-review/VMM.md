# kernel-cpp-design-review: VMM: address spaces, regions, mappings, VM objects, COW, faults, vmalloc, user_copy, arch-neutral paging

Review only: reading and grep. Nothing was built, run or changed. `verified` = I opened the code and checked the callers; `judgement` = a design opinion on verified facts. Paths are relative to the repository root.

## Coverage: files read fully / skimmed / not opened

- **Read fully**
  - `kernel/mm/`: `vm_aspace.cpp`, `vm_area.cpp`, `vm_area_or_mapping.cpp`, `vm_mapping.cpp`, `vm_object.cpp`, `vm_object_paged.cpp`, `vm_object_physical.cpp`, `vm_cow_pages.cpp`, `vm_page_splice_list.cpp`, `protection_ranges.cpp`, `page_request.cpp`, `page_table_deposits.cpp`, `vmm.cpp`, `init_vmm.cpp`, `stack.cpp`
  - `kernel/mm/include/ours/mm/`: the headers of the above, plus `vm_page_list.hpp`, `vm_fault.hpp`, `vmas_flags.hpp`, `types.hpp`, `init_stage.hpp`
  - `kernel/lib/user_copy` (source and headers), `kernel/lib/heap/src/vmalloc.cpp` and its header, `kernel/lib/arch/include/arch/paging/*`, `kernel/object/vma_dispatcher.cpp`
- **Skimmed**: `kernel/arch/x86/mm/include/ours/mm/arch_vm_aspace.hpp`, `kernel/arch/x86/mm/page_table.cpp` (60-260), `kernel/mm/page_queues.cpp` (300-440, for the calls into this area), `kernel/object/process_dispatcher.cpp` (500-683)
- **Not opened**: `kernel/arch/x86/lib/page_tables` (grep only), `physmap.hpp`, `kernel/lib/user_copy/test`, the rest of `kernel/lib/heap`, `vmo_dispatcher.cpp` and `kernel/tests` (grep, with a few ranges read)

## Shape of the subsystem

- `VmAspace` owns the lock (an `RwLock`; faults take it shared), the root `VmArea`, the arch page table (`ArchVmAspace`, a build-time member) and the vDSO range.
- `VmArea` and `VmMapping` derive from `VmAreaOrMapping`. An area owns a `VmaSet`: a B-tree keyed by base that holds one reference per child and carries a gap aggregate.
- `VmMapping` owns one window of a `VmObject` and a `ProtectionRanges`, the authority on what each address may do.
- `VmObject` (virtual base) has two kinds: `VmObjectPaged`, a window over a `VmCowPages` node, and `VmObjectPhysical`, a list of physical runs. Views of one node hang off a representative view.
- `VmCowPages` owns the pages (`VmPageList`, 16-entry chunks in a B-tree), the COW tree links, a per-node lock and the optional `PageSource`. `Cursor` is the only lookup interface.
- `PageRequest`/`AnonymousPageRequest` live on the faulting thread's stack and are waited on with no lock held.
- Overall the shape is sound. The problems left are flag words with mixed domains, protocols the caller runs by hand, and near-identical code beside optimised paths.

## Earlier findings: what is still in the code

`.agents/tasks/mm-oop-review/REVIEW.md` (virtual half only):

| Finding | State now |
|---|---|
| H2, H3, H4, H6, H9, H10, H12 (VMM part), M1 | Fixed. For example `vm_mapping.cpp:122-125` and `vm_aspace.cpp:312-315` (H2), `vm_mapping.cpp:273` (H10), `types.hpp:81` (H12) |
| M5 friends, public factories, leaky internals | Partly there: VMM-10 |
| M7 overloaded `VmaFlags` | Storage flags were moved to `VmCowPages`; the mix in `VmaFlags` remains: VMM-2 |
| M8 redundant code | `validate_mmuflags` copy and `BaseOrder` remain: VMM-19, Questions |
| M9 locking | Mostly fixed. The last VMO reference is still dropped under the aspace lock (VMM-3), and `create_clone_locked` is still wholly outside the thread-safety analysis (`vm_cow_pages.cpp:1121`) |

`.agents/tasks/vmm-responsibilities/REVIEW.md`: H1, M1, M2 and M3 are all fixed (`vm_cow_pages.cpp:2028-2047`, `vm_mapping.cpp:169-186`, `vm_cow_pages.cpp:1126`).

## Findings

### VMM-1 [Bug] [Medium] Filling a 2 MiB block leaves old shared-zero-page mappings in place
- **Where**: `kernel/mm/vm_cow_pages.cpp:2175-2180` returns before the unmap at `2198-2203`.
- **Contract broken**: the comment at `2236-2239` says `require_owned_page()` unmaps stale zero-page translations "before installing a real frame", "surviving even if a sibling clone dies and merges m_parent back to null". The block branch installs 512 real frames and unmaps nothing.
- **Failing sequence**
  1. `V` is created with `LargePages | Lazy`. Offset X, and the whole block round it, is empty.
  2. A clone `C` is made. Nothing refuses it for a `LargeBlocks` node (`1126-1141`). `V` now hangs under a hidden node.
  3. A program reads X through mapping A of `V`. `m_parent` is set, so `2245-2249` hands out the shared zero page read-only and sets `MappedZeroPage`.
  4. `C` dies. The hidden node merges into `V` and `V.m_parent` becomes null (`999`).
  5. `V->write(X, ...)`, or a write through a second mapping B, reaches `require_owned_page()`. The guards in `fill_block_locked()` pass (`1375`, `1383`), the block is filled and the branch returns.
  6. Mapping A still translates X to the zero page, so reads through A return zeros for good. The same holds for every other offset of the block that A had read.
- **Refutation tried**: `merge_into_only_child_locked()` (`875-1002`) does no unmap; `MappedZeroPage` has only one reader (`2201`), after the early return. A write fault through A itself does repair its own page, so only writes that do not go through A show the bug.
- **Reach**: latent for programs. By grep, only tests create `LargePages` objects (`kernel/tests/large_page_test.cpp:223, 332`); `vm_object.hpp:50-53` calls it kernel-internal.
- verified by reading, not reproduced.

### VMM-2 [D] [Medium] `VmaFlags` holds four different kinds of fact in one word
- **Where**: `kernel/mm/include/ours/mm/vm_area_or_mapping.hpp:52-78`.
- **Requirement**: an area or mapping has to answer what it may permit, which kind of node it is, and the restrictions of its own kind.
- **Current state**: permission ceiling (`PermMask`), node kind (`Mapping`), a mapping-only fact (`Sealed`) and an area-only fact (`CanMapSpecific`) share one word. Creation strips and adds bits by hand (`vm_area.cpp:158-161`, `783`).
- **Harm**: `validate_vmaflags()` checks only the permission bits (`:288-295`), so `create_subvma(..., Read | Mapping, ...)` is accepted (`vm_area.cpp:84`). It builds a `VmArea` whose `is_mapping()` is true, and three places then `static_cast` it to `VmMapping *`: `vm_area.cpp:539, 679, 899`; the last is the page-fault lookup. An area made with `Sealed` is accepted the same way.
- **Reach**: latent. The callers outside tests (`vma_dispatcher.cpp:348`, `vmalloc.cpp:59`, `init_vmm.cpp:97`, `stack.cpp:54`) do not pass those bits.
- **Constraints**: no RTTI; `is_mapping()` is asked per node on the fault path; the ceiling is read without a lock because it never changes.
- verified.

### VMM-3 [D] [Medium] Unmapping frees the object's pages with the address-space lock held exclusively
- **Where**: `kernel/mm/vm_mapping.cpp:188-231`, the release at `:223`.
- **Requirement**: an unmap has to let go of the object, and other threads of the process must keep faulting.
- **Current state**: `destroy()` runs under the aspace lock (`:197`) and drops `m_vmo` there. When that is the last reference, the object, its node and all its pages die inside the lock. The node's death can also loop on `yield()` while a sibling dies (`vm_cow_pages.cpp:553-574`).
- **Harm**: every fault in the process needs the same lock shared (`vm_aspace.cpp:416`), so unmapping one large anonymous mapping stalls all of them for the whole free, which grows with the object's size. The code also contradicts its own contract: `vm_aspace.cpp:209-213` says the references are "released after the lock, because releasing them can run ~VmMapping and free a VMO's pages", but `m_root_vma->destroy()` at `:237` has already released every object by then.
- **Constraints**: the mapping must leave the object's list under the object's lock before it dies; a destroyed mapping must not keep the object alive (`vm_mapping.cpp:213-217`); one unmap can destroy many mappings (`vm_area.cpp:505-553`).
- verified. The stall was not measured. Recorded in part as M9 of mm-oop-review.

### VMM-4 [D] [Medium] A null `m_vmo` means both "reserved" and "destroyed"
- **Where**: `kernel/mm/include/ours/mm/vm_mapping.hpp:160`, with `m_state` in the base at `vm_area_or_mapping.hpp:318-326`.
- **Requirement**: a mapping is live and backed, live and reserved (no object), or destroyed.
- **Current state**: those three states are spread over `m_state` and the nullness of `m_vmo`. Code re-derives them at `vm_mapping.cpp:179, 218, 450-455, 530, 666`, and callers of `vmo()` get an empty `Arc` for both cases.
- **Harm**: `vmo()` is documented as "empty once the mapping is destroyed" (`vm_mapping.hpp:53`), which is not the only case. `read_memory()` (`process_dispatcher.cpp:656-659`) answers NotFound for either. `create()` needs a run-time null check (`:158`) only so that it cannot make the reserved kind by accident.
- **Constraints**: `reserve()` relies on objectless mappings for the kernel image; `m_vmo` is guarded by the aspace lock.
- verified facts, judgement on weight.

### VMM-5 [D] [Medium] vDSO registration is a manual three-step protocol over four fields
- **Where**: `kernel/mm/include/ours/mm/vm_aspace.hpp:109-183, 247-254`; `vm_aspace.cpp:263-308`; the caller `kernel/object/vma_dispatcher.cpp:251-268`.
- **Requirement**: at most one registration per address space, published for lock-free reads on every system call and withdrawn with its mapping.
- **Current state**: the state is `Flags::Vdso` + `m_vdso_mapping` + `m_vdso_code_base` + `m_vdso_code_size`. The caller claims, maps, then sets or releases. `VmasFlags` thereby also mixes a creation option (`Aslr`) with run-time state (`Destroyed`, `Vdso`) (`vmas_flags.hpp:28-42`), and the constructor accepts any of them (`vm_aspace.cpp:30-33`).
- **Harm**: nothing ties a claim to its end. A new early return between `:251` and `:267` would leave the claim set, and the process could never map a vDSO. "Registered without a claim" and "registered twice" are caught only by debug assertions (`vm_aspace.cpp:269-270`).
- **Refutation tried**: today's caller is correct on every path. The gap between map and set is safe because the mapping must be `Sealed` (`vma_dispatcher.cpp:167-168`), and teardown in between is handled at `vm_aspace.cpp:276`.
- **Constraints**: mapping takes the same lock, so the claim cannot be held as a lock; `vdso_contains()` must stay lock-free; the base must survive a withdrawal (`vm_aspace.cpp:291-303`).
- verified.

### VMM-6 [D] [Medium] A captured user copy has three outcomes and a type with more
- **Where**: `kernel/arch/x86/kernel/include/ours/arch/user_copy.hpp:46-49`; the callback type at `kernel/mm/include/ours/mm/vm_object_paged.hpp:324-349`.
- **Requirement**: done, stopped by a user fault that can be resolved, or refused.
- **Current state**: `{Status status; Option<UserCopyFault> fault}`. The meaning of each combination is prose. `{Ok, fault}` can be built and means nothing. In the same interface a null `page` pointer means "a zero span", but only when the caller also passed `ZeroCopyMode::Bulk`; of the five callers (`vm_object_paged.cpp:859, 874, 885, 900, 911`) only `read()` passes `Bulk`, and only its callback tests for null.
- **Harm**: every consumer must test `fault` before `status`. The triage is written four times in one function (VMM-18). A callback paired with the wrong `ZeroCopyMode` dereferences null.
- **Constraints**: this is returned across the assembly copy routines' wrapper on every page; the copy runs under the object's lock and must not resolve the fault itself.
- verified.

### VMM-7 [D] [Medium] Two visitors are passed as `void *` plus a function pointer although both are used only during the call
- **Where**: `kernel/mm/include/ours/mm/types.hpp:34` (`AccessedVisitor`); `vm_aspace.hpp:93-102` (`NodeVisitor`).
- **Requirement**: page aging has to learn of each accessed leaf; `get_maps` has to see each node of the tree.
- **Current state**
  - `AccessedVisitor` goes through seven layers: `page_queues.cpp:353-357`, `vm_cow_pages.cpp:709` and `:686`, `vm_object_paged.cpp:101`, `vm_object.cpp:32`, `vm_mapping.cpp:590`, `ArchVmAspace::harvest_accessed`, `page_table.cpp:179-195`. By grep there is exactly one visitor, `PageQueues::take_accessed`.
  - `NodeVisitor` has one visitor and two call sites, both in `process_dispatcher.cpp:592, 608`.
- **Harm**: neither cast is checked (`page_queues.cpp:355`, `process_dispatcher.cpp:539`): passing another context type compiles. The aging walk is the bulk path here, and it makes an indirect call per accessed leaf under the page-table spin lock or with interrupts off (`page_table.cpp:184-194`).
- **Constraints**: the walk crosses the `mm`/arch boundary, and most of those layers are defined out of line; the visitor must not allocate or lock. `conventions.md` ("C-like shapes") already names this shape as one not to copy.
- verified. The cost of the indirect call was not measured.

### VMM-8 [D] [Medium] A hole in a mapping is a region with no permission (recorded: `docs/repairs/261004/mm.md` item 1)
- **Where**: `kernel/mm/vm_mapping.cpp:645-671`, `vm_area.cpp:726-749`, `vm_mapping.cpp:503-535`.
- **Requirement**: an address given back must be free for reuse, and must stay unmapped until it is mapped again.
- **Current state**: still as recorded. A partial unmap writes empty permissions into `ProtectionRanges` and the mapping keeps its range. `protect_locked()` cannot tell a hole from a region mapped with no access, and gives it a permission again.
- **Harm**: unmap the middle page of three, then `protect` all three Read: the unmapped page can be faulted back in. The first half (the range stays reserved) is reachable from ring 3 now. The second is latent until `vma_protect` exists (`vma_dispatcher.cpp:157-158`).
- **Constraints**: `for_each_protection_range_locked` documents holes to `get_maps` (`vm_mapping.hpp:69-72`), so visible output depends on the encoding; an unmap must not fail after entries are gone.
- verified.

### VMM-9 [D] [Low] The role of a `PageRequest` is spread over sentinels, a bool and two hooks
- **Where**: `kernel/mm/include/ours/mm/page_request.hpp:134-207`.
- **Requirement**: a request is not raised, a primary (known to the provider) or an overlap waiting on a primary.
- **Current state**: `m_offset == NOT_RAISED`, `m_waiter_offset == NOT_RAISED`, `m_provider_owned`, and two hooks that are "Never both" linked. The return to "not raised" is written by hand three times (`page_request.cpp:237-238, 241-242, 411-412`), each writing two sentinels. `AnonymousPageRequest`, in the same file, does name its states (`:314-318`), but keeps `m_frame_zeroed` beside the union although it means something only in `Holding`.
- **Harm**: a site that resets one sentinel and not the other leaves `covers_waiter_first_page()` answering for a dead request. No such site exists today.
- **Constraints**: no allocation; the owner may destroy the request as soon as its event is signalled (`page_request.cpp:225-227`).
- verified facts, judgement on weight.

### VMM-10 [D] [Medium] Internal handles and unlocked factories are public
- **Where and harm**
  - `VmObjectPaged::cow_pages()` returns a reference to the node pointer. Tests `const_cast` it to reach the node: 13 places by grep, for example `kernel/tests/vmo_pin_test.cpp:56`, `large_page_test.cpp:242`. The accessor offers neither what they need nor real protection.
  - `VmAreaOrMapping::aspace()` returns a mutable `ustl::Arc<VmAspace> &` (`vm_area_or_mapping.hpp:125`). Any caller could replace the pointer that `get_lock()` goes through. The callers I checked in `kernel/mm` and `kernel/object` only read.
  - `VmArea::create` (`vm_area.hpp:41`) and `VmMapping::create`/`create_reserved` (`vm_mapping.hpp:32, 37`) are public and carry no lock annotation. They write the parent's `VmaSet` and need its lock, which is only asserted at run time (`vm_mapping.cpp:145, 172`).
- **Requirement**: tests must be able to look at the node; an area must be able to create children under its lock.
- **Constraints**: the thread-safety analysis cannot name a parameter's lock in every form used here.
- verified. What is left of M5 of mm-oop-review.

### VMM-11 [D] [Low] `arch::paging::MapOptions` is two exclusive choices in one bit mask
- **Where**: `kernel/lib/arch/include/arch/paging/controls.hpp:33-54`.
- **Requirement**: a map chooses one of three answers to an existing entry and one of two answers to a failure.
- **Current state**: five bits, 32 values, 6 of them valid; `map_options_valid()` checks at run time (`mod.hpp:109, 146`).
- **Harm**: `ErrorIfExisting | SkipIfExisting`, or a missing group, compiles and comes back as `InvArgs` from deep in the map path. The comment at `:27-29` states the rule the type does not hold.
- **Constraints**: shared by phys, the kernel's x86 page table and the host tests; it passes through `ArchVmAspace::map` and `map_bulk`.
- verified.

### VMM-12 [L] [Medium] `VmPageList` writes the same walk twice and the same prune step six times
- **Where**: `kernel/mm/include/ours/mm/vm_page_list.hpp`
  - `remove_all` (996-1038) is the body of `remove_in_range` (935-992) without the bounds. It has one caller (`vm_cow_pages.cpp:890`).
  - "erase the chunk if empty": 683-686, 706-709, 727-730, 982-987, 1028-1033, 1230-1233.
  - `raw_slot_const` and `raw_slot_ptr` (1191-1215) differ only in const; `invoke_const_visitor` and `invoke_mut_visitor` (1375-1395) only in the entry type.
- **Why it matters**: the two walks both keep `m_num_pages` and `m_num_zero_intervals`; a fix to one can miss the other.
- **Replacement** (private helpers, public names unchanged, one file)
```cpp
// before: two 40-line walks
// after: the per-chunk step once; both walks call it
template <typename Visitor>
auto visit_chunk_mut(Nodes::iterator it, usize start, usize end, Visitor &visit) -> ChunkStep;

template <typename Self>
auto raw_slot(this Self &self, PgOff index) noexcept
    -> std::conditional_t<std::is_const_v<Self>, VmPageOrMarker const, VmPageOrMarker> *;

template <typename Visitor, typename Entry>
static auto invoke_visitor(Visitor &visit, PgOff index, Entry &entry) -> VisitAction;
```
- **Also**: `remove(PgOff)` (672-688) can move out a zero-interval endpoint without adjusting `m_num_zero_intervals`. I found no kernel caller; if it stays, it should assert that the entry is not an endpoint.
- verified.

### VMM-13 [L] [Medium] The batch reclaim and dedup paths share their code by copy
- **Where**: `kernel/mm/vm_cow_pages.cpp`
  - The "unmap each run of consecutive pages" loop: 227-241 and 291-306, identical but for names.
  - A hand insertion sort over pointer + count: 52-62, called at 225 and 288.
  - `std::array` + separate count at 200, 243, 263, 308, turned back into spans at 253 and 331.
  - `is_zero_filled`: 41-50, a hand-written all-of.
- **Replacement** (file-local or private; 2 callers each)
```cpp
// before
std::array<ReclaimItem, PageQueues::RECLAIM_BATCH_SIZE> valid{};  usize valid_count = 0;
sort_reclaim_items(valid.data(), valid_count);
// after
ustl::collections::StaticVec<ReclaimItem, PageQueues::RECLAIM_BATCH_SIZE> valid;
std::ranges::sort(valid, {}, &ReclaimItem::index);
unmap_runs_locked(valid);   // the run loop, once: has_mappings_locked(), batch, flush

auto const words = std::span{PhysMap::phys_to_virt<u64>(frame_to_phys(page)), PAGE_SIZE / sizeof(u64)};
return std::ranges::all_of(words, [](u64 const word) { return word == 0; });
```
- `std::ranges::sort` is already used in the kernel (`kernel/lib/gktl/src/init_hook.cpp:19`). `StaticVec::push_back` returns a `Result`; the batch size bounds it.
- **Related**: `reclaim_page` (113-145) has no caller, and `dedup_zero_page` (147-192) is called only by `kernel/tests/vmo_pin_test.cpp:124, 128`. That test covers a copy of the logic, not the batch code the reclaimer runs. See Questions.
- verified.

### VMM-14 [L] [Medium] Two pairs of `Cursor` lookups are near copies
- **Where**: `kernel/mm/vm_cow_pages.cpp`: `maybe_pages` (2267-2314) and `maybe_pages_matching` (2316-2356); `skip_absent` (2358-2377) and `skip_additional_absent` (2379-2398).
- **What**: the first pair shares the fast path (look up a run, mark accessed, fill the addresses) and the `LockedPath` loop. The only difference is whether the wanted writability is given or taken from the first page. The second pair differs in its minimum step.
- **Callers**: one each (`vm_mapping.cpp:305, 849, 307`; `vm_object_paged.cpp:750`).
- **Replacement**: one private walk; the public functions become wrappers.
```cpp
/// The run at the cursor, all of one writability: |wanted|, or the first page's when none.
auto take_run(std::span<PhysAddr> out, ustl::Option<bool> wanted) -> PageRun;

auto maybe_pages(...)          { return take_run({out_pa, max_pages}, ustl::NONE); }
auto maybe_pages_matching(...) { return take_run({out_pa, max_pages}, ustl::some(expected)).count; }
```
- Keep the early `writable != expected` answer before the lookup, so the fault-around path does no extra work.
- verified.

### VMM-15 [L] [Medium] `VmPageSpliceList` places an entry in two copies
- **Where**: `kernel/mm/include/ours/mm/vm_page_splice_list.hpp:117-142` (`append`) and `199-221` (`take_from`, phase 2). They differ only in where an overflow chunk comes from. The reset of the inline header is also written twice (417-419, 444-446).
- **Replacement**: one private function that takes the chunk source; both call sites are in this header.
```cpp
/// Puts |entry| at |index|; |next_chunk| supplies an overflow chunk or null. Takes |entry| only on success.
template <std::invocable NextChunk>
auto place(usize index, VmPageOrMarker &entry, NextChunk &&next_chunk) -> bool;
```
- `append` passes `allocate_chunk`; `take_from` passes a pop from its pool and asserts success. The chunk-window arithmetic (`index - base < CHUNK_CAPACITY`), which phase 1 must agree with, then exists once for placing.
- verified.

### VMM-16 [L] [Medium] The step from a node to its parent's window is written out at every walk
- **Where**: `kernel/mm/vm_cow_pages.cpp:493-498, 746-749, 773-783, 1172-1178, 1267-1272, 1967-1968`. `LockedChain` and `LockedPath` also have identical destructors (462-478) and the same lock-and-link step (453-459, 500-507).
- **Why it matters**: the order (compare with the limit first, then add the offset) is a rule restated in comments (`1164-1166`, `1964-1966`). `773-783` already has it as a lambda, usable in one function only.
- **Replacement**: a private value type for the range walks (3 sites: 773, 1172, 1267), plus one unlock helper for both destructors.
```cpp
/// A window of |node|'s bytes, in that node's coordinates.
struct Window {
    VmCowPages *node;
    u64 start;
    u64 len;
    /// The part of it the parent shows, or none at the limit or the top.
    auto in_parent() const -> ustl::Option<Window>;
};

static auto unlock_links(VmCowPages *first) -> void;   // both destructors
```
- `1172-1178` keeps climbing with `visible == 0`, unlike the others, so it needs its own check on the empty case. The single-offset walks (493, 746, 1967) take locks between the steps and can stay.
- verified.

### VMM-17 [L] [Medium] `VmMapping` and `VmArea` repeat the range prologue, the VMO lock tail and the window clip
- **Where**
  - `resolve_page_range` + `check_range` + two `InvArgs`: `vm_mapping.cpp:457-464, 483-490, 629-636`; `vm_area.cpp:365-389, 572-580, 753-761`.
  - "lock the object if there is one, then apply": `vm_mapping.cpp:530-534, 666-670`.
  - Clip a range to the mapping's window: `vm_mapping.cpp:546-553, 600-607`; to a view's window: `vm_object_paged.cpp:71-81, 105-118`.
- **Replacement** (protected or private helpers; the class interface is unchanged)
```cpp
// before, at 6 sites (vm_area.cpp:365-389 checks in two steps on purpose)
auto const range = resolve_page_range(base, size);
if (!range) { return Status::InvArgs; }
auto const [aligned_base, aligned_size] = *range;
if (!check_range(aligned_base, aligned_size)) { return Status::InvArgs; }
// after
auto const range = resolve_within(base, size);          // Option<Pair<VirtAddr, usize>>
if (!range) { return Status::InvArgs; }

// one clip for all four sites
constexpr auto intersect(usize offset, usize len, usize window, usize window_size) -> ustl::Option<ByteRange>;
```
- `intersect` also keeps the overflow clamp (`std::min(len, ~usize{0} - offset)`) in one place; it is now copied four times.
- `VmArea::unmap` asks `is_active()` between the two checks, so the order of BadState and InvArgs there must be kept.
- verified.

### VMM-18 [L] [Medium] User copies repeat their triage and their checks
- **Where**
  - `kernel/mm/vm_object_paged.cpp:735-743, 754-762, 767-775, 793-801`: call `copy`, keep the fault or return the status, advance `done`.
  - `kernel/lib/user_copy/include/user_copy/user_copy.hpp:137, 154, 175, 193`: the count overflow test.
  - `kernel/lib/user_copy/src/user_copy.cpp:20-25, 31-36, 44-49, 55-60`: the range and empty checks.
- **Replacement**
```cpp
// vm_object_paged.cpp: the copy step once. Returns whether the inner loop goes on.
auto const copy_chunk = [&](u8 *page, usize chunk) -> ktl::Result<bool>;

// user_copy.hpp: the size once, 4 sites
static constexpr auto bytes_of(usize count) -> ustl::Option<usize> {
    if (count > std::numeric_limits<usize>::max() / sizeof(Value)) { return ustl::NONE; }
    return ustl::some(count * sizeof(Value));
}

// user_copy.cpp: Ok or InvArgs when there is nothing to attempt, 4 sites
auto settled_without_copy(ours::VirtAddr addr, usize size) -> ustl::Option<ours::Status>;
```
- These are checks at the user boundary, so one copy each is worth more than the lines saved. If VMM-6 is redesigned, do the first of the three with it.
- verified.

### VMM-19 [L] [Low] Small duplicates with a direct modern form
| Where | Now | Replacement |
|---|---|---|
| `vm_area_or_mapping.cpp:23-42` | Rebuilds the permission bits by hand | `auto const asked = permissions_of(mmuf); return asked != VmaFlags::None && !(asked & ~permissions());` The helper is in the same header (`:99`). 5 callers unchanged (M8 of mm-oop-review) |
| `vm_area_or_mapping.cpp:103-131` | `seek` twice, const and not | One private `template <typename Self> static auto seek_in(Self &, VirtAddr)`, or `this Self &` |
| `protection_ranges.cpp:218-242` | `region_containing` twice | The same |
| `vm_area.cpp:524-529` | `child->retain()` ... `child->release()` round `destroy()` | `auto const held = ustl::Arc<VmAreaOrMapping>::adopt(child);` (`adopt` retains here). The release then holds on every path; the early return after it stays correct |
| `kernel/lib/heap/src/vmalloc.cpp:29, 43, 65, 90` | `READY` beside `WINDOW` | `if (!WINDOW)`: both are guarded by `LOCK` and set in the same function |
| `vmalloc.cpp:41-42, 134-157` | C array + `NR_BUSY` + a search ending in `MAX_LIVE_RANGES` | `StaticVec<Arc<VmMapping>, MAX_LIVE_RANGES>` and `std::ranges::find(BUSY, base, [](auto const &m) { return m->base(); })` |

- For `validate_mmuflags`: `MmuFlags::PermMask` is exactly Writable, Readable and Executable (`mmu_flags.hpp:11-15`), the three bits `permissions_of` translates, so the two tests agree.
- verified.

### VMM-20 [L] [Medium] Leftovers in the shared paging library, one of them a trap
- **Where**: `kernel/lib/arch/include/arch/paging/`. `Paging` is used by phys (`kernel/phys/include/ours/phys/aspace.hpp:23-24`) and host tests; the kernel's x86 page table uses its own library and only `controls.hpp` from here.
- **The trap**: `options.hpp:3` and `controls.hpp:3` have the same include guard, `ARCH_PAGING_OPTIONS_HPP`. A file that includes both silently gets only the first. Nothing under `kernel/` includes `options.hpp` today; it is only listed in `kernel/lib/arch/BUILD.gn:23`. **Replacement**: rename the guard in `controls.hpp` to `ARCH_PAGING_CONTROLS_HPP`.
- **`mapping_context.hpp:17-205`**: the cursors have public fields with a trailing underscore and carry pointer + count. `BasicTravelContext` is a base for one derived type; its alias at `mod.hpp:31` is not used. By grep `take`, `num_travelled`, `set_cursor`, `consumed_range` and `num_mapped` have no caller in `kernel/lib/arch`, `kernel/phys` or `kernel/arch/x86`. **Replacement**: one `MapContext` class with private members over `std::span<PhysAddr const>`.
- **`mod.hpp:112-122, 149-155, 192-198, 235-241`**: the range check is written four times. **Replacement**: one `static constexpr auto range_size(VirtAddr va, usize n) -> ustl::Option<usize>`.
- **`mod.hpp:714` against `:339`**: a child table is allocated with `SIZE_OF_TABLE<Level>` and freed with `SIZE_OF_TABLE<NEXT>`. The sizes are equal on x86. A paging scheme with a smaller top table would free a different size than it allocated. **Replacement**: `SIZE_OF_TABLE<Traits::next_level(Level)>` at `:714`.
- verified.

## Repeated patterns

| Pattern | Count | Example | Note |
|---|---|---|---|
| `Status` + `Arc<T> *out` factory or lookup | About 24 declarations in the headers here | `vm_area.hpp:63`, `vm_aspace.hpp:107` | `conventions.md` settles it as `ktl::Result<T>`; `map_vmo`, `map_anon` and `map_phys` already do this. It changes signatures, so do it as one sweep, class by class. `SKILL.md` section 4 notes that returning a `Result` through memory costs something today |
| Results as `Pair<Status, usize>` or `usize *mapped` | 4 in `VmMapping`, 5 in `ArchVmAspace` | `vm_mapping.hpp:51`, `arch_vm_aspace.hpp:46` | `map_bulk` needs both values after a failure (`vm_mapping.cpp:863-868`), so a plain `Result<usize>` loses information there |
| `query(va, &pa, &mmuf)` with three locals | 4 | `vm_mapping.cpp:748, 877, 942`; `vmm.cpp:27` | Absent or `{pa, mmuf, size}`: an `Option` of a struct |
| Pointer + length | About 6 interfaces | `map_bulk(PhysAddr *, usize)`, `lookup_contiguous_pages`, `MappingCoalescer::m_pa` (`vm_mapping.cpp:68`) | `std::span` |
| `ustl::views::Span` and `std::span` side by side | 6 lines against 6 | `vm_cow_pages.cpp:64`, `vm_object_physical.hpp:54` | Pick one; the conventions name `std::span` |
| `!!(flags & X)` | About 55 lines | `vm_aspace.cpp:227` | House style. A `has(flags, X)` in `ustl` would read better, but that is a decision for ustl, not for mm |
| `static ObjectCache<T>` + `INIT_CODE static init_*()` + hook | 5 files | `vm_area.cpp:24-27`, `vm_cow_pages.cpp:2424` | The same boilerplate each time |
| `TA_NO_THREAD_SAFETY_ANALYSIS` | 8, all in `vm_cow_pages.cpp` | `:414, :441, :1121` | 7 are on short lock helpers or the death path; `:1121` covers a 150-line function |
| Comments that tell the history ("used to", "before this") | About 14 lines | `vm_area.cpp:74-83, 245-252` | `AGENTS.md` asks for durable comments: keep the invariant, drop the story |
| Comments that contradict the code | 5 places | `vm_cow_pages.hpp:86-88, 332-334, 781-783`; `vm_cow_pages.cpp:998, 1117-1120` | They speak of one mutex for the tree (`HierarchyState`), but every node has its own lock (settled 2026-12-14). Fix these first: a reader who trusts them will skip a lock |

## Deliberate, keep

- The representative view with a flat list of siblings; per-node COW locks taken bottom-up; lock chains strung through the nodes without allocation.
- Object/data-oriented split: identity and lifetime are objects (area, mapping, object, node); bulk data is laid out by its access pattern. `VmPageList` keeps 16 slots per chunk because walks go by runs of neighbouring pages. `VmPageOrMarker` is one tagged word. `VmaSet` is a B-tree with the gap aggregate in its nodes. I found no place where a data layout is used without a bulk access behind it.
- `CopyPage` as a stored `Function`: one indirect call per page, against one instantiation per caller (reason given at `vm_object_paged.hpp:343-347`).
- `VmArea::Enumerator` climbing through `m_parent` instead of a stack; the retry loops and stack-allocated requests on the fault path.
- `ProtectionRanges` with one inline region and `PendingUpdate`: every allocation happens before page tables change.
- The lock-free vDSO base and size, and the stale base after a withdrawal.
- `ArchVmAspace` as a build-time member; the `DepositDiscipline`/`TableDeposits` concepts; compile-time recursion over levels in `Paging`.
- `UserPtr` with its direction in the type; `VmaSet` holding the tree by composition; `VmasKind` as an enum separate from the flags.
- The 32-entry window array and its deep-chain fallback (`vm_cow_pages.cpp:813-854`): dying may not allocate.
- `VmObject`'s wide virtual interface with refusing defaults. Two kinds only, and no virtual call per page on the fault path (it downcasts once, then uses the cursor). Splitting it is the user's question, not a finding.

## Questions about scaffolding

No caller, or never filled in. Listed as questions; nothing here is a proposal to delete.

1. `VmCowPages::reclaim_page` (no caller) and `dedup_zero_page` (one test): the single-page API for later, or left behind by the batch versions?
2. `VmFault::num_pages` and the `extra_pages` argument: always one page today, and the advance at `vm_aspace.cpp:462-467` cannot run because ShouldWait always comes back with 0 mapped. Is serving several pages in one fault still planned here, now that fault-around does it inside `page_fault()`?
3. `VmAspace::clone`, `VmasKind::Guest`, and `AslrConfig` with `Flags::Aslr` (`m_aslr_config` is never set).
4. The zero-interval branch in `merge_into_only_child_locked()` (`vm_cow_pages.cpp:891-924`): intervals exist only in nodes with a page source, and those cannot be cloned yet (`:1130`). Written ahead for cloning them?
5. The large-block rounding in `harvest_accessed` (`vm_cow_pages.cpp:698-701`): only source nodes get there, and `with_source` never sets `LargeBlocks`. This function also takes its lock without `lock_order()` (`:687`), although `vm_cow_pages.hpp:339` says every guard names it. Intended?
6. `HarvestOptions::ZapUnaccessed`, `UnmapOptions` with only `None`, `ArchVmAspace::mark_accessed`, `arch/paging/options.hpp`, `VmAreaOrMapping::BaseOrder`.
7. Dirty-page write-back (`dirty_pages`, the write-back steps, `SupplyOptions::TransferData`): when it lands, does a written page of a source-backed object return to the reclaimable queues?
