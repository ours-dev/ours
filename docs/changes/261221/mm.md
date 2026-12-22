# mm changes

## vmo_op_range(Zero) makes a range read zero, clones included (2026-12-21)

**Files**
- `kernel/mm/vm_cow_pages.cpp` — `zero_pages_locked()`, `zero_slot_locked()`,
  `zero_in_page_locked()`
- `kernel/mm/vm_object_paged.cpp` — `VmObjectPaged::zero()`
- `kernel/mm/include/ours/mm/vm_object.hpp` — `VmObject::zero()`
- `kernel/object/vmo_dispatcher.cpp` — `VmoOp::Zero` routed to it
- `kernel/tests/vmo_zero_test.cpp`, `vmo_cow_stress_test.cpp`, `pager_test.cpp`
- `system/app/shell/shell_tests.cpp` — zeroes a byte through the system call

**Symptom**
`vmo_op_range(Zero)` answered `NotSupported`. A cloned VMO, which `Decommit`
refuses, could zero a range only by writing zeros, a page committed for each.

**Cause**
The operation was in the ABI and not built. What it needs was there already:
zero markers, and `shows_ancestor_page_locked()` to say where one is needed.

**Change**
One question decides each whole page: would an empty slot read zero here? If
so the page is freed and the slot left empty, else a marker is left.
`Decommit` is the case where the answer is yes everywhere, which is why it
refuses a node with a parent. A pinned page is zeroed in its frame and keeps
its entries. Ends off a page are zeroed in the node's own copy.

Rejected: taking the range out with `take_pages_locked()` and dropping the
list, which copies every page an ancestor shows only to free it.

**Reference**
Zircon `ZX_VMO_OP_ZERO`, by its documentation: the same as writing zeros, with
Right Write. Its source was not read.

**Verification**
12 tests in `vmo_zero_test.cpp`; the first 11 failed before the code was
written. `boot_check.py`: both images boot, host tests 198/0, ktest 163/0 with
28 skipped. The `OutOfMem` paths are not forced by any test.

**Deliberately not done**
`Commit`, and `Zero` on a source-backed VMO: with no write-back there is
nothing to say what a zero marker means to the pager.

**How it was found**
A trial of the design steps in the `kernel-design` skill on an unbuilt
operation.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why may a page of a clone not simply be freed to make it read zero?
2. Why are the entries of a pinned page left in place?
3. Why does a range past the parent's end need no zero marker?
