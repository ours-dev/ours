# heap changes

## `new` and kmalloc are one heap in the physmap, and vmalloc is asked for by name (2026-12-31)

**Files**
- `kernel/lib/heap/src/kmalloc.cpp`, `include/heap/kmalloc.hpp` — whole blocks above 4096 bytes; `allocate_raw()` and `deallocate_raw()`; the node goes to the cache as it came
- `kernel/lib/heap/src/new.cpp`, `include/heap/new.hpp` — every `new` and `delete` on those two, the `align_val_t` forms added
- `kernel/lib/heap/src/vmalloc.cpp`, `include/heap/vmalloc.hpp` — `vmalloc()` returns a `VmBuffer`; the table of 256 buffers, `vfree()`, `is_vmalloc_addr()` and the boot self-test are gone
- `kernel/mm/include/ours/mm/pm_frame.hpp` — `page::Role::Heap`; `alloc_flags.hpp` — `ALLOC_ATOMIC`
- `kernel/mm/object_cache.cpp` — `Gaf::Zero` zeroes the object; three counters for the slow path
- `kernel/commands/cov.cpp` — its buffer is a `VmBuffer`; `kernel/mm/sparse_memmap.cpp`, `kernel/lib/ktl/src/memory_resource.cpp` — `allocate_raw()`
- `kernel/tests/heap_test.cpp` — 11 tests and a death test

**Symptom**
Tickets T-0067 and T-0042. No kmalloc was served by the CPU's own cache. `new u8[8192]` with interrupts off panicked in the TLB shootdown. A type aligned to more than 8 bytes could get less. `kmalloc(size, ... | Gaf::Zero)` returned an object its last owner had written to. The 257th vmalloc failed with gigabytes of its window free.

**Cause**
The heap decided for the caller and did not say so. `kmalloc()` looked up the current node for a caller that named none, and a named node is what keeps the object cache off its lock-free path. `operator new` chose vmalloc by size, so whether it may sleep depended on a number. The placement forms had no aligned overload, and the language then drops the alignment in silence.

**Change**

| Size | Before | After |
|---|---|---|
| up to 4096 | size class, by way of the node | size class, from the CPU's own objects first |
| up to 4 MiB | vmalloc: a mutex and a TLB shootdown | one block of the page allocator: spin locks only |
| above | vmalloc | null; `heap::vmalloc()` by name |

Blocks are aligned to their own size, so `allocate_raw(bytes, align)` is a kmalloc of the larger of the two. `delete` asks the head frame what it is, a slab or a block of the heap.

A vmalloc buffer is an area of the window, one page longer than what is mapped in it, so the page after it faults. The window's set of areas is the only record of them.

Rejected: letting a slab refill follow the thread's placement policy. One CPU's slab serves all its threads. Blocks above 4096 bytes are one thread's, and do follow it.

**Reference**
Linux `kmalloc()` goes to `___kmalloc_large_node()` above `KMALLOC_MAX_CACHE_SIZE`, and `vmalloc()` adds a guard page to each `vm_struct`. There `kvmalloc()` is the caller's explicit choice to fall back.

**T-0042: where small objects come from while programs exchange messages**
Release kernel, QEMU TCG, 4 CPUs, six programs of `system/app` at once, about 101,000 allocations in 5 s. The cost is instructions of one `allocate()` under `-icount`, in steps of 10, without debug assertions.

| Path | Before | After | One costs |
|---|---|---|---|
| the CPU's own list | 1.1% | 82.1% | 90 |
| the same list, after a detour through the slow path | 81.1% | 0 | 130 |
| harvest: objects other CPUs gave back to this CPU's slab | 0.9% | 1.0% | 270 |
| a partly used slab of the node | 16.8% | 16.9% | 410 |
| a new slab | 0.02% | 0.02% | 2,300 |

The ticket guessed that freed messages pile up as harvests. They do not. Four in five of those allocations took no node lock at all. They were counted as slow because `kmalloc()` had named a node. What is left is the 17% that take a partial slab.

**Verification**
On the unchanged heap four of the first six tests failed, and `new u8[8192]` with interrupts off panicked. The over-alignment test passed there by luck of the size classes, once a missing `delete` overload was added for it to link. `./ours test --all`: dbg 53 passed, rel 59, host tests 254, kernel tests 350, no failures. The `numa` profile: 53, 59 and 171. `ktest sel=death filter=Heap.*` ends in the unhandled page fault it expects.

**Deliberately not done**
- The 17% of allocations that take a partial slab still go through the node's lock. Keeping more than one slab a CPU would lower that, and no measurement asks for it yet.
- A block above 4096 bytes needs contiguous pages, which fragmented memory may not have. The caller gets null.

**How it was found**
By reading, in the design review of `kernel/` (PMM-3, PMM-5, PMM-12). The share of the detour came from counting harvests, partial slabs and new slabs apart: they added up to 18% of allocations where the slow path counted 99%.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does naming the node you are already on cost an allocation its fast path?
2. Why does `max(bytes, align)` give the alignment without an aligned allocator?
3. Why may `new` not fall back to vmalloc when the page allocator has no block large enough?
