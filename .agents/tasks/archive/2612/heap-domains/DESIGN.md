# heap-domains: one heap in the physmap, and vmalloc asked for by name

**Date**: 2026-12-31
**Status**: Implemented

## Problem

Ticket T-0067, and T-0042 under it. Three faults had one cause: who serves an allocation was decided behind the caller's back.

- `heap::kmalloc()` turned "no node named" into the current node before it asked the object cache. The cache serves a request from the CPU's own objects only when no node is named, so no kmalloc ever took that path.
- `operator new` went to vmalloc above 4096 bytes. vmalloc takes a mutex and shoots down TLBs, so `new u8[8192]` was fatal with interrupts off or a spin lock held, and nothing in the source said so.
- A type aligned to more than 8 bytes lost its alignment without a word, because the placement forms had no `align_val_t` overload.

vmalloc also kept a table of 256 entries beside the address window that already recorded the same buffers.

## Goals and non-goals

- `new` and kmalloc take no sleeping lock at any size they serve, and honour alignment and `Gaf::Zero`.
- vmalloc is reached only by name, and its memory has an owner.
- Not a goal: containers that take raw storage (T-0068), or a change to how the object cache refills.

## Design

| Request | Served by | Aligned to | Freed by |
|---|---|---|---|
| up to 4096 bytes | size class of the object cache | size rounded to a power of two | head frame is `Role::Slab`: its cache |
| up to `PAGE_SIZE << MAX_FRAME_ORDER` (4 MiB) | one block of the page allocator | the block's size | head frame is `Role::Heap`: the page allocator, whole |
| above that | nobody: null | - | - |
| `heap::vmalloc()` | pages anywhere, mapped in the vmalloc window | a page | `VmBuffer`'s destructor |

`heap::allocate_raw(bytes, align, gaf, nid)` is `kmalloc(max(bytes, align))`, since every block is aligned to its own size. Every `operator new` is a call to it and every `operator delete` a call to `deallocate_raw()`.

Locks: a kmalloc takes the CPU cache's local lock, then the node's spin lock, then the zone's, all with interrupts off. vmalloc takes the address space's mutex.

A buffer of vmalloc is a sub-area of `WINDOW`, one page longer than what is mapped in it. `WINDOW`'s own set of children is the only record of what is live.

| State of a `VmBuffer` | `bytes()` | moved from | assigned to | destroyed |
|---|---|---|---|---|
| owns | its memory | becomes empty | gives its memory back first | gives its memory back |
| empty | empty span | stays empty | takes the other's | nothing |

Failure: each step of `vmalloc()` undoes those before it by leaving scope, except the sub-area, which is destroyed by hand before the `none` is returned.

## Alternatives considered

- Keep the routing and have `new` refuse a caller that cannot sleep. It only moves the failure to run time.
- An alignment argument down to the object cache. Power-of-two classes already have it.
- Let a slab refill follow the thread's placement policy, as the ticket describes. The code does not do that, and a CPU's slab serves every thread of that CPU, so one thread's policy should not choose its node. Large blocks are one thread's, and there the policy applies.

## Decisions

None beyond the ticket, which the user confirmed.

## Testing and verification

`kernel/tests/heap_test.cpp`, suite `Heap`, and one death test for the guard page.

## Open questions

None.
