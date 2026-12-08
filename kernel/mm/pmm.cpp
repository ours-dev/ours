#include <ours/assert.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/alloc_state.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/cpu_node_map.hpp>
#include <ours/mm/early_mem.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/memory_reclaimer.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/pm_zone.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/priv/alloc_failure.hpp>
#include <ours/mm/priv/pmm.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/timer.hpp>

#include <algorithm>
#include <array>
#include <atomic>

#include <cstring>

#include <gktl/counter.hpp>
#include <gktl/defer.hpp>
#include <logz4/log.hpp>
#include <numa/topology.hpp>
#include <ustl/bit.hpp>

namespace ours::mm {
namespace priv {
    /// The pipeline's door to WireKey for frames marked reserved without a
    /// zone (mm::unwire_frame()).
    class Pipeline final {
      public:
        [[nodiscard]]
        static auto wire_key() -> WireKey {
            return WireKey{};
        }
    };
} // namespace priv

namespace priv {
    PhysAddr MAX_PHYS_ADDR;
} // namespace priv

auto approx_free_frame_count() -> usize {
    usize total = 0;
    PmZone::for_each([&total](PmZone &zone) {
        total += zone.num_free_frames() + zone.num_pcpu_cached_frames();
    });
    return total;
}

auto zone_floor_frame_count() -> usize {
    // A zone refusing a frame holds at most its floor, and never more than it
    // has: a small zone whose reserve is above its size (the Dma zone of a
    // large machine) refuses with every frame it has free. Present frames,
    // not managed: managed grows after boot as reserved frames are given back
    // (the .init sections, the boot image), and a sum taken from it at boot
    // would fall short of the one later. Present is fixed and above both.
    usize total = 0;
    PmZone::for_each([&total](PmZone const &zone) {
        total += std::min(zone.normal_low_floor(), zone.present_frames());
    });
    return total;
}

namespace {
    /// The requests waiting for a frame (wait_for_frame_allocation()) and the
    /// one event that wakes them. A wake is a chance that a retry may succeed
    /// now: the gate armed again, open or refusing (FreeMemoryGate::set()), or
    /// a zone back over the line where its Low pass admits a frame
    /// (free_block(), adopt_frames()). The event is auto-unsignal, so a wake
    /// wakes one waiter, and that waiter passes it on (wait_then_retry()): one
    /// wake reaches every waiter in turn without waking them all at once.
    class FrameWaiters final {
      public:
        auto wake_one() -> void {
            m_wake.signal();
        }

        /// Sleeps until woken, then makes the allocation |retry| makes. The
        /// wake goes on to the next waiter unless this one was put off again,
        /// by the gate or at a zone's Low: then the next opening, or the next
        /// release that brings a zone back above Low, wakes them. A refusal
        /// goes on too, so that every waiter hears it.
        template <typename Retry>
        auto wait_then_retry(time::Deadline const &deadline,
                             task::Interruptible const interruptible, Retry &&retry)
            -> ktl::Result<PmFrame *> {
            if (auto const status = m_wake.wait(deadline, interruptible); Status::Ok != status) {
                return ustl::err(status);
            }
            auto result = retry();
            if (result || Status::ShouldWait != result.unwrap_err()) {
                wake_one();
            }
            return result;
        }

      private:
        sync::Event m_wake{sync::Event::Options::AutoUnsignal};
    };

    FrameWaiters WAITERS;

    /// The gate in front of the allocations that can wait (alloc_frames()
    /// with Gaf::CanWait), and the immortal event that wakes whoever watches
    /// free memory (set_free_memory_gate()). The mm:: functions own admission,
    /// and observe_pressure() below samples the watcher's bounds once at the
    /// end of each of their allocations or returns. PmNode and PmZone never
    /// reach it.
    ///
    /// Owning m_signal inside GATE (rather than borrowing a caller's raw
    /// sync::Event *) makes disarming structurally UAF-free: a CPU that takes
    /// the armed bit right before disarm still signals immortal storage.
    class FreeMemoryGate final {
      public:
        /// Whether a CanWait allocation may go ahead: Ok, ShouldWait while the
        /// gate is shut, or OutOfMem while delayed allocations are refused.
        auto admit() -> Status;

        /// After every allocation and free: signals m_signal once when free
        /// memory has left the armed bounds. One load when disarmed.
        auto check_signal() -> void;

        /// Whether a request put off now has something bound to end its wait:
        /// the watchdog has armed the gate, so it will shut it, open it, or
        /// refuse its waiters as free memory moves.
        [[nodiscard]]
        auto ends_waits() const -> bool {
            return m_delay_level.load(std::memory_order_relaxed) != 0;
        }

        /// What set_free_memory_gate() does; see there.
        auto set(usize lower, usize upper, usize delay_level, WatchSignal watch,
                 DelayedAllocations delayed) -> bool;

        [[nodiscard]]
        auto wait_signal(time::Deadline const &deadline) -> Status {
            return m_signal.wait(deadline);
        }

        auto clear_signal() -> void {
            m_signal.unsignal();
        }

        auto wake_watcher() -> void {
            m_signal.signal();
        }

      private:
        /// Whether |free| frames lie outside the bounds [|lower|, |upper|],
        /// which is when m_signal is signalled. set() asks it of the bounds it
        /// is about to store, check_signal() of the stored ones.
        [[nodiscard]]
        static auto outside(usize const free, usize const lower, usize const upper) -> bool {
            return free < lower || free > upper;
        }

        /// admit()'s slow path, for an allocation that found free memory below
        /// the level: verifies state and level together under m_watcher_lock
        /// so a concurrent Refusing -> Open transition cannot tear.
        auto shut() -> Status;

        enum class State : u8 {
            /// A CanWait allocation that finds free memory below the delay
            /// level shuts the gate.
            Open,

            /// Every CanWait allocation answers ShouldWait, whatever free
            /// memory is now, until the watcher opens the gate.
            Shut,

            /// A CanWait allocation that finds free memory below the delay
            /// level fails, and a waiter wakes with OutOfMem.
            Refusing,
        };

        std::atomic<State> m_state{State::Open};
        std::atomic<usize> m_delay_level{0};

        /// The watcher's bounds, in frames, and armed flag, published last:
        /// reading m_armed == true with acquire sees bounds at least as new as
        /// the ones armed with. False when disarmed or after signalling once.
        std::atomic<usize> m_signal_lower{0};
        std::atomic<usize> m_signal_upper{0};
        std::atomic<bool> m_armed{false};

        /// Owned watcher wake event (manual-reset, cleared explicitly when the
        /// watcher begins a look). Lives for the kernel's entire lifetime, so
        /// signalling it outside m_watcher_lock can never race with
        /// destruction, and a thread parked on MemoryWatchdog::Hold cannot
        /// steal a wakeup from a test inspecting the signal.
        sync::Event m_signal{sync::Event::Options::None};

        /// Orders set() and shut(): every write of m_state is made under it.
        lockdep::Lock<sync::SpinLock> m_watcher_lock{
            lockdep::lock_class<struct FreeMemoryGateLock>()};
    };

    /// Built with the other global objects, the first thing start_kernel()
    /// does, so before the first frame is allocated.
    FreeMemoryGate GATE;

    auto FreeMemoryGate::admit() -> Status {
        auto const state = m_state.load(std::memory_order_acquire);
        if (state == State::Shut) {
            return Status::ShouldWait;
        }
        auto const level = m_delay_level.load(std::memory_order_relaxed);
        if (level == 0 || approx_free_frame_count() >= level) {
            return Status::Ok;
        }
        // Both Open and Refusing below |level| verify under m_watcher_lock so a
        // concurrent Refusing(low) -> Open(high) transition cannot cause a torn
        // read to return OutOfMem on an open gate.
        return shut();
    }

    auto FreeMemoryGate::shut() -> Status {
        auto notify = false;
        {
            Guard<sync::SpinLock, IrqSave> guard{m_watcher_lock};
            auto const state = m_state.load(std::memory_order_relaxed);
            if (state == State::Shut) {
                return Status::ShouldWait;
            }
            auto const level = m_delay_level.load(std::memory_order_relaxed);
            if (level == 0 || approx_free_frame_count() >= level) {
                return Status::Ok;
            }
            if (state == State::Refusing) {
                return Status::OutOfMem;
            }
            m_state.store(State::Shut, std::memory_order_release);
            notify = m_armed.exchange(false, std::memory_order_acq_rel);
        }
        if (notify) {
            m_signal.signal();
        }
        return Status::ShouldWait;
    }

    auto FreeMemoryGate::check_signal() -> void {
        if (!m_armed.load(std::memory_order_acquire)) {
            return;
        }
        auto const lower = m_signal_lower.load(std::memory_order_relaxed);
        auto const upper = m_signal_upper.load(std::memory_order_relaxed);

        // Fast path: read only buddy free-frame counters (one atomic load per
        // zone). Because buddy <= total <= buddy + slack, skip scanning per-CPU
        // caches whenever the buddy count is safely inside [lower, upper - slack].
        usize buddy = 0;
        usize slack = 0;
        PmZone::for_each([&buddy, &slack](PmZone const &zone) {
            buddy += zone.num_free_frames();
            if (zone.pcpu_ready()) {
                slack += MAX_CPU * PmZone::MAX_PCPU_FRAMES_PER_CPU;
            }
        });
        if (buddy >= lower && (upper == ~usize{0} || (upper >= slack && buddy <= upper - slack))) {
            return;
        }

        auto const free = approx_free_frame_count();
        if (!outside(free, lower, upper)) {
            return;
        }
        if (m_armed.exchange(false, std::memory_order_acq_rel)) {
            m_signal.signal();
        }
    }

    auto FreeMemoryGate::set(usize const lower, usize const upper, usize const delay_level,
                             WatchSignal const watch, DelayedAllocations const delayed) -> bool {
        auto state = State::Open;
        if (delayed == DelayedAllocations::Refuse) {
            state = State::Refusing;
        }
        {
            Guard<sync::SpinLock, IrqSave> guard{m_watcher_lock};
            if (watch == WatchSignal::Arm) {
                if (outside(approx_free_frame_count(), lower, upper)) {
                    return false;
                }
            }
            m_armed.store(false, std::memory_order_relaxed);
            m_signal_lower.store(lower, std::memory_order_relaxed);
            m_signal_upper.store(upper, std::memory_order_relaxed);
            m_delay_level.store(delay_level, std::memory_order_relaxed);
            m_state.store(state, std::memory_order_release);
            m_armed.store(watch == WatchSignal::Arm, std::memory_order_release);
        }
        if (watch == WatchSignal::Disarm) {
            m_signal.unsignal();
        }
        // Outside the lock: a signal wakes a thread, and the scheduler's lock
        // is not one to take inside a spinlock of the PMM's. The first waiter
        // retries, or is refused, and passes it on.
        WAITERS.wake_one();
        return true;
    }

} // namespace

namespace {
    GKTL_COUNTER(PM_NODE_LOCAL_HIT, "pm.node.local.hit");
    GKTL_COUNTER(PM_NODE_LOCAL_MISS, "pm.node.local.miss");

    /// Releases that brought a zone back to admitting a frame at its Low
    /// watermark, and so woke a waiter. For tests: what a waiter put off at a zone's Low is woken by.
    GKTL_COUNTER(PM_ZONE_RELIEF, "pm.zone.relief");

    /// The gate every block passes on its way out of stock, with no zone lock
    /// held: what makes a block the buddy gave into the block the caller asked
    /// for. The zone moved it and the node chose the zone; neither prepares
    /// it.
    auto prepare_alloc(PmFrame &frame, AllocRequest const &request) -> void {
        // A pin says a frame stays where it is, and this one was on a free
        // list a moment ago. Every mm:: path into stock asserts the same, in
        // prepare_free() or PmZone::adopt(), under the same switch, so an owner freeing a pinned
        // frame is stopped there. What this catches is a count that never
        // passed prepare_free(): a frame given to PmNode::free_frames() or
        // PmZone::free_frames() directly, a frame pinned while it was free,
        // or descriptor storage that was not zeroed (init() does not write the
        // count). A release build has neither check.
        DEBUG_ASSERT(frame.pin_count() == 0, "frame {:#x} leaves a free list with {} pin(s)",
                     frame_to_phys(&frame), frame.pin_count());

        // The block's layout: its order on the head and each tail's distance
        // from it, so that any frame of the block leads back to the head and
        // only the head can be freed (prepare_free()).
        frame.make_block(request.order());

        if (request.zeroes()) {
            std::fill_n(frame_to_virt<isize>(&frame),
                        (usize{1} << request.order()) * PAGE_SIZE / sizeof(isize), 0);
        }

        // Counted for the node that gave the block, against the node the
        // asking CPU is on: a block served from elsewhere is a miss whichever
        // home the walk started from.
        if (frame.nid() == CpuNodeMap::node_of(request.initiator())) {
            PM_NODE_LOCAL_HIT.add(1);
        } else {
            PM_NODE_LOCAL_MISS.add(1);
        }
    }

    /// The gate every block passes on its way into stock, before any lock is
    /// taken: what must be true of a frame for the buddy to hold it.
    auto prepare_free(PmFrame &frame) -> void {
        // The runtime half of the guard in early_mem.cpp's
        // free_frames_phys_range(): a reserved frame reaches the buddy only
        // through unwire_frame(). Nothing else on this path looks at the frame,
        // so without this a reserved frame would be handed out again still
        // flagged and still counted.
        DEBUG_ASSERT(!(frame.flags() & page::Flags::Reserved),
                     "frame {:#x} is reserved; unwire_frame() it before freeing",
                     frame_to_phys(&frame));
        DEBUG_ASSERT(!frame.is_role(page::Role::Vmm) ||
                         (0 == frame.as<page::VmmBody>().list_queue &&
                          0 == frame.as<page::VmmBody>().logical_queue),
                     "frame {:#x} is freed while still on a page queue", frame_to_phys(&frame));
        // Whatever its role: a pin says the frame stays where it is, and a
        // frame on a free list is about to be someone else's.
        DEBUG_ASSERT(frame.pin_count() == 0, "frame {:#x} is freed while {} pin(s) hold it",
                     frame_to_phys(&frame), frame.pin_count());
        // Only a block's head may be freed: a frame inside a block would be
        // freed at whatever order it last held, while the head still owns it,
        // and the frames would have two owners. split_block() first, to free
        // the parts of a block apart.
        DEBUG_ASSERT(frame.is_head(), "frame {:#x} is frame {} of a block, not its head",
                     frame_to_phys(&frame), frame.compound_offset());
        frame.clear_block();
    }

    /// Looks at free memory once, after a whole allocation or return and with
    /// no zone lock held: signals the watcher when its bounds were left, and
    /// records a zone an allocation found short on its node, signalling the
    /// event the reclaimer registered on the node's first mark.
    auto observe_pressure(ustl::Option<PmZone const &> depleted_zone = ustl::NONE) -> void {
        GATE.check_signal();
        if (!depleted_zone) {
            return;
        }
        // The node records the shortage, and the first mark since the record
        // was last taken wakes the reclaimer directly. Because the reclaimer's
        // AutoUnsignal event is immortal, a shortage marked before start()
        // latches and runs as soon as the thread starts.
        if (find_node(depleted_zone->which_node())->mark_short(*depleted_zone)) {
            MemoryReclaimer::get().wake();
        }
    }

    /// Where an allocation starts, before the request is resolved: the node
    /// it names or the calling CPU's, and the placement policy that has its
    /// say over the latter.
    struct Home {
        /// The node named, or the calling CPU's.
        NodeId node;

        /// The calling thread's placement policy, for an allocation that
        /// names no node; null for one that does, and for a thread without
        /// one. AllocRequest::resolve() decides whether it is asked.
        ustl::Arc<AllocPolicy> policy;
    };

    /// The calling thread's placement policy, or null.
    ///
    /// The thread's resource lock covers reading the policy and nothing more:
    /// the policy may be replaced only under it (set_thread_policy()). It used
    /// to be held by every node-less allocation entry around the whole
    /// allocation, slow path included -- a spin lock with interrupts off, held
    /// across a path that could reschedule(). Copying the Arc out is all that
    /// needs it.
    auto thread_policy() -> ustl::Arc<AllocPolicy> {
        auto *const thread = task::Thread::Current::get();
        // Only the calling thread replaces its own policy (set_thread_policy()),
        // so when no policy is installed we can skip the resource spinlock and
        // Arc refcount traffic completely.
        if (!thread->alloc_state().has_policy()) {
            return {};
        }
        Guard<sync::SpinLock, IrqSave> guard{thread->get_resource_lock()};
        return thread->alloc_state().policy();
    }

    /// The node an allocation starts from: the one named, or the calling
    /// CPU's with the thread's placement policy to have its say. An id outside
    /// the node table names no node, which is how a caller says it has no
    /// preference.
    auto resolve_home(NodeId const nid, Gaf const flags) -> ktl::Result<Home> {
        if (nid < MAX_NODES) {
            if (find_node(nid)) {
                return ustl::ok(Home{.node = nid, .policy = {}});
            }
            return ustl::err(Status::InvArgs);
        }

        auto *const node = CpuNodeMap::local_node();
        if (!node) {
            return ustl::err(Status::BadState);
        }
        if (!!(flags & Gaf::ThisNode)) {
            return ustl::ok(Home{.node = node->nid(), .policy = {}});
        }
        return ustl::ok(Home{.node = node->nid(), .policy = thread_policy()});
    }

    /// One run of the allocation pipeline: one call of an mm:: entry, from the
    /// home it resolves once to the look at free memory it takes once at the
    /// end. It lives on the entry's stack for the length of the call, and the
    /// stages of the pipeline are its members: begin() resolves where the run
    /// starts, take() makes one block, and the destructor looks at the
    /// pressure. "Once, after the whole call, whichever way it ends" is so the
    /// destructor's to keep rather than each entry's: a run that fails in
    /// begin(), in its first take() or halfway through a list looks once all
    /// the same, after the list's rollback has given its blocks back.
    ///
    /// Private to this file, so that no caller outside the mm:: entries can
    /// make one: an allocation cannot skip a stage by calling one directly.
    class AllocationRun final {
      public:
        AllocationRun(Gaf const flags, NodeMask const &nodes) : m_flags(flags), m_nodes(nodes) {}

        ~AllocationRun() {
            observe_pressure(m_depleted);
        }

        AllocationRun(AllocationRun const &) = delete;
        auto operator=(AllocationRun const &) -> AllocationRun & = delete;

        /// Resolves the node every take() of this run starts from, and the
        /// placement policy that has its say over it (resolve_home()). Once,
        /// before the first take(): a list of blocks is one resolution.
        [[nodiscard]]
        auto begin(NodeId const home) -> Status {
            DEBUG_ASSERT(!m_home, "a run resolves its home once");
            auto resolved = resolve_home(home, m_flags);
            if (!resolved) {
                return resolved.unwrap_err();
            }
            m_home = ustl::some(ustl::move(*resolved));
            return Status::Ok;
        }

        /// One block of 2^|order| frames for the calling thread, out of the
        /// walk from the run's home. When the first pass fails as a whole, the
        /// run remembers the first zone it found short, if it has none yet,
        /// whether or not the second pass then brings a block back: an
        /// allocation served by the second pass was served below Low, and
        /// reclaim is wanted then too. A first pass that succeeds names
        /// nothing, though it may have passed over a short zone on the way to
        /// one that admitted the request. The destructor asks reclaim for it.
        ///
        /// A request that can wait (AllocRequest::may_wait()) asks the
        /// free-memory gate before any zone, after the refusals that are about
        /// the request itself (a thread that disabled allocation, an order the
        /// buddy does not have, a home that does not exist), which it gets
        /// first. Unless it is confined, it then makes the first pass only
        /// (AllocRequest::waits_at_low()): when no zone admits it at Low it is
        /// answered ShouldWait, and waits for a zone to rise back above Low,
        /// instead of spending the band between Low and Min that the requests
        /// which cannot wait depend on. A confined one makes both passes, as a
        /// request that cannot wait does.
        [[nodiscard]]
        auto take(usize const order) -> ktl::Result<PmFrame *> {
            DEBUG_ASSERT(m_home, "a run takes a block only after begin()");
            // Whether the calling thread may allocate at all: a thread that has
            // disabled allocation (AllocState::disable()) is refused here,
            // whichever way it asked. This is the one function every frame
            // allocation reaches -- the node-less entries, the ones naming a node,
            // and the bulk and fragment loops once per step -- so the rule cannot
            // be walked around.
            //
            // It is a different question from where the frame comes from, and only
            // that one depends on whether the caller named a node. So this is
            // asked on every path, node named or not, and the placement policy
            // only on the node-less ones (begin(), AllocRequest::resolve()).
            //
            // Thread::Current is always there by now: task::init_early() makes the
            // boot thread current before the PMM exists.
            if (!task::Thread::Current::alloc_state().is_enabled()) {
                return ustl::err(Status::AccessDenied);
            }

            // Before the request is built: a resolved request never carries an
            // order the buddy does not have.
            if (order > MAX_FRAME_ORDER) {
                return ustl::err(Status::InvArgs);
            }

            // Each block the policy places is a turn of its own, so that an
            // Interleave moves on per block, in the bulk and fragment loops too.
            // The turn is counted once the request says the policy placed it:
            // whether Gaf::ThisNode kept the policy out is the resolver's call.
            auto policy = ustl::Option<AllocPolicy const &>{};
            AllocState *state = nullptr;
            auto turn = usize{0};
            if (m_home->policy) {
                policy = ustl::some_ref(*m_home->policy);
                state = &task::Thread::Current::alloc_state();
                turn = state->policy_turn();
            }
            auto const request = AllocRequest::resolve(
                m_flags, order, m_nodes,
                AllocRequest::Origin{.node = m_home->node, .cpu = Cpu::id()}, policy, turn);
            if (request.placed_by_policy()) {
                state->count_policy_turn();
            }
            // The node the walk starts from is the request's: the policy may have
            // moved it off the one begin() found, to a node of the set the
            // caller allowed. A set naming a node that is not up names nothing to
            // walk from.
            auto *const start = find_node(request.home_node());
            if (!start) {
                return ustl::err(Status::InvArgs);
            }

            // The gate first, for a request that can wait: it decides for the
            // whole machine whether such a request may go ahead now, before any
            // zone is asked.
            if (request.may_wait()) {
                if (auto const status = GATE.admit(); Status::Ok != status) {
                    return ustl::err(status);
                }
            }

            // Two passes. The first holds the request at every zone's Low
            // watermark. Only when no zone admits it there is reclaim asked for,
            // for the first zone the pass found short, and the second pass lets
            // the request down to Min (or below, for a caller that cannot block):
            // the band between Low and Min is spent only after reclaim has been
            // asked for.
            auto block = start->alloc_frames(request, AdmissionPass::Low);
            if (!block) {
                if (!m_depleted) {
                    m_depleted = block.error().depleted_zone;
                }
                // An ordinary waiting request waits here rather than spend the
                // band. A confined one does not: the gate and the watchdog count
                // memory it cannot use, so nothing is bound to end its wait, and
                // it goes on to Min and fails there like one that cannot wait.
                // Nor does any request while no watchdog has armed the gate:
                // then nothing at all is bound to end a wait.
                if (request.waits_at_low() && GATE.ends_waits()) {
                    return ustl::err(Status::ShouldWait);
                }
                block = start->alloc_frames(request, AdmissionPass::Min);
            }
            if (!block) {
                return ustl::err(Status::OutOfMem);
            }

            prepare_alloc(**block, request);
            return ustl::ok(*block);
        }

      private:
        Gaf const m_flags;

        /// The nodes the caller allows; the policy may narrow them per block.
        NodeMask const m_nodes;

        /// None until begin().
        ustl::Option<Home> m_home;

        /// The first zone a first pass of this run found short, for the
        /// destructor to ask reclaim for.
        ustl::Option<PmZone const &> m_depleted;
    };

    /// One block back to the node that owns it, with pressure not looked at.
    auto free_block(PmFrame &frame) -> void {
        prepare_free(frame);

        // A frame goes back to the node that owns it, which the frame names,
        // and not to the node of whoever is freeing it.
        auto *const node = find_node(frame.nid());
        DEBUG_ASSERT(node, "frame {:#x} belongs to node {}, which does not exist",
                     frame_to_phys(&frame), frame.nid());

        // A release that brings the zone back to admitting a frame at its
        // Low watermark wakes one waiter: a waiting request put off at Low
        // (AllocationRun::take()) may now be served. Only at that crossing, not on
        // every release, so a zone above Low wakes nobody. The zone tells it
        // from the count its own atomic increment found, so of releases
        // racing each other and allocations, exactly the one that crossed
        // wakes. A waiter that retries and is beaten to the frame waits
        // again, for the next crossing.
        if (node->free_frames(frame)) {
            PM_ZONE_RELIEF.add(1);
            WAITERS.wake_one();
        }
    }

    auto free_blocks(PmFrame::List &list) -> void {
        list.clear_and_dispose([](PmFrame *frame) noexcept { free_block(*frame); });
    }
} // namespace

auto node_work_cpus(NodeId nid) -> CpuMask {
    DEBUG_ASSERT(nid < MAX_NODES);
    if (auto node = find_node(nid)) {
        return node->work_cpus();
    }
    return CpuMask{};
}

auto node_hard_affinity(NodeId nid) -> CpuMask const * {
    DEBUG_ASSERT(nid < MAX_NODES);
    if (auto node = find_node(nid)) {
        return &node->hard_affinity();
    }
    return nullptr;
}

auto node_soft_affinity(NodeId nid) -> CpuMask const * {
    DEBUG_ASSERT(nid < MAX_NODES);
    if (auto node = find_node(nid)) {
        return &node->soft_affinity();
    }
    return nullptr;
}

/// A zeroed page for one level of a page table, from whichever allocator is up.
/// See the declaration in pmm.hpp for why the choice lives here.
auto alloc_page_table(usize size, usize alignment, NodeId node) -> PhysAddr {
    if (pmm_enabled()) {
        // With |node| as the home, so that `node` means the same thing
        // on both sides of the handover. It used to be read only by the EarlyMem
        // branch below, which made "a table on node N" honoured before the
        // handover and silently ignored after it -- the caller's argument
        // dropped in favour of whatever node the running CPU belongs to.
        //
        // Which node a page table sits on is not cosmetic under NUMA: the CPU
        // that walks it is, by construction, one of the CPUs of the node whose
        // memory it maps, and a table walk is a chain of dependent loads that
        // the hardware cannot overlap.
        //
        // bootmem::ANY_NODE is >= MAX_NODES, which names no node, so "no
        // preference" -- every in-tree caller today -- starts on the calling
        // CPU's node, the thread's NUMA policy included (applied by
        // resolve_home()). The AllocState counter applies either way:
        // AllocationRun::take() checks it for every caller.
        //
        // Through the pipeline under mm::alloc_frames(), not the entry itself:
        // a page table is the page-table failure site's
        // (test::AllocationSite::PageTable, asked in PageTable::allocate_table())
        // and must not also count as a frame asked for with no home.
        //
        // Without Gaf::CanBlock: every caller holds a page table's spin lock
        // with interrupts off (PageTable::allocate_table(),
        // PageTableDeposits::reserve()), so it cannot block, and says so. Its
        // Min pass therefore goes a quarter below Min, as every caller that
        // cannot block does (Watermarks::floor()): a page table is what lets the
        // mapping that needs it go on.
        auto const result =
            priv::alloc_frames(Gaf::Zero, get_order(size / PAGE_SIZE), node, node_online_mask());
        if (!result) {
            return PhysAddr{0};
        }
        auto *const frame = *result;
        // Mmu, as the tables physboot built are (stamp_reserved_frames()), so
        // that a page-table page says what it is whichever allocator made it;
        // with its body cleared, so that it starts with no tables set aside
        // (MmuBody).
        frame->become<page::MmuBody>();
        return frame_to_phys(frame);
    }

    // Zeroed by hand: the boot allocator has no notion of Gaf, and a page table
    // whose unused entries are leftover bytes is a set of mappings nobody made.
    auto *table = EarlyMem::allocate<u8>(size, alignment, node, bootmem::MemoryType::PageTable);
    if (!table) {
        return PhysAddr{0};
    }
    std::fill_n(table, size, u8(0));

    // EarlyMem hands back a physmap address, which is what virt_to_phys inverts.
    return PhysMap::virt_to_phys(table);
}

auto free_page_table(PhysAddr base, usize size) -> void {
    // Nothing to do before the buddy: see the header. Freeing an EarlyMem
    // allocation would hand the boot allocator a range it never considered
    // free, and after do_handoff() there is no boot allocator left to tell.
    if (!pmm_enabled()) {
        return;
    }
    // Handed back still Mmu, as every caller of free_frames() hands frames
    // back in the role they were used in; only the buddy's insert may say
    // Pmm. Anything else here is a frame that was never a page table, which
    // the assertion below catches.
    auto *const frame = phys_to_frame(base);
    DEBUG_ASSERT(frame->is_role(page::Role::Mmu),
                 "freeing {:#x} as a page table, but its role is {}", base,
                 to_string(frame->role()));
    // A table that still has tables set aside for its large leaves would take
    // them with it, never to be freed: its owner gives them back first
    // (page_tables::X86PageTableImpl::free_tables(), through
    // discard_all_tables()).
    DEBUG_ASSERT(frame->as<page::MmuBody>().deposits == nullptr,
                 "freeing the page table {:#x} with tables still set aside for it", base);
    DEBUG_ASSERT(get_order(size / PAGE_SIZE) == frame->order(),
                 "page table {:#x} of {} bytes was allocated as a block of order {}", base, size,
                 frame->order());
    free_frames(frame);
}

auto free_frame_count() -> usize {
    usize total = 0;
    PmZone::for_each([&total](PmZone &zone) { total += zone.count_free_frames(); });
    return total;
}

auto wait_for_frame_allocation(Gaf const alloc_flags, time::Deadline const &deadline,
                               task::Interruptible const interruptible) -> ktl::Result<PmFrame *> {
    DEBUG_ASSERT(!!(alloc_flags & Gaf::CanWait), "a wait for a frame by a caller that cannot wait");
    return WAITERS.wait_then_retry(deadline, interruptible,
                                   [alloc_flags] { return alloc_frames(alloc_flags); });
}

auto set_free_memory_gate(usize const lower, usize const upper, usize const delay_level,
                          WatchSignal const watch, DelayedAllocations const delayed) -> bool {
    DEBUG_ASSERT(lower <= upper, "free-memory bounds {}..{} the wrong way round", lower, upper);
    DEBUG_ASSERT(watch == WatchSignal::Disarm || delayed == DelayedAllocations::Refuse ||
                     delay_level <= lower,
                 "a delay level {} above the lower bound {}: the gate could shut unsignalled",
                 delay_level, lower);
    return GATE.set(lower, upper, delay_level, watch, delayed);
}

auto wait_for_free_memory_signal(time::Deadline const &deadline) -> Status {
    return GATE.wait_signal(deadline);
}

auto clear_free_memory_signal() -> void {
    GATE.clear_signal();
}

auto wake_free_memory_watcher() -> void {
    GATE.wake_watcher();
}

/// The node the calling CPU belongs to. Called from kmalloc and
/// MemCache::allocate to resolve "no preference" into a real node, and from
/// everywhere in mm that used to ask the topology directly.
///
/// Read out of the placement table rather than through the cached pointer, and
/// not as an optimisation. That cache is a per-CPU `PmNode *`, so
/// `CURRENT_INSTANCE->m_id` dereferences the *template* copy of that pointer
/// at compile time -- it folds to `&(nullptr->m_id)`, i.e. the constant 4,
/// which then gets handed to %gs as if it were a per-CPU handle. That is a
/// wild access whichever model is in effect, and it stays wrong after the
/// pointer is set, because the fold already happened.
///
/// The table is also the only answer that works this early: nothing fills the
/// per-CPU pointer until CpuNodeMap::publish_all() runs from an init hook, while
/// allocation starts asking for a node long before that.
///
/// The table is mm's own (CpuNodeMap), seeded once at bring-up from what
/// the firmware declared. Nothing on this path asks kernel/lib/numa anything.
auto current_node() -> NodeId {
    return CpuNodeMap::node_of(CpuLocal::current_cpu());
}

auto set_thread_policy(ustl::Arc<AllocPolicy> policy) -> ustl::Arc<AllocPolicy> {
    auto *const thread = task::Thread::Current::get();
    auto &state = thread->alloc_state();
    ustl::Arc<AllocPolicy> replaced;
    {
        Guard<sync::SpinLock, IrqSave> guard{thread->get_resource_lock()};
        replaced = state.replace_policy(ustl::move(policy));
    }
    // Handed back rather than dropped here: the last reference frees the
    // policy, which is not done with interrupts off under a spin lock.
    return replaced;
}

namespace priv {
    auto alloc_frames(Gaf alloc_flags, usize const order, NodeId const home, NodeMask const &nodes)
        -> ktl::Result<PmFrame *> {
        // The flags go down whole: the request built from them answers what
        // they mean, the gate included (AllocationRun::take()).
        AllocationRun run{alloc_flags, nodes};
        if (auto const status = run.begin(home); Status::Ok != status) {
            return ustl::err(status);
        }
        return run.take(order);
    }

    auto alloc_frames_bulk(Gaf alloc_flags, usize const n, NodeId const home, NodeMask const &nodes)
        -> ktl::Result<PmFrame::List> {
        DEBUG_ASSERT(!(alloc_flags & Gaf::CanWait), "batch allocation is immediate");

        // Before the list, so that it is destroyed after the rollback: the
        // run looks at the pressure once the blocks are back.
        AllocationRun run{alloc_flags, nodes};
        if (auto const status = run.begin(home); Status::Ok != status) {
            log::trace("Failed to allocate {} frames with reason: {}", n, to_string(status));
            return ustl::err(status);
        }

        PmFrame::List list;
        auto rollback = gktl::defer([&list] { free_blocks(list); });
        for (usize i = 0; i < n; ++i) {
            auto block = run.take(0);
            if (!block) {
                log::trace("Failed to allocate {} frames with reason: {}", n,
                           to_string(block.unwrap_err()));
                return ustl::err(block.unwrap_err());
            }
            list.push_back(*block.unwrap());
        }

        rollback.cancel();
        return ustl::ok(ustl::move(list));
    }

    auto alloc_frames_fragment(Gaf alloc_flags, usize n, NodeId const home, NodeMask const &nodes)
        -> ktl::Result<PmFrame::List> {
        DEBUG_ASSERT(!(alloc_flags & Gaf::CanWait), "fragment allocation is immediate");

        // Before the list, as in alloc_frames_bulk().
        AllocationRun run{alloc_flags, nodes};
        if (auto const status = run.begin(home); Status::Ok != status) {
            log::trace("Failed to allocate frame with reason: {}", to_string(status));
            return ustl::err(status);
        }

        PmFrame::List list;
        auto rollback = gktl::defer([&list] { free_blocks(list); });
        // One bit of |n| per step, whether or not it is set. The shift used to
        // sit inside the branch that allocates, so the first clear bit was
        // never shifted out: `continue` bumped the order and tested the same
        // bit again, for ever. Any even |n| hung here -- n = 2 on its first
        // step.
        for (usize order = 0; n > 0; order += 1, n >>= 1) {
            if ((n & 1) == 0) {
                continue;
            }

            auto block = run.take(order);
            if (!block) {
                log::trace("Failed to allocate frame with reason: {}",
                           to_string(block.unwrap_err()));
                return ustl::err(block.unwrap_err());
            }
            list.push_back(*block.unwrap());
        }

        rollback.cancel();
        return ustl::ok(ustl::move(list));
    }
} // namespace priv

auto alloc_frames(Gaf const flags, usize const order, NodeId const home) -> ktl::Result<PmFrame *> {
#if MM_TEST_ALLOC_FAILURE
    // The frame site is a frame or block a caller asked for with no home
    // named, through this entry. A page table is not one: it has a site of
    // its own, and alloc_page_table() goes to the pipeline underneath this
    // so that one injected failure is not counted twice.
    if (home >= MAX_NODES && test::AllocationFailure::hit(test::AllocationSite::Frame)) {
        return ustl::err(Status::OutOfMem);
    }
#endif
    return priv::alloc_frames(flags, order, home, node_online_mask());
}

auto alloc_frames_bulk(Gaf const flags, usize const n, NodeId const home)
    -> ktl::Result<PmFrame::List> {
    return priv::alloc_frames_bulk(flags, n, home, node_online_mask());
}

auto alloc_frames_fragment(Gaf const flags, usize const n, NodeId const home)
    -> ktl::Result<PmFrame::List> {
    return priv::alloc_frames_fragment(flags, n, home, node_online_mask());
}

auto alloc_frames_contiguous(Gaf const flags, usize const n, usize const align_log2,
                             NodeId const home) -> ktl::Result<PmFrame::List> {
    DEBUG_ASSERT(!(flags & Gaf::CanWait), "contiguous allocation is immediate");
    if (n == 0 || n > (usize{1} << MAX_FRAME_ORDER)) {
        return ustl::err(Status::InvArgs);
    }

    // A block is aligned to its own size, so one big enough for the alignment
    // is aligned as asked: the order is the larger of what the count and the
    // alignment need. Bound both before get_order() so large counts never UB.
    usize align_order = 0;
    if (align_log2 > PAGE_SHIFT) {
        align_order = align_log2 - PAGE_SHIFT;
        if (align_order > MAX_FRAME_ORDER) {
            return ustl::err(Status::InvArgs);
        }
    }
    auto const order = std::max(get_order(n), align_order);
    auto const nr_frames = usize{1} << order;

    // Defer Gaf::Zero when only a prefix [0, n) of the 2^order block is kept,
    // so discarded tail pages are never zero-filled just to be returned.
    auto block_flags = flags;
    if (n < nr_frames) {
        block_flags = flags & ~Gaf::Zero;
    }
    auto const allocated = alloc_frames(block_flags, order, home);
    if (!allocated) {
        return ustl::err(allocated.unwrap_err());
    }
    auto *const block = *allocated;
    if (n < nr_frames && !!(flags & Gaf::Zero)) {
        std::memset(frame_to_virt<u8>(block), 0, n * PAGE_SIZE);
    }

    // Clear the outer block's compound offsets once so every descriptor in
    // [0, nr_frames) starts as a standalone head. Stamp the kept [0, n) prefix
    // as order-0 frames, and return the [n, nr_frames) tail in maximal aligned
    // power-of-two sub-blocks (at most one block per order) with a single
    // pressure observation at the end.
    block->clear_block();
    PmFrame::List run;
    for (usize index = 0; index < n; ++index) {
        block[index].make_block(0);
        run.push_back(block[index]);
    }
    for (usize index = n; index < nr_frames;) {
        auto const align_cap = static_cast<usize>(ustl::countr_zero(index));
        auto const size_cap = static_cast<usize>(ustl::bit_width(nr_frames - index) - 1);
        auto const sub_order = std::min(align_cap, size_cap);
        block[index].make_block(sub_order);
        free_block(block[index]);
        index += usize{1} << sub_order;
    }
    if (n < nr_frames) {
        observe_pressure();
    }
    return ustl::ok(ustl::move(run));
}

auto free_frames(PmFrame *frame) -> void {
    DEBUG_ASSERT(frame, "free requires a frame");
    // A block is returned whole, as it was handed out, and the head records
    // the order the buddy gave it. A range of memory that was never a block
    // comes in through adopt_frames(), which is told the range; a single frame
    // that was never a block may come here, as order 0, which is what init()
    // leaves in its head (the bootstrap trampoline's buffer, the boot image's
    // pages once their VMO lets them go).
    log::trace("Free frame({:X}, {})", frame_to_phys(frame), frame->order());
    free_block(*frame);
    observe_pressure();
}

auto adopt_frames(Pfn start, Pfn const end) -> void {
    // Each zone the range runs through adopts its part, which it carves into
    // blocks itself (PmZone::adopt()). A range is one node's memory -- the
    // boot handoff gives a region at a time, CpuLocal a replica, and the
    // .init sections come back after boot (EarlyMem::reclaim_init_area()) --
    // so the zones split it by type, at their bounds.
    while (start < end) {
        auto const *const first = pfn_to_frame(start);
        auto *const zone = PmZone::at(first->nid(), first->zone());
        // In every build: a zone that does not hold the frame would leave
        // |stop| at or before |start|, and the walk would hang, or go back
        // and adopt frames already free.
        ASSERT(zone && zone->start_pfn() <= start && start < zone->end_pfn(),
               "frame {:#x} is in no zone of node {}", frame_to_phys(first), first->nid());
        auto const stop = std::min(end, zone->end_pfn());
        // Each block that brings a zone back above Low wakes a waiter, as a
        // release in free_block() does.
        for (auto crossings = zone->adopt(start, stop); crossings > 0; --crossings) {
            PM_ZONE_RELIEF.add(1);
            WAITERS.wake_one();
        }
        start = stop;
    }
    observe_pressure();
}

auto pin_frame(PmFrame *const frame) -> Status {
    DEBUG_ASSERT(frame, "pin requires a frame");
    // The frame keeps the rules with the count (PageFrame::pin()); the seam
    // is where the caller's side of the contract is written down.
    return frame->pin();
}

auto unpin_frame(PmFrame *const frame) -> Status {
    DEBUG_ASSERT(frame, "unpin requires a frame");
    return frame->unpin();
}

auto split_block(PmFrame *const frame, usize const order) -> void {
    DEBUG_ASSERT(frame, "split requires a block");
    auto const whole = frame->order();
    DEBUG_ASSERT(order <= whole, "block {:#x} of order {} cannot be split into blocks of order {}",
                 frame_to_phys(frame), whole, order);
    DEBUG_ASSERT(!frame->is_role(page::Role::Pmm), "block {:#x} is split while on a free list",
                 frame_to_phys(frame));
    DEBUG_ASSERT((frame_to_pfn(frame) & ((usize{1} << whole) - 1)) == 0,
                 "frame {:#x} does not head a block of order {}", frame_to_phys(frame), whole);

    // No lock: the block is the caller's, and nothing else reads the layout
    // of a block that is on no free list. The frame does the work: the new
    // heads' orders and their tails' offsets (PmFrame::split()).
    frame->split(order);
}

auto free_frames(PmFrame::List *list) -> void {
    free_blocks(*list);
    observe_pressure();
}

auto unwire_frame(PmFrame *const frame) -> void {
    DEBUG_ASSERT(!!(frame->flags() & page::Flags::Reserved), "frame {:#x} is not reserved",
                 frame_to_phys(frame));
    DEBUG_ASSERT(frame->is_role(page::Role::None), "reserved frame {:#x} has a role",
                 frame_to_phys(frame));
    DEBUG_ASSERT(!frame->is_linked(), "reserved frame {:#x} is on a list", frame_to_phys(frame));

    // Off the books through its zone, the flag and the count together; the
    // flag alone for a frame no zone counted (memmap's bring-up marked it
    // with no zone to count it in).
    PmZone *zone = nullptr;
    if (find_node(frame->nid()) != nullptr) {
        zone = PmZone::at(frame->nid(), frame->zone());
    }
    if (zone != nullptr) {
        zone->unwire(*frame);
    } else {
        frame->clear_reserved(priv::Pipeline::wire_key());
    }
}

} // namespace ours::mm
