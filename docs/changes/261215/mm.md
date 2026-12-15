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
