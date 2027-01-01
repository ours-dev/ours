/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_PMM_HPP
#define OURS_MM_PMM_HPP 1

#include <ours/assert.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/init_stage.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/node_table.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/node_mask.hpp>
#include <ours/status.hpp>
#include <ours/task/types.hpp>

#include <bootmem/types.hpp>
#include <ktl/result.hpp>
#include <ustl/bit.hpp>

namespace ours::sync {
class Event;
} // namespace ours::sync

namespace ours::time {
class Deadline;
} // namespace ours::time

namespace ours::mm {
namespace priv {
    extern PhysAddr MAX_PHYS_ADDR;
} // namespace priv

FORCE_INLINE
inline auto max_phys_addr() -> PhysAddr {
    return priv::MAX_PHYS_ADDR;
}

FORCE_INLINE
inline auto max_pfn() -> Pfn {
    return phys_to_pfn(max_phys_addr());
}

/// Whether the real page allocator has taken over from EarlyMem. Derived from the init stage rather
/// than tracked by a flag of its own, since two flags saying the same thing can disagree.
/// set_init_stage(InitStage::Pmm) is the single point that makes this true, immediately after
/// EarlyMem::do_handoff(), which is the handover (see InitStage::Pmm).
FORCE_INLINE
inline auto pmm_enabled() -> bool {
    return get_init_stage() >= InitStage::Pmm;
}

/// Whether the kernel heap exists, i.e. whether `new`/kmalloc may be called. Separate from
/// pmm_enabled() and never a substitute for it: a caller that only needs frames asks pmm_enabled();
/// a caller that needs `new` asks this one.
FORCE_INLINE
inline auto heap_enabled() -> bool {
    return get_init_stage() >= InitStage::Heap;
}

[[nodiscard]]
auto current_node() -> NodeId;

[[nodiscard]]
/// By value: the node's mask is rewritten when a CPU is re-homed, so no reference to it stays valid
/// outside the node lock. An empty mask for a node that does not exist.
auto node_work_cpus(NodeId nid) -> CpuMask;

[[nodiscard]]
auto node_soft_affinity(NodeId nid) -> CpuMask const *;

[[nodiscard]]
auto node_hard_affinity(NodeId nid) -> CpuMask const *;

/// Using constexpr to make those pre-culcalate requests able to
/// convert the order of frames requested at compiling time.
FORCE_INLINE
constexpr auto get_order(usize n) -> usize {
    return ustl::countr_zero(ustl::bit_ceil(n));
}

/// Allocates one block of 2^|order| frames. |home| is the node the walk starts from; the default
/// names no node, and the walk then starts on the calling CPU's node, after the thread's placement
/// policy has had its say. The other online nodes are tried after the home, nearest first, unless
/// |flags| carries Gaf::ThisNode.
///
/// With Gaf::CanWait, pressure can answer ShouldWait: the caller releases its locks and calls
/// wait_for_frame_allocation(). Pressure is either of two things. The free-memory gate puts a
/// waiting request off while free memory in the whole machine is below the level its watcher set;
/// and a waiting request that finds every zone it may use below its Low watermark is put off there,
/// where one that cannot wait would go on down to Min, provided something is bound to end its wait:
/// the memory watchdog has armed the gate. A waiting request goes on to Min and answers OutOfMem
/// below it, instead of being put off at Low, when it is confined to one node (Gaf::ThisNode) or by
/// its placement policy, when it may use zones above Normal, or when no watchdog has armed the gate
/// (before it starts, or with none).
[[nodiscard]]
auto alloc_frames(Gaf flags, usize order = 0, NodeId home = bootmem::ANY_NODE)
    -> ktl::Result<PmFrame *>;

/// Allocates |n| single frames as a list. On failure every frame already
/// taken is returned before the error is.
[[nodiscard]]
auto alloc_frames_bulk(Gaf flags, usize n, NodeId home = bootmem::ANY_NODE)
    -> ktl::Result<PmFrame::List>;

/// Allocates exactly |n| pages as a list of blocks, one per set bit of |n|:
/// bit k contributes one block of 2^k contiguous pages, so |n| = 5 yields a
/// 1-page block and a 4-page block. Each block is contiguous in itself; the
/// blocks are not contiguous with each other. They are taken smallest first,
/// and on failure every block already taken is returned before the error is.
[[nodiscard]]
auto alloc_frames_fragment(Gaf flags, usize n, NodeId home = bootmem::ANY_NODE)
    -> ktl::Result<PmFrame::List>;

/// Allocates |n| frames that are adjacent in physical memory, the first at an
/// address aligned to 2^|align_log2| bytes, as a list in address order. Each
/// frame is a block of its own and is freed alone, like a frame of
/// alloc_frames_bulk(); only their addresses say they belong together.
///
/// The run comes out of one buddy block, so |n| frames and the alignment both
/// have to fit the largest order: a request that does not is InvArgs.
[[nodiscard]]
auto alloc_frames_contiguous(Gaf flags, usize n, usize align_log2, NodeId home = bootmem::ANY_NODE)
    -> ktl::Result<PmFrame::List>;

/// A fresh, zeroed page-table page, from whichever allocator is up, so the page-table walker can
/// run before the buddy exists: everything else it needs (the root table, the phys-to-virt view) is
/// there the moment KERNEL_PGD is. Before the buddy it comes from EarlyMem, which never gives it
/// back (do_handoff() releases what bootmem still calls free, and an allocation is not free), so an
/// early page table stays reserved for the life of the kernel, as kernel page tables do anyway.
/// That holds only before do_handoff(), and pmm_enabled() is what keeps it there: after the handoff
/// the buddy owns the same ranges, and a table taken from EarlyMem would be zeroed by the next
/// Gaf::Zero allocation landing on that frame.
[[nodiscard]]
auto alloc_page_table(usize size, usize alignment, NodeId node = bootmem::ANY_NODE) -> PhysAddr;

/// Only the buddy path returns anything; an early table page is not reclaimable.
/// The frame must still be Role::Mmu, as alloc_page_table() left it; a debug
/// build asserts it.
auto free_page_table(PhysAddr base, usize size) -> void;

/// Returns the block |frame| heads to its zone's buddy allocator, whole.
///
/// How much that is, is the block's to say and not the caller's: the head
/// frame records the order the block was handed out at, and that is what goes
/// back. A caller that wants to return part of a block makes the parts blocks
/// of their own first, with split_block(): only a block's head can be freed.
/// A frame nothing has allocated counts as a block of one.
///
/// The frame must not be reserved: a frame stamped Reserved at boot has to go
/// through unwire_frame() first, or the buddy would hold a frame the reserved
/// counts still claim (a debug build asserts it).
auto free_frames(PmFrame *frame) -> void;

/// Gives the frames of the pfn range [|start|, |end|) to the buddy allocators for the first time:
/// memory the boot allocator held and no zone ever handed out (the ranges still free at the
/// handoff, the kernel's `.init*` area once boot is done, CPU 0's provisional per-CPU unit). The
/// range is cut into the largest blocks its alignment allows. None of the frames may be reserved,
/// as for free_frames(). Not free_frames(): that returns a block, which an allocation made and
/// whose head frame records its order; these frames were never a block, so the range says how much
/// is given.
auto adopt_frames(Pfn start, Pfn end) -> void;

/// Makes the block |frame| heads into blocks of |order| each: a block of order k becomes 2^(k -
/// |order|) of them, every one with a head frame that records |order|, so each can be kept, handed
/// on or freed alone. With the default a block becomes single frames. The one way to return part of
/// a block, since free_frames() returns a block whole and reads how much from its head. The caller
/// owns the block, as an allocation handed it out, and |order| is at most the block's own.
auto split_block(PmFrame *frame, usize order = 0) -> void;

/// Takes |frame|, reserved since boot, off the reserved books so it can be owned like a frame the
/// allocator handed out: freed to the buddy (EarlyMem::reclaim_init_area()) or adopted into a VMO.
/// Clears Reserved and subtracts the frame from its node's and zone's reserved counts. The role is
/// the new owner's to set. A debug build asserts the frame is reserved, has role None and is on no
/// list. Boot page tables (Mmu) are never taken off the books, physboot's identity-map tables
/// included, which x86_setup_mmu() unhooks and leaves in place still Reserved and counted
/// (docs/repairs/261004/x86-mm.md).
auto unwire_frame(PmFrame *frame) -> void;

auto free_frames(PmFrame::List *list) -> void;

/// Every frame the buddy allocators could hand out right now, in pages, summed over the online
/// nodes' own zones. For diagnostics: it walks every free list under each zone's lock and is stale
/// the moment it returns, so it suits a difference, the same count taken before and after something
/// that should have given memory back.
[[nodiscard]]
auto free_frame_count() -> usize;

/// Free frames, summed from each zone's own counter without its lock: the
/// count the allocation gate and the free-memory signal compare
/// with their levels, and the one to set those levels from. It also counts
/// the frames the per-CPU caches hold, which free_frame_count() does not, so
/// the two differ by up to those caches. Stale by the time it returns, as
/// any count would be; the levels are a margin, not an exact line.
[[nodiscard]]
auto approx_free_frame_count() -> usize;

/// The most free memory the machine can have while every zone refuses a request that allows up to
/// Normal a single frame in the Low pass: each zone's PmZone::normal_low_floor(), or all the zone
/// has where that is less, summed over every zone. Fixed once the watermarks are set at boot: the
/// cap is a zone's present frames, which do not grow when reserved frames are given back, as
/// managed frames do. The memory watchdog keeps the gate's delay level above it
/// (MemoryPressureLevels::covering()), so a machine where every zone refuses an ordinary request is
/// below the delay level, which the watchdog hears, and a waiting request the gate lets through
/// finds a zone that admits it if it is ordinary (one frame, any node, every zone up to Normal) and
/// nothing moved between the gate's count and the zones'. A request of a higher order, or one
/// confined to fewer nodes or zones, is not covered.
[[nodiscard]]
auto zone_floor_frame_count() -> usize;

/// Sleeps until the gate opens, or a release brings a zone back to admitting a frame above its Low
/// watermark, and takes one frame for the caller, with |alloc_flags|, which carries CanWait. Called
/// with no lock held, after alloc_frames(alloc_flags) answered ShouldWait for a single page with
/// the default node selection. Waiters wake one at a time: each that gets its frame wakes the next,
/// so an opening does not send every waiter after the same frames at once. Answers ShouldWait when
/// this one was put off again before it got a frame, by the gate or at a zone's Low, and the caller
/// waits again; OutOfMem when delayed allocations are refused (DelayedAllocations::Refuse); TimeOut
/// at |deadline|.
[[nodiscard]]
auto wait_for_frame_allocation(Gaf alloc_flags, time::Deadline const &deadline,
                               task::Interruptible interruptible) -> ktl::Result<PmFrame *>;

/// What a CanWait allocation gets when it finds free memory below the delay
/// level.
enum class DelayedAllocations : u8 {
    /// Told to wait (ShouldWait), and the gate shuts behind it.
    Wait,

    /// Refused (OutOfMem), and so is every waiter: for whoever watches
    /// memory, when nothing can be given back.
    Refuse,
};

/// Whether set_free_memory_gate() arms the gate's internal watcher signal.
enum class WatchSignal : u8 {
    /// Disarm the signal and clear any unconsumed wakeup.
    Disarm,

    /// Arm the signal to fire once free memory leaves [lower, upper].
    Arm,
};

/// Configures the PMM free-memory gate and its owned watcher signal.
///
/// When |watch| is WatchSignal::Arm, the gate's internal event fires once the
/// first time an allocation or free leaves free memory outside [lower, upper]
/// frames (or when a CanWait allocation shuts the gate). Sets the delay level
/// to |delay_level| frames and what an allocation below it gets to |delayed|,
/// and opens the gate, waking waiters to retry or be refused. A delay level of
/// 0 never shuts the gate.
///
/// With Wait and WatchSignal::Arm, |delay_level| must not exceed |lower|: a
/// shut gate then always signals the watcher so it never sleeps while waiters
/// block. Answers false, leaving the gate unchanged, when |watch| is Arm and
/// free memory is already outside [lower, upper].
[[nodiscard]]
auto set_free_memory_gate(usize lower, usize upper, usize delay_level, WatchSignal watch,
                          DelayedAllocations delayed) -> bool;

/// Sleeps until the free-memory gate's owned signal is set,
/// wake_free_memory_watcher() is called, or |deadline| expires.
[[nodiscard]]
auto wait_for_free_memory_signal(time::Deadline const &deadline) -> Status;

/// Clears the free-memory gate's manual-reset signal before the watcher reads
/// free memory and re-arms bounds.
auto clear_free_memory_signal() -> void;

/// Wakes whoever is waiting in wait_for_free_memory_signal() without changing
/// gate bounds (used by MemoryWatchdog::set_levels() and Hold teardown).
auto wake_free_memory_watcher() -> void;

/// Names the event to signal when a node's first zone is found short.
///
/// Behavior: an allocation that no zone admits at Low records the zone on its node
/// (PmNode::mark_short()), and the first record since the last was taken signals |signal|. Zones
/// recorded before this call signalled nobody, so the caller takes the records once itself.
///
/// Pre:
///   - no event was set before, and |signal| lives as long as the kernel.
auto set_reclaim_signal(sync::Event &signal) -> void;

/// Holds |frame| in place: until the matching unpin_frame() it keeps its
/// physical address and its content, so nothing may reclaim it, replace it or
/// move it. Pins count, and a frame is held while it has any.
///
/// The caller holds the lock of the frame's owner, and the owner keeps one
/// invariant under that lock: a frame with any pin is filed where its movers
/// will not take it. For a page of a VMO that is the node's pinned queue and
/// its count of pinned pages, which VmCowPages updates on the first pin and
/// the last unpin; reclaim and zero-page dedup go by the queue a page is on,
/// and cloning and taking pages by the node's count, all under the node's
/// lock. So a pin either comes first and the page is out of every mover's
/// way, or comes after the page has gone from its owner and finds nothing to
/// pin.
///
/// NoResource when the frame cannot take another pin (255). BadState for the
/// head of a free block, which nobody owns. A frame inside a free block is
/// not told apart: the buddy marks only a free block's head, and pinning a
/// frame the caller does not own breaks the precondition above whether or not
/// it is noticed.
[[nodiscard]]
auto pin_frame(PmFrame *frame) -> Status;

/// Undoes one pin_frame(), under the same lock. BadState for a frame that has
/// no pin.
[[nodiscard]]
auto unpin_frame(PmFrame *frame) -> Status;

} // namespace ours::mm

#endif // #ifndef OURS_MM_PMM_HPP
