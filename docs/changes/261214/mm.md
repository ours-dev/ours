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

## A mutex per COW node, the hidden node's held only for the copy, on `perf/cow-per-node` (2026-12-14)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp`, `vm_cow_pages.cpp` — `HierarchyState` is gone; each node has a `Nestable` mutex and a lock order; `LockedNode` walks up hand over hand, `LockedChain` holds every ancestor; `find_above()`; `cow_page()` lets the hidden node's lock go over the allocation and takes it again for the copy; death locks the sibling and starts again if the tree changed
- `kernel/mm/include/ours/mm/vm_object.hpp` and the object, mapping and test sources — every guard of an object's lock names `lock_order()`

**Symptom**
Latent: every fault in one tree took one mutex, so CPUs writing different clones of one object ran one at a time.

**Cause**
One lock covered the whole tree, although a fault reads its ancestors one at a time and changes only its own node, the share count and, for the last viewer, one hidden node's slot.

**Change**
The design is `.agents/tasks/cow-per-node-lock/DESIGN.md`. Two rules in it were wrong or missing, and are settled here:

- Two siblings that die at once would each have locked the other first. They are locked by lock order, and at equal order by address.
- A node under a parent that is not hidden (only tests make one) needs an order below its parent with room between: `order_below()`.

**Reference**
Zircon `VmCowPages`: a `Mutex` per node with `VmLockNestable`, `LockedPtr`, and the lock order in `vm_cow_pages.h`.

**Verification**
- `boot_check.py`: dbg PASS (46 passed, 5 skipped), rel PASS (44 passed, 8 skipped, 7/7 required), host tests 186 passed.
- `ktest all` (dbg): 111 ran, 93 passed, 17 skipped, 1 failed, the known `PmNode.LowZonesKeepAReserve`.
- `ktest all` with `lockdep_enable=true`: 111 ran, 94 passed, 17 skipped, 0 failed, no lockdep report. The first run reported 28: five test files took an object's lock with no order, and `order_below()` did not exist yet.

**Deliberately not done**
No test makes two siblings die at once on purpose; `smp-clone-lifecycle` of `cowclone.bench` is the only load on that path.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why can the last viewer's page not move while the hidden node's lock is let go, except downwards?
- Why must a sibling be locked before the parent, and what makes two dying siblings agree on which is first?
- What would go wrong if a walk let go of a node before it locked that node's parent?

## A run of COW lookups locks each ancestor once, on `perf/cow-per-node` (2026-12-14)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp`, `vm_cow_pages.cpp` — `LockedPath`; `maybe_pages()`, `maybe_pages_matching()` and `find_block_locked()` look up through it

**Symptom**
A read fault on a page shared through a hidden node took about 2 ms while another CPU cloned in the same tree, and 14 us with nobody cloning at 4 CPUs.

**Cause**
Each neighbouring page of a fault was looked up with `find_content()`, which locks the parent, looks and unlocks: about 17 acquisitions of the hidden node's mutex a fault. A mutex that has a queue hands itself to a sleeper, so every extra acquisition waits for a wake-up.

**Change**
The locks a lookup climbs to are kept until the run ends. They are taken upwards only, which is the order every other walk takes them in, so no new ordering is introduced. The path is strung on the nodes like `LockedChain`, but grows as far as a lookup needs.

**Reference**
Zircon `VmCowPages::LookupCursor` keeps the owner of the current page locked while it hands out the pages that follow.

**Verification**
`ktest all`: 94 passed and the known `PmNode.LowZonesKeepAReserve` failed; with `lockdep_enable=true` 95 passed, 0 failed; no lockdep report there or in `cowclone.bench mixed`. `boot_check.py`: dbg PASS, rel PASS.

**Deliberately not done**
A read fault still locks the hidden node twice, once for its own page and once for the run.

**How it was found**
`cowclone.bench mixed`, then a build that mapped one page instead of sixteen above a hidden node.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why can the path keep a node locked and still take its parent's lock afterwards, but not a child's?
- What keeps the parent pointer of a node in the path from changing?
- Why did 17 short holds cost far more than one hold of the same total length?

## The lowmem reserve is checked against the page counts it was made from (2026-12-14)

**Files**
- `kernel/mm/include/ours/mm/pm_zone.hpp`, `kernel/mm/pm_zone.cpp` — `PmZone::scaled_frames()`
- `kernel/tests/pm_node_test.cpp` — `PmNode.LowZonesKeepAReserve`

**Symptom**
`PmNode.LowZonesKeepAReserve` failed on some machines and passed on others of the same source: at 2 CPUs `kept 477, above 122380, want 478`, and it passed at 4 and 8.

**Cause**
The reserve table is made once at boot from each zone's managed frames. `unwire_frame()` later gives the `.init` sections to the buddy, which raises the managed count, and the test divided the current count by 256. It failed when the 33 frames that came back carried the quotient past a whole number: at 4 CPUs the count stayed 4 frames short of it, so the result moved with the CPU count and the size of the kernel.

**Change**
The zone records the count its watermarks and reserve were made from, `scaled_frames()`, and the test checks the table against that. The table is still not recomputed, which `init_pmm()` records as deliberate.

**Reference**
Linux `setup_per_zone_lowmem_reserve()`, which is likewise not run again when the init sections are freed.

**Verification**
`ktest all`: `failed=0` at 4 and 8 CPUs and on the four-node machine, and `PmNode.LowZonesKeepAReserve` passes at 2 CPUs, where it failed before. A one-CPU boot does not finish (`docs/repairs/261030/kernel-time.md`). Two other tests fail at 2 CPUs and are recorded in `docs/repairs`.

**Deliberately not done**
The watermarks and the reserve are not recomputed when frames come back.

**How it was found**
Recorded as a repair item on 2026-12-14; diagnosed by logging the first mismatch at 1, 2, 4 and 8 CPUs.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Which frames raise a zone's managed count after boot, and who calls for it?
- Why did the failure depend on the number of CPUs?
- Who would notice if the watermarks stayed at their boot values while much more memory came back?
