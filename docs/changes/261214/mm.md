# mm changes

## `cow_page()` gives up its share last, in one section a per-node lock can cover (2026-12-14)

**Files**
- `kernel/mm/vm_cow_pages.cpp` — `VmCowPages::cow_page()`: insert, then unmap, then the copy section, then file

**Symptom**
None that can be observed; the tree has one lock. It is the first step of `.agents/tasks/cow-per-node-lock/DESIGN.md`, which lets the hidden node's lock cover only the copy.

**Cause**
`cow_page()` allocated, copied, inserted, filed, unmapped and only then dropped the hidden node's share, all under one lock. With one lock per node the drop has to happen in the hidden node's section, and that section cannot contain anything that fails or that is slow and private to the faulting node. The old order also breaks without the one lock: once the share is dropped the last viewer may take the old frame and write it, so every mapping of this node that still points at it has to be gone first.

**Change**
The new order is: allocate, `insert_page()` (the only step that can fail), `range_change_locked(Unmap)`, then `memcpy` and `stop_viewing_locked()`, then `file_page_locked()`.

`stop_viewing_locked()` replaces the bare `drop_share()`. Under the tree lock it does the same thing, since the caller took the last viewer's page before this point. Without it, the last two viewers can both find two viewers, and the second to copy must free the page it copied from instead of dropping a share it does not have.

Rejected: going back to take the page when the share count turns out to be zero. The frame would have to be taken out of the node's store again; one unneeded copy, only when the last two viewers race, is cheaper to reason about.

**Reference**
Zircon `VmCowPages::LookupCursor::RequireOwnedPage()` and `CloneCowPageLocked()` hold the page owner's lock across the copy; the lock set and order are in the design. None for the insert-before-copy order, which follows from this project's `insert_page()` being the step that can fail.

**Verification**
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/cleanup`: dbg PASS (46 passed, 5 skipped), rel PASS (44 passed, 8 skipped, 7/7 required), host tests 186 passed.
- `python3 scripts/kshell_run.py --out out/cleanup "ktest all"` (dbg): 110 ran, 92 passed, 17 skipped, 1 failed. `VmoSnapshot.WhatANodeUnderAnotherSees` passes. The failure, `PmNode.LowZonesKeepAReserve`, is the same with this change removed (`docs/repairs/261214/mm.md`).
- Performance not measured; the tree lock still covers the whole fault.

**Deliberately not done**
The per-node lock itself, the walk that locks one ancestor at a time, and the ordered guards. Each is a later commit of the design.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why must the node's mappings be removed before its share is given up, although the new frame holds the same bytes?
- Why does `insert_page()` come before the copy?
- When does the copy section free the page instead of dropping a share, and why can that not happen under the tree lock?
