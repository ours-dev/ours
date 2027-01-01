# kernel-mm changes


## Title: a mapping gives back what is unmapped, is seen whole or not at all, and takes its caching from its object (T-0073) (2027-01-01)

**Files**
- `kernel/mm/include/ours/mm/vm_mapping.hpp`, `kernel/mm/vm_mapping.cpp`: how a range is filled, trimmed, split and destroyed
- `kernel/mm/include/ours/mm/vm_area.hpp`, `vm_area_or_mapping.hpp`, `vm_aspace.hpp` and their sources: the states, the walk of an unmap, the lookup of what a program's address shows
- `kernel/mm/include/ours/mm/vm_object.hpp`, `vm_object_paged.hpp`, `vm_object_physical.hpp` and their sources: what every kind of memory has, and what only pages can do
- `kernel/mm/include/ours/mm/protection_ranges.hpp`, `kernel/mm/protection_ranges.cpp`, `system/lib/ustl/include/ustl/collections/detail/btree.hpp`: cutting a record of permissions, copying a part of it, an element that changed in place
- `kernel/object/`, `kernel/lib/{counter_export,event_ring_k,kelfload,syscall,userabi}`, `kernel/arch/x86/`: the callers
- `system/public/ours/syscalls/vma.gni`: what `vma_unmap` promises
- `kernel/tests/vm_mapping_test.cpp` (new), `page_source_test.cpp`, `vma_physical_test.cpp`, `vma_phys_test.cpp`, `vma_seal_test.cpp`, `system/app/shell/shell_tests.cpp`, and the tests and benches that named the old interface

**Symptom**
- A device's window that was made read-only and then writable again was mapped cached by the next write.
- The addresses of an unmapped part of a mapping stayed taken: a `vma_map` over them was AlreadyExists. A change of protection over the whole mapping brought the unmapped pages back.
- `map_vmo()` with Commit over memory that a page source supplies answered ShouldWait to its caller.

**Cause**
- The cache attribute had no owner. `VmaDispatcher::map()` put it among the permissions of one mapping, and `protect()` replaced them.
- A hole in a mapping was a region without permission, since a mapping's range could not change.
- A mapping was linked first and filled second, under the lock of the address space, where nothing may wait.
- `VmObject` had 23 virtual functions, most of them answers of NotSupported, and a reference to a lock that its derived class had not made yet.

**Change**
- `CachePolicy` belongs to the object and is fixed while a mapping of it exists. `VmMapping::effective_mmu_flags()` adds it to every entry. A permission word that carries the cache bit is InvArgs.
- An unmap trims an end of a mapping in place. A hole makes a second mapping for the pages behind it, with everything that allocates ahead of the page tables.
- A mapping that is being filled is Publishing. Its range is taken, no fault or lookup finds it, and unmap and protect answer BadState. The filling runs without the lock of the address space, and waits for a page source.
- The list of an object's mappings has a lock of its own, `VmObject::mappings_lock()`, inside the lock of a paged object's pages. Whatever changes a mapping's range, offset, permissions or state holds both, because an operation on the pages clears entries first and invalidates TLBs at its end.
- The objects of destroyed mappings are let go of after the lock of the address space (`RetiredMappings`).
- `VmObject` has no virtual function but its destructor. Operations on pages are on `VmObjectPaged`, and `VmoDispatcher` is where the other kind is refused. A BTI, a pager, an event ring and the program loader take paged memory by type.

This closes item 1 of `docs/repairs/261004/mm.md`, which was the last of that file.

**Reference**
Zircon: `VmMapping::UnmapLocked()`, `VmObject::SetMappingCachePolicy()`, `VmMapping::MapRange()`.

**Verification**
- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 395, no failures.
- On one CPU: 274 passed, 140 skipped, no failures. With the `numa` profile: kernel tests 410, no failures. The kernel under UBSan: 395, no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail. With `mm_test_alloc_failure` on and the frame limit raised by hand: only the two tests of T-0089 fail, so a split or a map that runs out of memory leaves nothing behind.
- On the code before: 4 of the 5 tests of `VmMapping` fail. The fifth, a reservation that is widened, guards a fault in the first version of this change.

**Deliberately not done**
- `vma_protect` is still not a system call, so the two checks of a changed protection are kernel tests.
- Every policy but Cached gives an uncached entry: the page tables know two kinds.
- A reservation (`VmArea::reserve()`) has no object. Its entries keep the cache attribute they were made with.

**How it was found**
By reading, in the design review of `kernel/`, and the unmap in the review of `vma_unmap` (2026-10-04).

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why must trimming a mapping take the lock of the object's pages, when its list of mappings has a lock of its own?
2. Why does only a hole allocate, and why does that make an unmap that runs out of memory a change of nothing?
3. What stops a thread that is still filling a mapping from putting an entry in after the address space was destroyed?
