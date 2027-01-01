# kernel-cpp-design-review: PMM: physical half of kernel/mm, kernel/lib/heap, kernel/lib/numa

Read at 90ce712d2. The baseline moved to fd6c86c93 during the review; in this area that adds only four counter lines to `object_cache.cpp`, and line numbers here are those of fd6c86c93. Everything is from reading and grep; nothing was built or run.

## Coverage

- **Read fully** (`kernel/mm`, with headers): `pmm`, `pm_zone`, `pm_frame`, `frame_buddy`, `pm_node`, `pm_node_init`, `init_pmm`, `node_table`, `cpu_node_map`, `object_cache`, `page_queues`, `cpu_local`, `sparse_memmap`, `vflat_memmap`, `memmap`, `memmap_init`, `early_mem`, `physmap`, `types`, `cfg`, `init`, `init_stage`, `alloc_failure`, `page_table_deposits`, `alloc_flags`, `alloc_state`, `priv/{admission,zone_candidates,alloc_request,alloc_policy,pmm}`; all of `kernel/lib/heap`; `kernel/lib/numa` src and include.
- **Read in part**: `memory_reclaimer`, `memory_watchdog` (code, not every doc comment); `page_request.cpp` (the anonymous wait only); `docs/repairs/*/mm.md` (headings, plus the items cited).
- **Skimmed**: `kernel/mm/tests/{admission,frame_buddy,alloc_request}_smoke.cpp`, `smoke_checks.hpp`, `kernel/lib/numa/test/*` (test names only).
- **Not opened**: `kernel/mm/tests/address_smoke.cpp`, the `BUILD.gn` files. `vm_*`, `protection_ranges*`, `stack` belong to the virtual half.

## Shape of the subsystem

- `mm::` entries in `pmm.cpp` are the one pipeline. Each call runs an `AllocationRun`: home, gate, Low pass, Min pass, prepare, one look at pressure.
- `PmNode` walks its zone list; `PmZone` owns a `FrameBuddy` under its lock, the watermarks and the free count. Since 2026-11-29 a per-CPU frame cache (orders 0..3) sits in front of the buddy.
- `FreeMemoryGate`, `MemoryWatchdog` and `MemoryReclaimer` turn the free count into waiting, refusing and reclaiming.
- `PageQueues` (per node, 64 shards) files reclaimable pages by generation. Marking a page accessed is lock-free.
- `MemCache` is the slab: a detached per-CPU free list, then per-node partial lists, then the buddy. `kmalloc` and `vmalloc` sit on top of it and of the VMM.
- Ownership is mostly good. The weak spot is the per-CPU frame cache: it was added after the waiting rules were argued, and two of those rules no longer hold (PMM-1, PMM-2).

### Earlier findings: what is still in the code

| Record | State now |
|---|---|
| mm-oop-review H1, H5, H7, H8, H11, H12, M2 | Fixed |
| M3 (typed bodies) | Mostly fixed; `SlabBody` still has `void *owner/node_cache` (PMM-14) |
| M4 (frame state) | Mostly fixed; `make_block()`, `split()`, `clear_block()` are still public (`pm_frame.hpp:488,499,514`) |
| M5 (narrow interfaces) | Partly: `MemoryReclaimer::take_node_target()` is public, its only outside callers are tests (`memory_reclaimer.hpp:70`, `pm_node_test.cpp:1511,1519`); `AllocRequest::with_nodes()/with_zone_range()` are called only by tests (`alloc_request.hpp:182,193`) |
| M6 (init) | Partly: `PmNode::get_lock()` is still public (`pm_node.hpp:305`); `PmZone::m_canary` and `MemCache::m_canary` are never verified (`pm_zone.hpp:517`, `object_cache.hpp:99`) |
| M8 (dead state) | Left: `MemCache::m_num_objects/m_min_num_objects` written, never read (`object_cache.cpp:790,792`); `num_possible_nodes()` (`node_table.hpp:99`) and `secnum_to_phys()` (`priv/memmap.hpp:36`) uncalled |
| M9 (correctness list) | Fixed, except the zone counters' implicit seq_cst operations |
| pmm-redesign H1, M1 to M10 | All built |
| pmm-redesign minor | Left: per-call sum of the free count (PMM-6), service start copied (PMM-13), swappable admission arguments (PMM-16). "PMM calls the reclaimer singleton" was fixed and has returned (PMM-19) |

## Findings

### PMM-1 [Bug] [High] Frames parked in per-CPU caches can leave a waiting allocation asleep with nothing bound to end its wait

- **Where**: `kernel/mm/pmm.cpp:50-56, 58-69, 215, 581`; `kernel/mm/include/ours/mm/pm_zone.hpp:441-445`; `kernel/mm/memory_watchdog.cpp:46-63, 110-111`.
- **What**: two parts of one rule count free memory differently. A zone refuses by its buddy count alone (`admits()` reads `num_free_frames()`). The gate and the watchdog compare buddy **plus per-CPU cached** frames. `covering()` puts the delay level only one frame above the sum of the zone floors, which leaves no room for cached frames.
- **Why it matters**: the D1(a) rule (mm.md:277, argued in `docs/changes/261114/mm.md`) says "every zone refusing implies free memory below the delay level", so a waiter is always released or refused. The cache (7edd55ac1, 2026-11-29) and counting it in `approx_free_frame_count()` (2026-12-04) broke that implication.
- **Failing sequence** (8 GiB figures from the 2026-11-14 record: floors 16213 frames, OutOfMemory 16470, debounce 256, so delay level 16214):
  1. Every zone's buddy count is at its floor: 16213 in total. An idle CPU's cache still holds 40 frames.
  2. A VMO page allocation (`CanWait`) asks the gate: 16253 >= 16214, so `Ok`.
  3. Every zone refuses at Low. `waits_at_low()` and `ends_waits()` are true, so it is answered `ShouldWait` and sleeps.
  4. The watchdog is at Critical with lower bound 16214. 16253 is inside the bounds, so it is not signalled and never reaches `Refuse`.
  5. If reclaim finds nothing, no event is due. The thread logs "has waited 5 s" and sleeps again (`page_request.cpp:86-102`).
- **Size**: up to 264 frames per CPU per zone (`pm_zone.hpp:326`), 16 CPUs by default. Only machines whose floors raise the levels are exposed (the record says about 6 GiB and up). Smaller ones have a margin of tens of MiB.
- **Not caught by**: `memory_pressure_test.cpp:694-706`, which checks only that the delay level is above the floors. The 261129 change record says local draining "covers all single-node and pressure paths".
- **Evidence**: `verified` by reading; not reproduced. It ends early if another caller lowers free memory or a release crosses Low.
- **Constrains a change**: D1(a); no IPI drain was a deliberate choice (261129); `check_signal()` relies on `buddy <= total <= buddy + slack`.

### PMM-2 [Bug] [Medium] Draining a per-CPU cache can bring a zone back above Low without waking the waiter

- **Where**: the answer is dropped at `kernel/mm/pm_zone.cpp:332` (`drain_local_all_zones()`), `:391` (high-order retry), `:419` and `:440` (diagnostics). `:351-353` never computes it.
- **What**: `free_block()` (`pmm.cpp:618-629`) relies on "exactly the release that crossed wakes". Five drain paths move the same counter up. `drain_local_pcpu()` is `[[nodiscard]]` and says whether it crossed, but no kernel caller uses the answer.
- **Failing sequence**:
  1. CPU1 caches 60 frames while the zone is above Low. Other CPUs then take the zone down to its floor, and a waiter sleeps.
  2. CPU1 makes an order-4 allocation in the Min pass. The buddy has no order-4 block, so CPU1 drains. The count goes from floor to floor + 60, and no wake is sent.
  3. The retry still finds no order-4 block, so the count stays at floor + 60.
  4. Later frees on other CPUs find the zone above its floor. They go to per-CPU caches, or raise a count already above Low. None is a crossing.
  5. The waiter sleeps although the zone would admit it, until the zone falls below Low and crosses again, or the watchdog arms the gate again.
- The reclaimer reaches the same loss through `page_queues.cpp:320` and `:344`, which exist to make reclaimed frames visible.
- **Evidence**: `verified` by reading and by grep of every caller; not reproduced. No test covers it: `pm.zone.relief` is checked only around `mm::free_frames()` (`pm_node_test.cpp:1205-1248`).

### PMM-3 [Bug] [Low] `Gaf::Zero` does nothing for heap objects up to 4 KiB

- **Where**: contract `kernel/mm/include/ours/mm/alloc_flags.hpp:35` ("Return zeroed memory on success"); `kernel/mm/object_cache.cpp:962-987` returns a recycled object as it was.
- **What**: the flag reaches the buddy only when a fresh slab is made, and `write_free_link()` then dirties each object. `vmalloc` honours the flag, so `new (ALLOC_USER) T` is zeroed above 4 KiB and not below.
- **Sequence**: free an object full of 0xAA, then `kmalloc(size, ALLOC_USER)` on that CPU. It returns the 0xAA object.
- **Evidence**: `verified`. No caller found that breaks today: the dispatchers have constructors and `sparse_memmap.cpp:24` value-initialises. It has misled before: the comment above `ThreadDispatcher`'s constructor (`thread_dispatcher.cpp:20-22`) records a flag word OR-ed into leftover memory, in an object allocated with `ALLOC_USER`.

### PMM-4 [Bug] [Low] A failed kmalloc size class is ignored in a release build

- **Where**: `kernel/lib/heap/src/kmalloc.cpp:98-102`.
- **What**: `create_boot()`'s status is `[[maybe_unused]]` and checked with `DEBUG_ASSERT` only.
- **Sequence**: rel build, `CpuLocal::allocate()` fails in `init_cache()`. The cache is left without per-CPU slots, boot goes on, and the first `kmalloc()` of that class pins an empty `PerCpu`. `docs/repairs/260903/mm.md:87` (the second item 10) describes how far such an error travels.
- **Evidence**: `verified` by reading. A plain `ASSERT` would do; it is a boot-only path.

### PMM-5 [L] [Medium] `kmalloc()` resolves the node itself and so never takes the slab's fast path

- **Where**: `kernel/lib/heap/src/kmalloc.cpp:65-67` against `kernel/mm/object_cache.cpp:962-973`.
- **What**: `MemCache::allocate()` enters its fast path only for "no preference" (`nid >= MAX_NODES`), marked `[[likely]]`. `kmalloc()` replaces that value with `current_node()` first, so every `kmalloc` and every plain `new` skips it, disables preemption and goes through `allocate_local()`.
- **Second effect**: the node is read before preemption is off. A thread that migrates to another node in between goes to `allocate_remote()` for a request that had no preference.
- **Replacement**: delete the lookup; `allocate()` already does it, under the preempt guard.

```cpp
// before                                      // after
if (nid == MAX_NODES) nid = current_node();    return KMALLOC_CACHE[index]->allocate(alloc_flags, nid);
return KMALLOC_CACHE[index]->allocate(alloc_flags, nid);
```

- **Call sites**: 1.
- **Link to T-0042** (2% of allocations on the fast path, "cause: not traced"): with this code no `kmalloc` can count as fast, whatever its lock use. The slow path's first step pops the local list without the node lock too, so the counter also overstates locking. Correct this before measuring harvests.
- **Evidence**: `verified`.

### PMM-6 [L] [Medium] The gate sums every CPU's cache on each waiting allocation; its sibling already avoids that

- **Where**: `kernel/mm/pmm.cpp:209-222` (`admit()`), fast path at `:255-268` (`check_signal()`).
- **What**: every page allocated for a user VMO calls `approx_free_frame_count()`. That reads each zone's counter and each CPU's cached count per zone, on lines the owning CPUs write at every allocation and free.
- **Replacement**: buddy <= total, so a buddy sum at or above the level is already an `Ok`.

```cpp
if (level == 0 || buddy_free_frame_count() >= level || approx_free_frame_count() >= level) {
    return Status::Ok;
}
```

  `check_signal()` can use the same helper for its buddy sum.
- **Call sites**: 1, plus the shared helper.
- **Record**: `docs/repairs/261029/mm.md` item 3 covers the per-zone sum ("about three loads a node") and asks for a measurement before choosing an owner for the count. The per-CPU part is newer and not in it. Who owns a running total stays that item's question.
- **Evidence**: `verified` for the code; the cost is not measured.

### PMM-7 [L] [Medium] The slab's free list travels as three loose out-parameters

- **Where**: `kernel/mm/object_cache.cpp:193, 204, 308, 316, 328, 360-415, 584-588, 629, 678-703, 883-886`.
- **What**: (head, count, slab) is one value: a list detached from one slab. It moves through seven private functions as `void **`, `u16 *`, `Slab **`. Four places write three "empty" values by hand, and `return_freelist()` asserts that head and count agree.
- **Replacement**: a private value type returned by move. Null-with-count can no longer be written.

```cpp
class FreeList {                       // move-only; empty after a move
    void *m_head = nullptr; u16 m_count = 0;
  public:
    auto pop(u32 next_offset) -> void *;
    auto push(void *object, u32 next_offset) -> void;
};
struct Detached { Slab *slab = nullptr; FreeList objects; };
struct Taken { void *object = nullptr; Detached rest; };
auto take_partial_detached() -> Taken;                 // was (Slab **, void **, u16 *) -> void *
```

- `CpuCache` then holds one `Detached` instead of three fields, and `install_active()` becomes `std::exchange`.
- **Call sites**: 7 private functions, 1 file. Check that `pop_local()` still compiles to the same few instructions.
- **Evidence**: `verified`.

### PMM-8 [L] [Medium] "Make a slab, retry smaller, take the first object" is written twice

- **Where**: `kernel/mm/object_cache.cpp:888-904` and `:938-953`.
- **What**: identical apart from what follows. Two leftovers sit beside it: `allocate_local()` takes a `CpuCache &` it never uses (`:865`, `:986`), and `compute_layout()` tests a `u32` order for `static_cast<i32>(order) < 0` (`:784`), which `calculate_order()` (`:67-89`) cannot return.
- **Replacement**: `auto grow(NodeCache &, Gaf, NodeId) -> Taken` (type of PMM-7) used by both. Drop the parameter. `compute_layout()` then cannot fail and returns `void`.
- **Call sites**: 2, plus 1 each.
- **Evidence**: `verified`.

### PMM-9 [L] [Medium] Choosing a reclaim batch is copied, and so is its size bookkeeping

- **Where**: `kernel/mm/page_queues.cpp:109-143` against `:192-193, 222-251`; size deltas at `:254-262` against `:730-738`.
- **What**: "first live owner, then its pages, skip at most 16 others" exists as `adopt_batch_locked()` and again inline in `oldest_reclaimable_batch()`. A change to one is silently missed in the other. Both functions, and `oldest_zero_fork_batch()`, answer `bool` plus `CandidateBatch *out`.
- **Replacement**: put the rule on the batch.

```cpp
struct PageQueues::CandidateBatch {
    enum class Offer : u8 { Taken, Skipped, Full };
    auto offer(VmPage &page) -> Offer;   // owner match, cap and look-ahead live here
};
auto oldest_reclaimable_batch(usize max_items) -> ustl::Option<CandidateBatch>;
```

  Both loops become `if (batch.offer(page) == Offer::Full) break;`. A small `SizeDelta{removed, added}` with `apply(Shard &, from)` replaces the other pair.
- **Call sites**: 2 loops, 2 delta blocks, 2 callers (`:304`, `:332`).
- **Evidence**: `verified`. `CandidateBatch` is large, so check that returning it is elided on the reclaim stack.

### PMM-10 [L] [Low] `set_queue_backlink()` takes three arguments that say one thing

- **Where**: `kernel/mm/page_queues.cpp:418-434, 574-596`; `page_queues.hpp:242`.
- **What**: `slot` and `use_mru_gen` follow from `kind` at all 4 call sites. Pinned with a generation, or Reclaimable without one, can be written and would misfile a page.
- **Replacement**: pass `kind` only; a `switch (kind)` inside picks the slot, and Reclaimable reads the generation under the shard lock as now.
- **Evidence**: `verified`.

### PMM-11 [L] [Medium] The Low-crossing test is written four times

- **Where**: `kernel/mm/pm_zone.cpp:328, 513, 529, 572`; two return an unnamed `std::pair` for it (`:315`, `:492`).
- **What**: `!admits(before, 0, floor) && admits(before + n, 0, floor)` is the rule waking depends on. The path that omits it (`:351-353`) is part of PMM-2.
- **Replacement**: one private step that adds and answers.

```cpp
/// Adds |frames| to the free count; true when this addition took the zone above Low.
[[nodiscard]] TA_REQUIRES(m_lock)
auto credit_free_frames_locked(usize frames) -> bool;
```

  It leaves the lock scopes as they are and removes both pairs.
- **Call sites**: 4 (5 with `:352`). `FramePcpuCache::pop_front/pop_back` (`pm_zone.hpp:43-72`) can share a `detach()` in the same change.
- **Evidence**: `verified`. This does not fix PMM-2: what a drain should do with the answer is a separate decision.

### PMM-12 [L] [Medium] vmalloc's state is four globals whose lock nothing checks

- **Where**: `kernel/lib/heap/src/vmalloc.cpp:29-50, 90, 120, 134-157`.
- **What**: `WINDOW`, `BUSY[256]`, `NR_BUSY` and `READY` are guarded by `LOCK` in a comment only, a shape vocabulary.md warns about. `READY` repeats "WINDOW is set"; `BUSY` + `NR_BUSY` is a hand-written `StaticVec`; the search returns `MAX_LIVE_RANGES` for "none".
- **Replacement**: a file-local class.

```cpp
class VmallocWindow final {
    lockdep::Lock<sync::Mutex> m_lock{...};
    ustl::Arc<VmArea> m_window TA_GUARDED(m_lock);          // null: not initialised yet
    ustl::collections::StaticVec<ustl::Arc<VmMapping>, MAX_LIVE_RANGES> m_live TA_GUARDED(m_lock);
};
```

- **Call sites**: 4 functions in 1 file; the public API stays.
- **Evidence**: `verified`. The self test takes `&NR_BUSY` as "some kernel address" (`:214`) and needs another one.

### PMM-13 [L] [Low] Starting a service thread is copied three times

- **Where**: `kernel/mm/page_queues.cpp:63-79`, `memory_reclaimer.cpp:28-41`, `memory_watchdog.cpp:150-162`.
- **What**: spawn with a `void *` trampoline, detach, resume, un-start on failure. Already in the pmm-redesign review's minor list and still there. In all three, a failed `resume()` un-starts the service but leaves the spawned thread behind.
- **Replacement**: one helper, keeping the plain-function entry inside it: `template <auto Run, typename T> auto start_service_thread(char const *name, T &self) -> Status;`
- **Call sites**: 3.
- **Evidence**: `verified`.

### PMM-14 [L] [Low] `SlabBody::owner` is a `void *` for a reason that no longer holds

- **Where**: `kernel/mm/include/ours/mm/pm_frame.hpp:242` ("opaque here to avoid the include cycle"); `types.hpp:109` already forward-declares `class MemCache`, and `pm_frame.hpp:8` includes it.
- **Replacement**: `MemCache *owner;`. The casts at `kmalloc.cpp:86` and `object_cache.cpp:248` go away. `node_cache` stays `void *`: its type is private to `MemCache`.
- **Call sites**: 3. **Evidence**: `verified`.

### PMM-15 [L] [Low] `CpuLocal::Mapper` is a structure of arrays that nothing reads in bulk

- **Where**: `kernel/mm/cpu_local.cpp:216-221, 262-285, 296-365, 496-502`.
- **Access pattern**: at boot and on chunk growth, one unit at a time, using its group, node and offset together. No hot loop reads one column.
- **What**: `m_u2c[unit]` is always `unit` (`:268-269`) and `m_num_units` is always 0 or `MAX_CPU`. Ids are kept as `i32` and cast back at each use. The "largest power-of-two block" step is in both `map_chunk()` (`:339-342`) and `unmap_chunk()` (`:307-310`), and the rollback is right only while they agree.
- **Replacement**: `struct Unit { u32 group; isize offset; }` and `struct Group { NodeId node; u32 num_units; PmFrame::List frames; }` in two arrays; one `next_block_order(remaining)`; `ustl::countr_one(m_slot_mask)` in `reserve_slot()`.
- **Call sites**: 1 file. **Evidence**: `verified`.

### PMM-16 [L] [Low] `mm::lowmem_reserve()` takes pointer, length and two swappable zone indices

- **Where**: `kernel/mm/include/ours/mm/priv/admission.hpp:79-86`; caller `kernel/mm/pm_zone.cpp:258`.
- **What**: five parameters, four of them `usize`. Swapping `own` and `highest` compiles and answers 0, which means no reserve. The file's own `Watermarks` comment gives this reason for named fields.
- **Replacement**: `lowmem_reserve(ustl::views::Span<usize const> managed, ZoneType own, ZoneType highest, usize ratio)`.
- **Call sites**: 1 kernel, 7 in `admission_smoke.cpp:77-88`. **Evidence**: `verified`.

### PMM-17 [L] [Low] Two copies of the heap's `allocate()` differ only in the default node

- **Where**: `kernel/lib/heap/src/new.cpp:17-28` and `:30-42`.
- **Replacement**: one function with `NodeId nid = ours::MAX_NODES`, the default `kmalloc()` has. Same sweep as e70bafbf8.
- **Call sites**: 4 operators. **Evidence**: `verified`.

### PMM-18 [L] [Low] Zone and node sizes are atomics although nothing changes them once published

- **Where**: `pm_zone.hpp:533, 539` (written only at `pm_zone.cpp:96, 100`); `pm_node.hpp:358` (written once, `pm_node_init.cpp:178`).
- **What**: `std::atomic` tells the reader that another CPU may write. `m_scaled_frames` beside them has the same life and is a plain `usize`.
- **Replacement**: `usize const` in the zone, `usize` in the node.
- **Evidence**: `verified` by grep of all writes. Drop this if memory hot-add is near.

### PMM-19 [D] [Low] Two records disagree on whether the PMM may call the reclaimer

- **Requirement**: an allocation that finds a zone short has to wake reclaim, even before the reclaimer starts.
- **Current state**: `pmm.cpp:394-396` calls `MemoryReclaimer::get().wake()`. The kernel-design skill still records "the PMM calls up to no service" as the user's option A of 2026-11-18 (`references/mm.md:363` and `:401`, naming `set_reclaim_signal()`). Commit 8bc9efb5a (2026-11-28) reversed that to remove a use-after-free on borrowed event pointers, recorded only in `docs/changes/261128/mm.md`.
- **Harm**: `pm_node.hpp:289-290` and the skill describe a function that does not exist, so the next change will follow the wrong rule.
- **Constrains**: no borrowed event that can die; a mark made before `start()` must not be lost.
- **Evidence**: `verified`. Which of the two decisions stands is the user's call.

### PMM-20 [D] [Medium] "No node" is three values with two meanings

- **Requirement**: a caller can say "no preference", a table can say "not placed", and neither can index a node array.
- **Current state**: `MAX_NODES` is the default of the heap and the slab (`kmalloc.hpp:31`, `object_cache.hpp:69,172`) and also "this CPU is not placed" (`cpu_node_map.cpp:18,84`; `numa/src/topology.cpp:19`). `bootmem::ANY_NODE` is the default of the frame entries (`pmm.hpp:98,104,113,124,136`). `INVALID_NODE_ID` is `MAX_NODES + 1` (`node_mask.hpp:31`, `alloc_policy.hpp:58,63,112`). Readers test with `==` (`kmalloc.cpp:65`, `cpu_node_map.cpp:84`) or `>=` (`object_cache.cpp:965`, `cpu_node_map.cpp:66`, `pmm.cpp:876`).
- **Harm**:
  - `kmalloc(size, flags, bootmem::ANY_NODE)` passes the `==` test and works only because `allocate()` tests `>=`.
  - "Not placed" read as "no preference" loops: `allocate()` asks `current_node()`, and an unplaced CPU answers `MAX_NODES` again. In a release build `m_node_caches[MAX_NODES]` (`object_cache.cpp:875`) is then read past the end; only a `DEBUG_ASSERT` (`:981`) stands before it. `cpu_node_map.cpp:44-48` shows the seed has to prevent this by hand.
- **Constrains**: the public frame interface takes primitive parameters (2026-11-10); `ANY_NODE` is shared with phys code.
- **Evidence**: `verified` for the values and tests. No path was found that leaves a running CPU unplaced today.

## Repeated patterns

Counts are over the physical-half files listed under Coverage, tests excluded, by grep.

| Pattern | Count | Example | Note |
|---|---|---|---|
| Index loops from 0 | 52 | `pm_zone.cpp:423` | Many need the index; sweep only plain walks |
| `reinterpret_cast<usize>` to make a `VirtAddr` | 15 | `cpu_local.cpp:58` | A pointer constructor on `VirtAddr` would do; many are linker symbols |
| `constexpr` on functions that read runtime state | 14 | `pm_zone.hpp:319` | 4 read an atomic, so they can never be constant. Convention: `constexpr` is for compile-time values |
| Seq_cst read-modify-write by omission on `m_free_frames` | 8 | `pm_zone.cpp:352` | Each is under the zone lock; name the order meant |
| Numeric `#define` constants | about 14 | `cfg.hpp:57-87` | `PAGE_SIZE`/`PAGE_SHIFT` names occur in 5 `.S` files; no `#if` arithmetic uses the others. Recorded in mm-oop-review minor |
| `Status` + `Arc<T> *out` | 2 | `object_cache.hpp:62,73` | `create()` has one kernel caller, `ObjectCache::init()`, and two in tests |
| `PhysAddr{0}` as "no memory" | 2 returns, 2 readers | `pmm.cpp:685,700`; `page_table_deposits.cpp:38`, `page_tables.hpp:1094` | Changing it touches the arch page-table interface: ask first |

**Stale comments** (one sweep):
- `page_queues.cpp:366` and `page_queues.hpp:119` name `PageQueues::m_lock`, which is now a lock per shard.
- `pmm.hpp:192-194` says `free_frame_count()` leaves out per-CPU caches; it counts them (`pm_zone.cpp:427`).
- `early_mem.cpp:142` and `new.cpp:49` say `PhysMap::virt_to_phys()` answers zero; it answers `PhysAddr::Invalid` (`physmap.hpp:54`).
- `pm_node.hpp:290` names `set_reclaim_signal()` (PMM-19).

**Tests**: `SmokeChecks` is a good small tally, but `frame_buddy_smoke.cpp:58` keeps its own `check()` and stops at the first failure. `kernel/lib/numa/test` uses gtest. No shared need justifies merging them.

## Deliberate, keep

- `numa::build_fallback_orders()` out-parameter: the result is one table of 32 rows, justified in its comment.
- Frame role bodies as plain data in raw storage, and `memcpy` for free-list links: descriptor size and strict aliasing.
- `MmuBody`'s bare pointer chain: used under a page table's spin lock.
- `LazyInit` with `create_boot()`: the slab has to exist before anything can allocate it.
- The fixed vmalloc window and fixed table: `operator delete` routes on a compile-time range.
- `PageQueues` sharding and the lock-free `logical_queue`: a real hot path with a clear access pattern.
- `node_*` free functions over file-scope tables, the zone table inside `PmZone`, the remaining passkeys: settled 2026-11.
- `AllocationRun` with `begin()` then `take()`: settled as review M3.
- `spawn()` with a plain function and `void *`: the thread interface; only its repetition is reported.
- `FreeMemoryGate` owning its event: it closed a use-after-free.
- `AllocState::m_has_policy` beside `m_policy`: lets a thread without a policy skip a lock.

## Fair (if any)

Nothing in this area.

## Questions about scaffolding

1. `VflatMemMap`'s undefined members and `Altmap` (`priv/memmap.hpp:55`, `priv/vflat_memmap.hpp:43`): still the plan for device memory?
2. `ZoneType::Movable`/`Dynamic` and `MigrateType`: are they waiting for `pin_frame` and compaction?
3. `MemCache::Options::Folio` is passed by 6 caches and ignored (`object_cache.hpp:45-50`), `alias()` answers `Unimplemented`, `m_alloc_flags` is never set: what needs each first?
4. `PmZone::m_flags` (`pm_zone.hpp:525`) is written and never read, by its own comment. Which arrives first, compaction or contiguous allocation?
5. `PmNode::m_node_policy` (`pm_node.hpp:370`) has no reader, and `m_soft_affinity` (`:350`) is never written after construction: is a node-level policy still intended?
6. `CpuNodeMap::move()` has no kernel caller: is CPU re-homing planned?
