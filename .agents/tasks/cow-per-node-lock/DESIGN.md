# cow-per-node-lock: one lock per VmCowPages node, the hidden node's lock held only for the copy

**Date**: 2026-12-14
**Status**: Proposed

## Problem

Every node of a copy-on-write tree shares one mutex (`HierarchyState`), so four CPUs faulting on four leaves of one origin serialize completely: `smp-clone-shared-fault-64` costs about 460,000 ns a round against about 143,000 ns when the same four CPUs work on four private trees (`docs/perf/261207/cow-per-node-lock.md`). The same report measured what a per-node lock can save, and that depends on what the hidden node's lock is held across:

| The hidden node's lock is held for | Time under it, per round | At most, against the shared case |
|---|---|---|
| the lookup, the copy and the share-count drop only | 125,000 to 131,000 ns | 3.2 to 3.3 times (the lock does not bind) |
| all of `cow_page()` | 261,000 to 268,000 ns | 1.76 times |

The user chose the first row on 2026-12-14. This document says how the code gets there: which lock protects which field, the order locks are taken in, and what each cross-node function holds.

## Goals and non-goals

Goals:

- A fault on a leaf takes the leaf's lock, and a hidden ancestor's lock only for the copy section (below). Two leaves under one hidden node run everything else in parallel.
- Lock order is checked by lockdep (`ValidationOptions::Nestable`, `LockOrder`) in the builds that have it, and is by construction deadlock free in the builds that do not.
- No change to what the tree does: the same pages, the same share counts, the same results.

Non-goals:

- Lock-free lookups, a reader-writer lock on hidden nodes, or batching of faults. Each is a separate performance item to be measured.
- Making `smp-clone-private-read-256` and `smp-clone-lifecycle` scale. They are serial too, but their ceiling is not measured.
- Pages with a page source, which cannot be cloned yet (`create_child()` refuses them).

## Design

### What each lock protects

| Field | Protected by | Read under |
|---|---|---|
| `m_pages`, `m_children`, `m_representative`, the mappings of its views (`VmObject::lock()`) | the node's own lock | the node's own lock |
| `share_count` of a page in a hidden node | the hidden node's lock | the same |
| `m_parent`, `m_parent_offset`, `m_parent_limit` | written with the node's, its old parent's and its new parent's locks all held | the node's own lock, or its parent's |
| the node's page-queue entries (owner, index) | the page-queue lock, and the owner's lock for a change of owner | the page-queue lock |

The last two rows of the second column are what makes a walk safe: a node cannot get a new parent while its own lock is held, and a node a parent's lock is held for cannot lose that parent.

### The one rule that makes a walk up cheap: a viewer's page stays

A node that holds its own lock and sees a page of a hidden ancestor is one of that page's viewers (`share_count` counts the others). Nobody frees or moves the page out of the ancestor while a viewer exists, except by merging the ancestor into a child (`merge_into_only_child_locked()`), which moves it to a node that is still above or equal to the viewer. So the `VmPage *` found stays valid for as long as the viewer holds its own lock, but the node that holds it can change, so the owner is found again, never kept past the release of the owner's lock.

### Order

Locks are taken lowest first, and a node's lock is lower than its parent's, so a thread always goes up a chain, never down. The numbers are Zircon's (`vm_cow_pages.h:1601-1646`):

| Node | Order |
|---|---|
| root hidden node | `UINT64_MAX - 3` |
| a hidden node under a hidden node | parent's order minus 3 |
| first visible anonymous node (every leaf) | `UINT64_MAX / 2` |
| a new node, taken while its chain is held (until it is linked) | the highest order held plus 1, and plus 2 for a second one |

No function below holds two siblings, so equal orders never meet. Every guard on a node's lock passes an order, also where only that lock is taken: lockdep allows no second lock of a class under one taken without an order (`check_same_class()`), and a fault takes an ancestor under the lock the mapping took. So `VmObject` gets `lock_order()` beside `lock()` (1 for an object that is not paged), and about 15 guards in `vm_mapping.cpp`, `vm_object_paged.cpp` and `vmo_snapshot_test.cpp` pass it.

### What each function holds

| Function | Holds | How |
|---|---|---|
| `find_content()` (every read of an ancestor) | the node's own lock, and one ancestor at a time | hand over hand: lock the parent, read the slot and the limits, lock the next, release the first |
| `cow_page()` | the node's own lock; the ancestor X for the copy section only | three steps, below |
| `add_zero_marker_locked()`, `stop_viewing_locked()` | the node's own lock; X to drop a share | X is found again |
| `take_pages_locked()` | the node's own lock; X per page that is not its own | as `cow_page()` |
| `shows_ancestor_page_locked()`, `find_block_locked()`, `Cursor::maybe_*` | the node's own lock; one ancestor at a time | reads only |
| `create_clone_locked()` | the node, then every ancestor up to the top, then the new nodes at gap orders | the shares of every visible page of every ancestor are changed, and a page is shadowed by a node between, so the whole chain is read at once |
| `maybe_dead_transition()` / `release_viewed_pages_locked()` | the sibling if a merge follows, the node, then the whole chain above it | the same reason; see "Death" |
| `create_child()` | the new child, then its parent | the parent's list changes |
| `reclaim_page()`, `dedup_zero_page()` | the page's owner only | a hidden node's page is never reclaimed |

### The fault, and what is under the hidden node's lock

`cow_page()` was one function under the one lock: find, allocate, copy, insert, file, unmap, drop a share. Its order is now the one the per-node lock needs, and only one part of it is under the ancestor's lock:

1. Under the node's lock, walk up hand over hand to the node X that holds the page and lock X. If the page is the last viewer's (`share_count == 0`), take it now, still under X (it moves into the node, no copy), and stop. Otherwise unlock X.
2. Under the node's lock only: allocate a frame, insert it (the last step that can fail), and unmap the node's mappings of the offset.
3. Walk to X again and lock it: the copy section. `memcpy`, then `stop_viewing_locked()`, which drops a share, or frees the page if the others have left meanwhile. Unlock X and file the new frame.

The unmap comes before the share is given up: from then on the last viewer may take the old frame and write it, and an entry of this node still pointing at it would show that write. The insert comes before the copy so that nothing can fail once the share is gone.

The walk is done twice for a fault that copies, which the measurement says is under 1% of a round each. Two leaves of one hidden node, one offset, then run like this:

| Time | Leaf 1 | Leaf 2 | Lock of H |
|---|---|---|---|
| 1 | locks itself; finds the page, 2 viewers | locks itself; finds the page, 2 viewers | each for a moment |
| 2 | allocates, inserts, unmaps | allocates, inserts, unmaps | free |
| 3 | copies, drops the share (now 1 viewer) | waits | leaf 1 |
| 4 | files the frame | finds the page again, copies, is the last viewer: frees H's page | leaf 2 |

The copy at time 4 is one more than a take would have cost, and is paid only when the last two viewers race. Going back to step 1 to take the page instead would need the frame taken out again; that is not worth the path.

### Death

A node no longer dies when its last reference goes. It dies, and gives back everything it holds, when nothing can reach it: no view and no child. Its memory is freed later, with the last reference. This is Zircon's `VmCowPages::MaybeDeadTransition()`, chosen by decision 2.

| `LifeCycle` | Meaning |
|---|---|
| `Init` | an ordinary node that no view has been attached to; only a destructor ends it |
| `Alive` | it has had a view, or it is hidden |
| `Dying` | one thread is taking it out of the tree; nobody else may start |
| `Dead` | off its parent's list, holding no page and no parent |

`maybe_dead_transition()` acts on an `Alive` node with no view and no child. `~VmObjectPaged` calls it after detaching. It closes the page source with no lock held, then under the lock releases the pages the node alone viewed, leaves the parent's list, merges a hidden parent left with one child, and moves its own pages out to be freed after the lock. It returns the parent reference it held, and the caller runs `maybe_dead_transition()` on that in a loop: a chain of dying ancestors is a loop on the kernel stack, not destructors inside destructors. The destructor runs the same transition on a node that never had one (made and dropped, or a test's).

The node stays on `SOURCE_COW_LIST` until the destructor, since the harvest walk holds a reference and steps on from the node it holds.

With one lock per node the transition takes what `release_viewed_pages_locked()` and the merge need: the node, its whole chain, and for a merge the sibling. The sibling has the node's own order and a lower one than the parent, so, as in Zircon's loop: read the sibling under the parent's lock and take a reference, drop every lock, lock the two of them by lock order and, at equal order, by address (the second at the first's order plus 1), since two siblings can die at once, then the chain; check that both still have that parent and that it has two children, and start again if not. `Arc::try_adopt()` on a sibling fails only for a node that is being destroyed without having died first (`Init`), which leaves the list as soon as it gets the parent's lock; the loop tries again.

### The lock itself

`m_lock` stops being a reference to the tree's mutex and becomes the node's own `lockdep::Lock<sync::Mutex>` of a class marked `Nestable`. `VmObject::lock()` keeps returning `m_cow_pages->lock()` (now with `lock_order()` beside it), so a view's mapping list is guarded by its node's lock, as before; the reference a `VmObject` keeps stays valid because a `VmObjectPaged` never changes its node. `HierarchyState`, `m_hierarchy` and the argument that passes one are deleted. The order a node takes is a field `m_lock_order`, set at construction.

## Alternatives considered

- Hold the hidden node's lock across all of `cow_page()`: 1.76 times at most, against 3.2. Rejected by the user's decision 1.
- A reader-writer lock per tree and the leaf's mutex, no lock per node (decision 3, open). A fault takes the tree's lock shared and its leaf's mutex; clone, death, merge and take keep the tree's lock exclusive, so their code stays as it is, and there is no same-class nesting, hand-over-hand walk or sibling retry. Copies from one hidden node run in parallel, where a lock per node serializes them (32% of a fault on QEMU, so about three at a time). It needs `share_count` to be atomic, and a last viewer must empty its slot without `VmPageList::remove_page()`, which erases an emptied chunk under other readers. It costs priority inheritance (`sync::RwLock` has no owner to boost, `sync::Mutex` has) and departs from Zircon. An earlier version of this document rejected a reader-writer lock because every copy would need the write lock; that is wrong with an atomic count and a slot-only take.
- Hand over hand for everything, including `create_clone_locked()` and the destructor: a shadow check reads nodes between the leaf and the ancestor while the ancestor's shares change, so a thread that lets go of the nodes in between sees a tree that changed under it.
- The destructor as the death, and the merge a best-effort step after it: smaller, no new state, and only a node being destroyed anyway would make it give up. Rejected by decision 2 for the established design.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| What the hidden node's lock covers | (a) the lookup, copy and share-count drop only; (b) all of `cow_page()` | (a), 3.2 times at most | None | (a), 2026-12-14 |
| Lock granularity | (a) a mutex per node, Zircon's; (b) a reader-writer lock per tree and the leaf's mutex | (b): measured 2026-12-14 at the floor at 4 and 8 CPUs, where (a) is twice the floor at 4 and behind the baseline at 8 (`docs/perf/261214/cow-lock-granularity.md`) | None | (a), 2026-12-14, after the second fault of (a)'s implementation was mended and both were measured again |
| How a node dies | (a) the destructor is the death, the merge a best-effort step after it; (b) Zircon's `maybe_dead_transition()` and `LifeCycle`, the merge never skipped | (a): no new state, and a skipped merge is not a wrong tree | None | (b), 2026-12-14 |

## Testing and verification

- `verify` in both builds, `lockdep_enable=false` and `lockdep_enable=true`: lockdep reports any rise of order that is not allowed, which is how the table above is checked.
- `ktest sel=VmoSnapshot.*`, `PageReclaim.*`, `PageQueues.*`: the existing tests of cloning, taking and reclaiming.
- `cowclone.bench csv samples=25`, as the baseline was taken, to `docs/perf/261207/cow-per-node-lock/stage-1.csv`. `smp-clone-lifecycle` is the stress test of death: four CPUs create and destroy clones of one origin.
- Not verifiable here: that every interleaving of the sibling retry is right. It rests on the argument above and lockdep; the benchmark only runs some of them.

## Open questions

- Does a second walk after the allocation cost anything that shows? The first stage keeps it; a single walk with an early allocation is the next measurement if it does.
