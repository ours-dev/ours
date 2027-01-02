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

## Title: a zone's per-CPU caches are part of its stock, and every return over Low wakes a waiter (T-0074) (2027-01-01)

**Files**
- `kernel/mm/include/ours/mm/pm_zone.hpp`, `kernel/mm/pm_zone.cpp`: the one way into the buddy, and what the caches give when the buddy refuses
- `kernel/mm/include/ours/mm/priv/frame_waiters.hpp`, `kernel/mm/frame_waiters.cpp` (new): the waiters for a frame, below the zone
- `kernel/mm/include/ours/mm/pm_node.hpp`, `kernel/mm/pm_node.cpp`, `kernel/mm/include/ours/mm/memory_reclaimer.hpp`, `kernel/mm/memory_reclaimer.cpp`: the record of short zones, taken first and drained next
- `kernel/mm/include/ours/mm/pmm.hpp`, `kernel/mm/pmm.cpp`: the pipeline, without the reclaimer
- `kernel/mm/include/ours/mm/pm_frame.hpp`, `kernel/mm/pm_frame.cpp`: the role of a cached frame
- `kernel/mm/include/ours/mm/cpu_local.hpp`: a per-CPU object read through a const handle
- `kernel/tests/pm_node_test.cpp`, `pm_zone_test.cpp`, `heap_test.cpp`

**Symptom**
- A request that waits for memory could sleep for good while the CPUs' caches held free frames (T-0055).
- An allocation failed at Low with a free frame in its own CPU's cache.
- A CPU that gave its cache back took a zone over Low and woke nobody (T-0056).

**Cause**
- A zone has free frames in its buddy and in its caches. Admission counted the first, the gate and the watchdog both, so one refused while the others saw nothing wrong.
- Whether a return crossed Low was an answer that each layer had to hand up, and the drains dropped it.
- A cached frame had Role::None, like a frame in use.

**Change**
- A refusal by the buddy's count is not final. `PmZone::alloc_cached()` asks the whole stock, and takes from this CPU's cache, or has the caches given back and asks again. A request that may block interrupts every CPU for that; one that may not gives back its own.
- Every change of the buddy goes through `PmZone::with_stock()`. It wakes a waiter itself when the zone came back over Low, so `free_frames()`, `adopt()` and the drains answer nothing.
- The reclaimer takes a node's marks, has the marked zones' caches given back, and reclaims what is still missing.
- `Role::PmmCache` is written by the cache alone. Such a frame cannot be pinned, split or freed again.
- The reclaimer hands the PMM its event (`set_reclaim_signal()`), once and for good. `pmm.cpp` does not name the reclaimer.
- `Gaf::CanBlock` is asserted in the node's walk.

**Reference**
Linux: `drain_all_pages()` and `__alloc_pages_direct_reclaim()`, which give the per-CPU lists back before they give up.

**Verification**
- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 400, no failures.
- On one CPU: 278 passed, 142 skipped, no failures. With the `numa` profile: kernel tests 416, no failures.
- The kernel under UBSan: 400, no failures in the second run. The first had one, `FairRequest.AThreadAsksForAPeriodUnlessToldOtherwise`, which is T-0026.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail.
- On the code before: all four of the tests that it can build fail. They are the two at Low, the waiting request with the gate open, and the return over Low.
- `pmm.bench` in the debug image, on an emulator: an order-0 pair takes 13% longer, and the other cases 3% to 19%. Without the check of `Gaf::CanBlock`, which only the debug image has, it is 9%, and -2% to 9%. The release image was not timed, since it has no kernel shell. Its `PmZone::alloc_frames()` and `free_frames()` have no locked instruction in them, where they had six.

**Deliberately not done**
- No counter of cached frames on the zone, which the ticket asked for. It would be wrong between refills by up to a cache per CPU. The caches' own counts are added up, and only when the buddy refuses.
- The gate and the watchdog still count buddy and caches.

**How it was found**
By reading, in the design review of `kernel/`.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why must the check against the zone's floor and the push into the cache be one section with interrupts off?
2. Why does the reclaimer take the marks before it drains, and not after?
3. Why may the buddy's count admit a request without a look at the caches, but not refuse one?

## Title: CPUs are numbered before they are placed, per-CPU objects are constructed in place, and boot memory leaves no mapping (T-0077, T-0016, T-0109) (2027-01-01)

**Files**
- `kernel/lib/cpu_topology/`, `kernel/platform/pc/cpu_topology.cpp`, `kernel/arch/x86/mm/srat.cpp`, `kernel/mm/cpu_node_map.cpp`
- `kernel/arch/x86/apic/`, `kernel/platform/pc/interrupt.cpp`: the APIC ids come from the topology
- `kernel/mm/cpu_local.cpp`, `kernel/mm/include/ours/mm/cpu_local.hpp`, and the users of `CPU_LOCAL_OBJECT` in `kernel/kernel/`
- `kernel/lib/gktl/include/gktl/init_hook.hpp`, `kernel/top/main.cpp`, `kernel/kernel.ld`, and every init hook
- `kernel/mm/early_mem.cpp`, `kernel/mm/init_vmm.cpp`, `kernel/arch/x86/kernel/bootstrap.cpp`, `kernel/arch/x86/kernel/mp.cpp`, `kernel/top/handoff.cpp`
- `tools/ours/emu/lldb_ours.py`, `tools/ours/monitor/runtime.py`, `tools/ours/emu/qemu.py`

**Symptom**
On a machine whose SRAT lists its CPUs in another order than its MADT, a CPU would take another one's node. After the boot, 32 pages that had gone back to the page allocator were still mapped, some of them executable, and 3 pages were writable and executable at once.

**Cause**
Four orders of the boot were not written down where they were relied on.
- The SRAT was read before the CPUs had numbers, so its reader made numbers up.
- Per-CPU storage was filled before its objects could be constructed, so each was made twice.
- A hook that followed another one said so as `Level + 2`.
- Frames were freed by someone who did not know that they were mapped.

**Change**
- `CpuTopology` is made from the MADT at its own level, before the SRAT is read. Nothing else numbers a CPU.
- `CPU_LOCAL` takes trivially copyable types alone. `CPU_LOCAL_OBJECT` has `CpuLocal::init()` construct the object in every possible CPU's unit. `time::init()`, `IpiService::init()` and the other second constructions are gone.
- Every stage a hook waits for is a named `InitLevel`. The boot sorts a table of pointers, and the hooks are constants.
- `.init*` is unmapped before it is freed. The trampoline's code is not writable, and its data not executable.
- The kernel keeps its own copy of the handoff, with lists that the physmap shows.

**Reference**
Linux: `early_acpi_boot_init()` before `acpi_numa_init()`, `free_initmem()` with `set_memory_np_noalias()`, and `__cpu_to_node` by APIC id in `init_cpu_to_node()`.

**Verification**
The four `BootMappings` tests fail on the code before and pass on this. Counts of every run: `.agents/tasks/archive/2701/early-cpu-topology/RESULT.md`.

**Deliberately not done**
- The trampoline stays mapped with CPU hotplug, for the CPU that comes back.
- No x2APIC mode: a CPU with an APIC id of 255 or more is numbered, reported and left off.

**How it was found**
By a review of the boot's order, on the way from the tickets on per-CPU state.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why must the CPUs have numbers before the SRAT is read, and not only before the per-CPU areas are made?
2. Why may a constructor of a `CPU_LOCAL_OBJECT` not allocate?
3. What would a pointer kept into `.init.data` do now, and what did it do before?
