# vec-raw-storage: a Vec holds the elements it has, and raw storage past them

**Date**: 2026-12-31
**Status**: Implemented

## Problem

Ticket T-0068. `ustl::collections::Vec` took its storage as an array of living objects, `new T[n]()`, and never ended one before the whole array went. So:

- `pop_back()`, `clear()` and shrinking only lowered the size. A `Box` or an `Arc` in a removed element kept what it owned until the vector reallocated or died.
- every element type needed a default constructor, and the slots past the size were objects nobody had added.
- an array of a type with a destructor carried a one-word count in front, which moved 64 handles from a 512-byte object to a 1024-byte one.
- the allocator was a static function with no arguments, so no caller could say how to allocate.

`io::CircularBuffer` kept its slots the same way.

## Goals and non-goals

- Exactly the elements `[0, size())` exist, each constructed once and destroyed when it is removed.
- What can run out of memory says so in its name and answers a `Result`; on an error nothing has changed.
- A kernel caller can give allocation flags.
- Not a goal: a resize that leaves trivial elements uninitialised (`docs/repairs/261005/object.md` item 1).

## Design

| Operation | Constructed | Moved | Destroyed |
|---|---|---|---|
| `try_reserve(n)`, n above the capacity | 0 | size | size, in the old storage |
| `try_emplace_back()`, `try_push_back()`, room left | 1 | 0 | 0 |
| the same, full | 1, in the new storage first | size | size |
| `try_resize(n)`, longer | n - size | size if it reallocates | as many as moved |
| `try_resize(n)`, shorter | 0 | 0 | size - n |
| `pop_back()` | 0 | 0 | 1, or 0 when empty |
| `erase(first, last)` | 0 | by assignment, those after `last` | last - first |
| `clear()` | 0 | 0 | size |
| move of the vector | 0 | 0 | what the target held |
| any of them, out of memory | 0 | 0 | 0 |

- The element is constructed in the new storage before the others move, so `vec.try_push_back(vec[0])` on a full vector reads a living object.
- The size drops before the removed elements' destructors run, so a destructor that looks at the vector does not find them.
- `AllocatorFor<A, T, Hints...>` is the protocol `BTree` and `RadixTree` already used: `try_allocate(n, hints...)` and `deallocate(p, n)`, `noexcept`, raw storage. The growing operations pass their trailing arguments on as hints. An allocator with no state takes no room in the vector.
- `ktl::Allocator` is that over `heap::allocate_raw()`, with one hint, the `Gaf`, which is `ALLOC_KERNEL` if not given. Alignment is the heap's.

Locks: none. The vector is its owner's to guard, and under `mm::ALLOC_ATOMIC` its allocation takes only what an interrupt handler may take.

## Alternatives considered

- Flags on `try_emplace_back()`. They could not be told from the element's own arguments; `try_reserve(n, flags)` first does it.
- Keep `push_back()` and the rest beside the `try_` names. Two names for one thing.
- Reset a removed element to `T{}`. It keeps the default constructor and the objects nobody added.

## Decisions

None beyond the ticket, which the user confirmed.

## Testing and verification

`system/lib/ustl/test/vec_test.cpp` and `circular_buffer_test.cpp` on the host, `kernel/tests/ktl_vec_test.cpp`, suite `KtlVec`.

## Open questions

None.
