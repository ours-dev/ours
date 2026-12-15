# mm changes

## VmObject::decommit() frees a range and leaves it reading zero (2026-12-15)

**Files**
- `kernel/mm/vm_cow_pages.cpp`, `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — `VmCowPages::decommit_locked()`, and `has_pinned_page_locked()`, which `take_pages_locked()` now shares
- `kernel/mm/vm_object_paged.cpp` — `VmObjectPaged::decommit()`
- `kernel/mm/include/ours/mm/vm_object.hpp` — the default answers NotSupported, and the contract is written
- `kernel/tests/vmo_decommit_test.cpp`, `kernel/tests/pager_test.cpp`, `kernel/tests/BUILD.gn`
- `.agents/tasks/vmo-decommit/DESIGN.md`, `.agents/skills/kernel-design/references/mm.md`, `docs/repairs/261030/mm-pin.md`

**Symptom**
`VmObjectPaged::decommit()` answered `Unimplemented`, so nothing could give a VMO's pages back while keeping the VMO.

**Cause**
Never written. It waited for the COW tree's locks, since removing pages from a node has to reach the mappings of every object over it.

**Change**
Under the node's lock: NotSupported for a node with a parent or a page source, BadState for a pinned node or a counted pin in the range, then every entry over the range goes (`range_change_locked(Unmap)`, with the TLB flush) and then each page of the range is freed. Zero markers and intervals stay: with no parent above them they read zero. `VmObjectPaged::decommit()` checks the range against the object's window first: OutOfRange, an empty range is Ok, a range off a page is InvArgs. The default for an object with no pages of its own is NotSupported, where it was Unimplemented.

**Reference**
Zircon `VmCowPages::DecommitRange()` (`kernel/vm/vm_cow_pages.cc:4086`) and `UnmapAndFreePagesLocked()`. Departure: a slice here is a window over the same node, so a decommit through one is allowed and frees its window, where Zircon refuses because its slice has a parent.

**Verification**
`ktest sel=VmoDecommit.*`: 6 tests, 6 runs each at 4 and 8 CPUs, with and without lockdep, all passed, no lockdep report; the concurrent test makes about 600 decommits and checks 8,000 entries at 4 CPUs in 0.3 s. Four defects put into `vm_cow_pages.cpp` one at a time were each caught at 4 and 8 CPUs: the entries left in place (2 tests), the pin check removed (an assertion in `free_page()`), the parent check removed (the clone test), and one page too many freed (2 tests). `Pager.*` passes with its new check.

**Deliberately not done**
- The `vmo_op_range` system call, which is the next change.
- A decommit of a node with a parent, and `Zero`.
- Freeing in a batch: each page goes to the allocator alone, under the lock. Whether that matters is for a measurement.

**How it was found**
Chosen as the next kernel feature after the per-node locks, from the stub and `docs/repairs/261030/mm-pin.md` item 2.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why must the entries go before the frames are freed, and what would a stale entry read?
- Why does a clone of a VMO make its decommit NotSupported, and what ends that?
- Why does the concurrent test accept a nonzero word in another thread's region, and what does it reject?

## VmObject::resize() grows and shrinks a VMO made Resizable (2026-12-15)

**Files**
- `kernel/mm/vm_cow_pages.cpp`, `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — `VmCowPages::resize_locked()`, and `free_pages_locked()`, which `decommit_locked()` now shares
- `kernel/mm/vm_object_paged.cpp`, `kernel/mm/include/ours/mm/vm_object_paged.hpp` — `VmObjectPaged::resize()`, `m_size` as `std::atomic<usize>`, clone and slice of a resizable VMO refused, Pinned with Resizable refused
- `kernel/mm/include/ours/mm/vm_object.hpp` — `VmObject::resize()`, NotSupported by default
- `kernel/tests/vmo_resize_test.cpp`, `kernel/tests/vmo_decommit_test.cpp`, `kernel/tests/BUILD.gn`
- `.agents/tasks/vmo-resize/DESIGN.md`, `.agents/skills/kernel-design/references/mm.md`, `docs/repairs/261030/mm-pin.md`

**Symptom**
No VMO could change its size: `VmObjectPaged::m_size` was `const`, and every reader of it, six of them without a lock, relied on that.

**Cause**
Never written. A size that can change breaks two things at once: a reader that checks a range and then acts on it, and a mapping that reaches into a tail that is cut.

**Change**
`m_size` is atomic, written only by `resize()` under the node's lock; `size()` is a relaxed load and a snapshot, and commit, decommit, pin, read, write and a fault's cursor check the range again under the lock, as they did. A resizable VMO is a node with no parent, page source or child and one view, so `create_clone()` and `create_slice()` of it are NotSupported. `resize_locked()` grows by setting the size, the new tail being holes. It shrinks in an order that can still fail cleanly: BadState for a pinned page of the tail, then the zero markers and intervals of the tail are cleared (the one step that can run out of memory, and it leaves the list unchanged then), then every entry over the tail is unmapped and flushed, then its pages are freed, then the sizes are set. A mapping that reached into the tail is kept; a fault there is OutOfRange. The repair item that asked a resize to respect a pin is gone from `docs/repairs/261030/mm-pin.md`.

**Reference**
Zircon `VmCowPages::Resize()` (`kernel/vm/vm_cow_pages.cc:5477`), and `VmObjectPaged::CreateChild*`, which refuse a resizable parent.

**Verification**
`ktest sel=VmoResize.*`: 4 tests, 6 runs each at 4 and 8 CPUs, with and without lockdep, all passed; the concurrent one makes about 150 resizes, checks 30,000 to 55,000 entries and meets 350 to 750 faults in a cut tail. Six defects put into the code one at a time were each caught at 4 and 8 CPUs: the entries left in place, the pin check removed (an assertion in `free_page()`), the tail's pages not freed, the first page of the tail kept, the size not stored in the object, and a slice of a resizable VMO allowed.
The stress tests read a frame through the physical map, which a concurrent free can race: the frame may be given to another page between finding the entry and reading it. `VmoDecommit.NoEntryOutlivesAFrameWhileOtherCpusFault` had that window too; both now read the entry again afterwards and judge only what was mapped throughout. The decommit test's injected defect is still caught.

**Deliberately not done**
- A resizable child, and a child or slice of a resizable VMO.
- The `vmo_set_size` system call and `vmo_create` accepting Resizable, which are the next change.
- Refusing a shrink while a mapping reaches into the tail.

**How it was found**
The next step of the VMO decommit and resize task, after decommit, from the stub and the design's section 2.3.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why is `size()` allowed to be stale, and which readers act on it anyway?
- Why does a shrink clear the zero markers before it unmaps anything?
- Why does a resizable VMO have no clone or slice, and what would a shrink have to do for them?
