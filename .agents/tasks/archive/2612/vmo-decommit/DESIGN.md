# vmo-decommit: give a VMO's pages back with `vmo_op_range(Decommit)`

**Date**: 2026-12-15
**Status**: Proposed

## Problem
`VmObjectPaged::decommit()` answers `Unimplemented` and no system call reaches it, so a program cannot return memory to the kernel while it keeps the VMO: the userspace design names `vmo_op_range(Decommit)` as what malloc frees with (`docs/design/260923/userspace-interface.md`, section 2.3). The per-node COW locks are merged, so this is the first operation written on them that removes pages from a node.

## Goals and non-goals
- Goal: `decommit(offset, size)` frees the pages of the range, leaves it reading zero, and removes every entry that maps them, under the node's lock.
- Goal: a user program reaches it through `vmo_op_range`.
- Non-goal: `Commit` and `Zero` of `vmo_op_range`, a decommit of a node with a parent or a page source, and resize (the next task).

## Design
Counterpart: Zircon `VmCowPages::DecommitRange()` (`kernel/vm/vm_cow_pages.cc:4086`) and `UnmapAndFreePagesLocked()` (`:4115`).

`VmCowPages::decommit_locked(offset, len)`, under the node's lock, in this order:

1. NotSupported for a node with a parent (a hole in it reads what is above, not zero) or with a page source (its pages are the source's content).
2. BadState for a permanently pinned node, or a counted pin on any page of the range: a device holds that frame's address.
3. `range_change_locked(Unmap)`: the entries of every mapping of every object over the node go, and the TLBs are flushed, before a frame is freed.
4. Every page slot of the range gives up its page, which leaves the queue and goes back to the allocator. Zero markers and zero intervals stay: with no parent above them they read zero, as an empty slot does.

A clone gives the cloned object a hidden parent, so decommit of a cloned VMO is NotSupported. The hidden node itself is no object's. The zero of a range that has a parent is the `Zero` operation, which needs markers and is not built.

`VmObjectPaged::decommit()` checks the range against the object's window (OutOfRange, an empty range is Ok, a range not page aligned is InvArgs), then asks the node for the window's bytes. Slices here are windows over the same node, so a slice is not refused as Zircon's is (its slices are child nodes with a parent): a decommit through one frees the pages of its window, which a write of zeros through it could do too.

`VmObject::decommit()`, the default, answers NotSupported rather than Unimplemented: a physical VMO never supports it.

## Alternatives considered
- Decommit of a node with a parent, by replacing pages with zero markers: works after a clone and reads zero, but needs the hidden node's page ownership rules and overlaps `Zero`. Rejected for now by the user, 2026-12-15.
- Leaving zero markers in the range: kept, since they cost no frame.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Which nodes may be decommitted | Zircon's rule; also nodes with a parent | Zircon's rule | None | Zircon's rule, 2026-12-15 |
| A decommit through a slice | Refuse it; free its window | Free its window, since our slice is a window over the same node and the effect is a write of zeros | None | Open: taken as recommended, to be confirmed |
| The arguments of `vmo_op_range` | The design's six, with `buffer` and `buffer_size`; four, without them | Four: no operation built uses a buffer, and the generator cannot declare one without a direction | None | Open: taken as recommended, to be confirmed |

## Testing and verification
- A ktest for each answer: Ok with the range reading zero afterwards and the frames back, an entry that maps a freed page gone, a slice's window, InvArgs, OutOfRange, an empty range, BadState on a pin, NotSupported on a clone and on a pager object.
- The same on two CPUs: one decommits and writes the range again while another faults it, and every page it reads is zero or what it wrote.
- `vmo_op_range` from a user program once the call is in.

## Open questions
- Freeing page by page under the lock is the simple form; a batched removal waits for a measurement.
