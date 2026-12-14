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

## A node dies when nothing can reach it, not when its last reference goes (2026-12-14)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — `LifeCycle`, `maybe_dead_transition()`
- `kernel/mm/vm_cow_pages.cpp` — the teardown moves out of `~VmCowPages()` into `die()`
- `kernel/mm/vm_object_paged.cpp` — `~VmObjectPaged()` calls the transition after detaching its view
- `kernel/tests/vmo_snapshot_test.cpp` — `VmoSnapshot.ANodeDiesWithItsLastView`

**Symptom**
Latent. It would appear with one lock per node: the merge of a dying node's parent into its sibling has to lock the sibling, and a sibling whose last reference has gone cannot be held by anyone while it waits in its destructor.

**Cause**
The destructor was both the death of a node and the end of its memory. A node's death needs locks on other nodes, and another thread's death needs a lock on this one; with the two ties in one place there is no moment at which a dying node can still be referenced. Zircon separates them: death is what happens when nothing can reach the node (no view, no child), memory goes with the last reference.

**Change**
`LifeCycle` is `Init`, `Alive`, `Dying`, `Dead`. A node is `Alive` from its first view, or from construction if hidden. `maybe_dead_transition()` acts on an `Alive` node with no view and no child, and runs in a loop over the parent each death hands up:

```cpp
for (auto parent = die_if_unreachable(); parent; parent = parent->die_if_unreachable()) {
}
```

`die()` closes the page source, then under the lock releases the viewed pages, leaves the parent's list, merges the parent if it has one child left, moves its own pages out with `take_all_from()`, and marks the node `Dead`. The pages are freed after the lock. The destructor runs `die()` only for a node that never had it (`Init`: made and dropped, or a test's).

Two orderings matter. The pages leave the node under the lock because a reclaimer may hold a reference to a dead node, which used to be impossible. The node stays on `SOURCE_COW_LIST` until the destructor because the harvest walk steps from the node it holds to the next.

Rejected: keeping the destructor as the death and making the merge a best-effort step after it (decision 2 of the design).

**Reference**
Zircon `VmCowPages::MaybeDeadTransition()` and `DeadTransitionLocked()`; the loop in `VmObjectPaged::~VmObjectPaged()`.

**Verification**
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/cleanup`: dbg PASS (46 passed, 5 skipped), rel PASS (44 passed, 8 skipped, 7/7 required), host tests 186 passed.
- `ktest all` (dbg): 111 ran, 93 passed, 17 skipped, 1 failed, the known `PmNode.LowZonesKeepAReserve`. Both `VmoSnapshot` tests pass, the new one included.
- Not run with `lockdep_enable=true`; no lock was added, and the lock switch will run it.

**Deliberately not done**
The sibling retry and the chain of locks: under the one tree lock there is nothing to take. They come with the per-node lock. Zircon's `Init` state also covers a failed construction; here construction cannot fail after the node exists.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why can a node's death not be its destructor once every node has its own lock?
- Why must the node's pages leave it under the lock now, when they used to be freed after it?
- Why does `die()` hand the parent reference to its caller instead of dropping it?
