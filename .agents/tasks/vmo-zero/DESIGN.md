# vmo-zero: make a range of a VMO read zero, clones included

**Date**: 2026-12-21
**Status**: Implemented

## Problem

`vmo_op_range(VmoOp::Zero)` is in the ABI and answers `NotSupported`
(`kernel/object/vmo_dispatcher.cpp`, `op_range()`). `Decommit` refuses a node
with a parent, so a cloned VMO has no way to zero a range but to write zeros
into it, which commits a page for every page of the range.

## Goals and non-goals

Callers: a ring-3 holder of a VMO handle with Write. After `Ok`:

- the range reads zero through this VMO, its slices and its mappings;
- a clone made before the call reads what it read before;
- no page is committed to hold zeros that a marker or a hole can say.

It is a write of zeros made cheaper, so a call that fails may leave a prefix
zeroed, and calling again is safe.

Not a goal: `Commit`; a source-backed VMO (see Decisions); physical VMOs,
which keep the `VmObject` default, `NotSupported`.

## Design

### Objects

| Object | Owns here | Never |
|---|---|---|
| `VmoDispatcher` | routing the op to the VMO | range arithmetic |
| `VmObjectPaged` | range check, the slice window, splitting off partial pages | touching the page list |
| `VmCowPages` | what each slot reads as; no mapping reaches a freed frame | knowing which object asked |

No new object. `VmObject::zero(offset, size)` is new, `NotSupported` by
default.

### States and operations

One row per state of a slot as this node sees it.

| Slot | Whole page | Part of a page |
|---|---|---|
| own page, not pinned | free it; a marker stays if an ancestor's page would show, else empty | zero the bytes |
| own page, pinned, or the node is `Flags::Pinned` | zero the bytes, keep the frame and its entries | zero the bytes |
| own zero marker or interval | nothing | nothing |
| empty, an ancestor's page shows | add a marker | `cow_page()`, then zero the bytes |
| empty, nothing shows | nothing | nothing |
| empty in a source-backed node | cannot happen: refused at entry | the same |
| node is hidden | cannot happen: no object views one | the same |

A whole page reduces to one question, asked per slot: would an empty slot
read zero here? `shows_ancestor_page_locked()` answers it, as
`take_pages_locked()` already uses it. `Decommit` is the case where the answer
is yes for every slot.

A pinned page is always an own page: a pin commits first. A source-backed
node has no parent and is never cloned (`create_clone_locked()` refuses it),
so "source" and "ancestor" never meet.

Arguments, in order: `OutOfRange` past the size; a size of 0 is `Ok`;
`NotSupported` for a source-backed node. Any byte range is allowed.

### Concurrency

The system call's thread holds the node's lock (a mutex) from the size check
to the last slot, and takes ancestors bottom-up through `find_above()`. It
never drops it: partial pages are copied with no page request, as
`take_pages_locked()` does, so memory shortage is `OutOfMem`, not a wait. So
no other operation on this VMO sees the range half zeroed.

| Against | Outcome |
|---|---|
| fault or `write()` | before or after the whole call, by the lock |
| `create_clone()` | the clone sees all of the range old or all of it zero |
| `resize()` | the size is read under the same lock |
| pin | pin takes the lock: it comes first and the page is zeroed in place, or after and pins what is there |
| reclaim, dedup | both recheck the slot under the lock |

Before a slot changes its frame, its entries are removed and the TLBs flushed
(`range_change_locked(..., RangeOp::Unmap)`), over the runs that change only:
a page zeroed in place keeps its entries, since a pinned VMO's mappings may
be wired.

### Failure

| Step that can fail | State left |
|---|---|
| copying a partial page (`OutOfMem`) | head done or nothing done; rows of the table |
| growing the page list for a marker (`OutOfMem`) | slots before are zero, the rest untouched |

Replacing an own page by a marker allocates nothing
(`replace_page_with_zero_marker()`), so only empty slots under an ancestor's
page can fail. Both leftovers are states of the table. Entries removed for a
slot that then did not change are faulted back in.

## Alternatives considered

**Compose from `take_pages_locked()`**: take the range into a splice list and
drop the list, then zero the partial pages. It reuses a tested path that
already leaves a range reading zero with markers where needed.

| | Per-slot walk (recommended) | Take and drop |
|---|---|---|
| plain VMO | as `Decommit` | allocates a list, then frees |
| clone | a marker per page an ancestor shows | copies each such page, to free it |
| pinned page | zeroed in place | `BadState` |
| new code | one walk in `VmCowPages` | little |

Take and drop spends memory on exactly the case `Zero` exists for.

**Write zeros and let `dedup_zero_page()` collect them**: commits every page
first, and depends on the reclaimer running.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Pinned pages | zero in place; `BadState` as `Decommit` | in place: a write is allowed there | — | in place, 2026-12-21 |
| Unaligned range | allow; `InvArgs` as `Decommit` | allow: it is a write of zeros | — | allow, 2026-12-21 |
| Source-backed VMO | `NotSupported`; markers now | `NotSupported`: there is no write-back to say what a marker means to the pager | — | `NotSupported`, 2026-12-21 |

## Testing and verification

- `kernel/tests/vmo_zero_test.cpp`, after `vmo_decommit_test.cpp`: one test a
  row of the state table, a clone made before the call, a slice, a mapping
  read back, a pinned page keeping its frame, committed pages counted before
  and after.
- `system/app/shell/shell_tests.cpp` asserts `NotSupported` for `Zero` today
  and changes with it.
- Both images boot (`verify`).

## Open questions

- Zircon: its documentation says `ZX_VMO_OP_ZERO` is equivalent to writing
  zeros and needs Write. Its source was not read, so what it does for pinned
  pages, unaligned ranges and pager VMOs is unverified.
- Whether a wired kernel mapping can cover a VMO that is not pinned.
  `Decommit` unmaps such a range today, so the question is not new here.
