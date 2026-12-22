# vmo-resize: let a VMO made Resizable grow and shrink with `vmo_set_size`

**Date**: 2026-12-15
**Status**: Proposed

## Problem
`VmoOptions::Resizable` is recognised and answered NotSupported, and `VmObjectPaged::m_size` is `const`, so a program cannot change the size of a VMO it made. A buffer that grows (a stack, a heap arena, a log) has to map the largest size it may ever need. The userspace design lists `vmo_set_size` next to `vmo_op_range` (`docs/design/260923/userspace-interface.md`, section 2.3). The size is read with no lock in six places (`vmo_get_size`, `VmoDispatcher::read_user` and `write_user`, `VmArea::map`, `VmaDispatcher`'s range check, `ProcessDispatcher`'s read of another process's memory, and `VmCowPages::create_child` on its parent), each of which assumes it never changes.

## Goals and non-goals
- Goal: `VmObject::resize(size)` on a VMO made Resizable: growing makes the new tail read zero, shrinking frees the pages of the tail, takes every entry that maps it, and refuses a pinned page.
- Goal: shrinking and growing again never brings back what the tail held.
- Goal: a program reaches it through `vmo_set_size`, and `vmo_create` accepts `Resizable`.
- Non-goal: a resizable child, a child or slice of a resizable VMO, a resizable pager VMO, and Zircon's `ZX_VMO_UNBOUNDED`.

## Design
- `VmObjectPaged::m_size` becomes `std::atomic<usize>`, written only under the node's lock and read with a relaxed load. A read without the lock is a snapshot that may be stale the moment it is made; every operation that changes memory (commit, decommit, pin, a fault's cursor, read and write) checks the range again under the lock, as they do today.
- A resizable VMO is a node with no parent, no page source and no children, and it has exactly one view. `create_clone()` and `create_slice()` of a resizable VMO answer NotSupported, and `vmo_create_child(Resizable)` stays NotSupported, so no other object ever sees its size, and the tree is the one decommit already handles.
- `VmCowPages::resize_locked(new_size)`, with `new_size` rounded up to a page by the caller. Growing sets `m_size` and the view's size. Shrinking, in this order so that it can still fail cleanly: BadState if a page of the tail is pinned; clear the zero markers and intervals of the tail (the one step that can run out of memory, and it leaves the list unchanged when it does); unmap the tail from every mapping, flushing the TLBs; free the tail's pages; then set the sizes.
- A mapping over a tail that was cut keeps its range. Its entries in the tail are gone, and a fault there answers OutOfRange from the cursor's range check, so the program gets a fault exception, as it does for any address with nothing behind it.
- `vmo_set_size(vmo, size)` needs Write on the handle (BadHandle, BadType and AccessDenied first), answers NotSupported for a VMO that was not made Resizable, OutOfRange past the largest size a VMO can have, and BadState for a pinned page in a cut tail.

## Alternatives considered
- `size()` takes the node lock: no stale value, but every `vmo_get_size` and every mapping takes the lock the fault path runs under.
- `m_size` stays `const` for fixed objects and only a resizable object reads it under the lock: no cost to the existing objects, but two ways to ask the size, and a caller that picks the wrong one is a race nobody sees.
- Children and slices of a resizable VMO: each one needs its parent limit and its window cut when the parent shrinks, and the hidden node's pages and pins cut with them. Zircon does not do it.
- Refusing a shrink while a mapping reaches into the tail: needs a count of mappings per range, and a program that maps the maximum size and resizes the VMO under it could then never shrink.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| How `size()` is read | Under the lock; atomic, read without it; two paths | Atomic, read without the lock | None | Atomic, 2026-12-15 |
| Which tree a resizable VMO may have | None below or above it; children allowed | None below or above it | None | None below or above it, 2026-12-15 |
| A shrink under existing mappings | Keep the mappings and fail faults in the tail; refuse while mapped | Keep them and fail the faults | None | Open: taken as recommended, to be confirmed |

## Testing and verification
- A ktest for each answer: a grown tail reads zero, a shrunk tail frees its pages (`committed_pages()`), no entry survives over it, a regrown tail reads zero and not what it held, BadState on a pin in the tail (and nothing freed), NotSupported on a VMO that was not made Resizable, clone and slice of a resizable VMO refused, and rounding up to a page.
- The same on several CPUs: a thread resizes while the others fault and read the whole range, and every word read is zero or what its page's writer wrote, with a fault past the end answered OutOfRange and never a panic.
- `vmo_set_size` from a user program once the call is in.

## Open questions
- None.
