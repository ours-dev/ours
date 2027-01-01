# zone-stock: a zone's per-CPU caches are part of its stock

**Date**: 2027-01-01
**Status**: Implemented

T-0074, with T-0055 and T-0056.

## Problem

A zone keeps free frames in two places: its buddy, and a cache on each CPU. Its parts disagree on which of them count.

| Who asks | Counts | What goes wrong |
|---|---|---|
| `PmZone::admits()` | buddy | refuses while the caches hold the margin |
| the gate, the watchdog | buddy and caches | stay open and quiet while every zone refuses: a waiter sleeps with no wake due (T-0055) |
| `PmNode::alloc_frames()` | buddy, ahead of the cache | fails with a frame ready on this CPU |
| a drain | nothing | takes the zone over Low and drops the answer: no wake (T-0056) |

## Goals and non-goals

- Every part of the PMM that asks how much a zone has gets answers that cannot contradict each other.
- A frame that is free can be had by whoever may have it, whichever CPU's cache holds it.
- No return of frames can leave a waiter asleep.
- Not a goal: the sizes of the caches, and the free-memory gate's levels.

## Design

**One count.** A zone's stock is its buddy's frames and its caches'. A zone that admits a request by the buddy's count alone admits it by the whole count too, so the walk asks the cheap question first. Only when that refuses does it add the caches up.

**What the caches hold can be had.** When the whole count admits what the buddy's does not, `PmZone::alloc_cached()` gets the block:

| Step | When |
|---|---|
| a block of the order from this CPU's cache | always |
| this CPU's cache back into the buddy, and ask again | the caller may not block |
| every CPU's cache back into the buddy, and ask again | the caller may block: an interrupt to every CPU online (`IpiService::sync_exec()`) |

**Why a waiter is always woken.** Say a waiting request is refused by every zone. Each was refused by its whole count, or its caches were given back first. In the first case the zone holds its floor or less. In the second, either the return took the zone over Low, which left a wake behind, or others took the frames, and it holds its floor or less. If every zone holds its floor or less, free memory is below the delay level (`zone_floor_frame_count()`), and the watchdog is signalled as the run ends.

**One door to the buddy.** Every change of the buddy's count goes through `PmZone::with_stock()`. It reads the count as it takes the zone lock and as it lets go. If the zone admits a frame at Low only afterwards, it wakes a waiter, after the lock. Nothing is answered upwards, so nothing can be dropped.

**No frame is cached behind a refusal's back.** A CPU may find the zone above its floor, then put the frame in its cache after another CPU has taken the zone to the floor: a frame that woke nobody. It decides and caches with interrupts off. A drain of every CPU is an interrupt, so it comes either after the frame is in, and gives it back, or before the decision, which then sees the floor. Each refusal at Low is marked on the node, and the reclaimer takes the marks first and drains next (`PmNode::take_short_zones()`, `drain_short_zones()`), so a drain follows every mark.

**A cached frame has a role.** `Role::PmmCache`, written by `FramePcpuCache` alone. The buddy does not merge with it, it cannot be pinned, and a second free of it is caught.

**The PMM calls nobody up.** `set_reclaim_signal()` takes the reclaimer's event, once, for good.

**Locks.** Zone lock → CPU cache (interrupts off). `FrameWaiters` is signalled with neither. A drain of every CPU holds no spin lock and has interrupts on.

## Alternatives considered

- A counter of cached frames on the zone, as the ticket asks (D1).
- The gate and the watchdog count the buddy alone (D2).
- A lock in each CPU's cache, so that another CPU can take from it (D3).

## Decisions

- D1. The caches are added up, not counted in a shared word. The ticket asks for a counter on the zone that is written on refills and drains. Pops and frees between those move what the cache holds, so that counter would be wrong by up to a cache per CPU. The caches' own counts are exact and are read only when the buddy refuses.
- D2. The buddy's count alone is not the one count, though it would close T-0055 too: 64 frames freed on one CPU would be invisible to the watchdog, which was a failure once (2026-12-04).
- D3. An IPI, not a lock in each cache: a lock would cost the fast path an atomic instruction. Only a request that may block, and that the caches can serve, sends one. It goes to every CPU online, not to those whose count is not zero: the count of a CPU that is caching a frame at that moment may still read zero.
- D4. The reclaimer gives back the caches of the zones marked short, after it takes the marks and before it reads how short the zones are. This is for the requests that cannot block, which cannot send the IPI.
- D5. The reclaimer's event is registered once and never taken back, so no CPU can signal an event that has gone. That was the fault of the registration removed on 2026-11-28.
- D6. `Gaf::CanBlock` is checked where it is used: a request that carries it comes with interrupts on and no spin lock held. This is what the flag said before; one test broke it. A CPU that is alone is let off, as the boot allocates with interrupts off.

## Testing and verification

In-kernel tests in `PmNode`: this CPU's cache at Low, another CPU's cache at Low, a waiting request with the gate open, a drain over Low, the zones marked short, the role of a cached frame. Then the full matrix, with `numa`.

## Open questions

None.
