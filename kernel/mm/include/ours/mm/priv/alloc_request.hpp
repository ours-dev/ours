/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_PRIV_ALLOC_REQUEST_HPP
#define OURS_MM_PRIV_ALLOC_REQUEST_HPP 1

// CpuNum, NodeId and usize come from <ours/types.hpp>, so <ours/cpu.hpp> is not pulled in;
// <ours/mm/types.hpp> is for ZoneType, which the zone range below needs.
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/priv/alloc_policy.hpp>
#include <ours/mm/types.hpp>
#include <ours/node_mask.hpp>
#include <ours/types.hpp>

#include <ustl/option.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::mm {
/// One allocation, resolved: what the caller asked for and what the allocator worked out from it.
/// Built once, by AllocRequest::resolve(), and read, never written, by every layer below. The type
/// enforces that: the state is private and reachable only through accessors, the constructor is
/// private, and a request that differs from another is derived with with_nodes() or
/// with_zone_range(). A value one thread owns for the length of one allocation needs no
/// synchronisation, which lets the zone walk read it outside every lock. The walk's cursor is not
/// in here, since a mutable iteration position inside a read-only value is hard to reason about;
/// ZoneCandidates holds it.
class AllocRequest final {
    using Self = AllocRequest;

  public:
    /// Where an allocation comes from: the node that is to serve it and the CPU that asked. One
    /// type for the two because NodeId and CpuNum are both aliases of u32, so as two adjacent
    /// parameters a transposed call would build a request naming a CPU as its home node and a node
    /// as its initiator, silently and wrongly for the rest of the allocation. Folded into one
    /// argument, the only place left to confuse them is the brace that builds an Origin, and both
    /// writers name the fields, so a designated initialiser out of declaration order does not
    /// compile. A plain record: there is no invariant over the pair.
    struct Origin {
        /// The node serving this allocation. Not necessarily the node |cpu| is
        /// on: a caller may name a node directly, and the thread's memory policy
        /// may choose another.
        NodeId node;

        /// The CPU the request came from.
        CpuNum cpu;
    };

    /// What the caller asked for, unchanged, for logs and tests. Nothing below the request reads
    /// bits out of it: the pipeline asks the request (may_block(), may_wait(), waits_at_low(),
    /// zeroes(), is_confined()), so what each bit means is decided here. Above it, only the public
    /// entries' precondition checks read the raw flags; whether Gaf::ThisNode keeps the placement
    /// policy out is AllocRequest::resolve()'s.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto flags() const -> Gaf {
        return m_alloc_flags;
    }

    /// Frames, as a power of two. At most MAX_FRAME_ORDER; the public entry
    /// refuses anything larger before a request is built.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto order() const -> usize {
        return m_order;
    }

    /// The nodes this allocation may draw from.
    ///
    /// Never empty for a request that can succeed: an unset NodeMask answers
    /// false for every node, so the zone walk would reject everything.
    ///
    /// `Gaf::ThisNode` intersects the caller's mask with the home node.
    /// A mask that excludes the home node leaves no eligible zones.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto allowed_nodes() const -> NodeMask const & {
        return m_allowed_nodes;
    }

    /// The node whose zone order this allocation starts from.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto home_node() const -> NodeId {
        return m_origin.node;
    }

    /// The CPU the request came from.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto initiator() const -> CpuNum {
        return m_origin.cpu;
    }

    /// The lowest and the highest zone type this allocation may be served from, both bounds
    /// inclusive. Explicit because zones are not interchangeable: a Dma zone's frames are
    /// addressable by a device that cannot reach higher memory, and a Normal zone's are not. No Gaf
    /// bit names a zone, so every caller gets the whole range; the range is a value on the request,
    /// set in one place.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto lowest_zone() const -> ZoneType {
        return m_lowest_zone;
    }

    [[nodiscard]]
    FORCE_INLINE
    constexpr auto highest_zone() const -> ZoneType {
        return m_highest_zone;
    }

    /// Whether this request may use less memory than an ordinary one: its home node alone
    /// (Gaf::ThisNode), fewer nodes than its caller allowed because the thread's placement policy
    /// narrowed them (Bind), or a narrower range of zone types than Dma through Normal. A node set
    /// the caller narrowed, such as the mask a test hands mm::priv::alloc_frames() to stand in for
    /// a smaller machine, does not count.
    ///
    /// The free-memory gate and the memory watchdog count the whole machine, so they say nothing
    /// about the memory such a request can use: its zones can all be short while the machine's
    /// count is healthy, and then nothing machine-wide is bound to end a wait of its own. So it is
    /// not put off at a zone's Low when it could wait; it goes on to Min like a request that
    /// cannot, and fails there (AllocationRun::take()).
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto is_confined() const -> bool {
        return !!(m_alloc_flags & Gaf::ThisNode) || !!(m_resolved & Resolved::PolicyNarrowed) ||
               m_lowest_zone != ZoneType::Dma || m_highest_zone < ZoneType::Normal;
    }

    /// Whether the thread's placement policy placed this request: it was
    /// handed one, named no node and did not carry Gaf::ThisNode. A request
    /// the policy placed has used up one of the thread's turns
    /// (AllocState::count_policy_turn()); one it did not place has not.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto placed_by_policy() const -> bool {
        return !!(m_resolved & Resolved::PolicyPlaced);
    }

    /// Whether the caller's context permits blocking (Gaf::CanBlock). It
    /// picks the floor of the Min pass: Min for a request that may block,
    /// three quarters of Min for one that may not (Watermarks::floor()). It
    /// does not make the request wait.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto may_block() const -> bool {
        return !!(m_alloc_flags & Gaf::CanBlock);
    }

    /// Whether the caller can wait for memory (Gaf::CanWait): such a request
    /// asks the free-memory gate before any zone, and may be answered
    /// ShouldWait.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto may_wait() const -> bool {
        return !!(m_alloc_flags & Gaf::CanWait);
    }

    /// Whether a Low pass that finds no zone answers this request ShouldWait instead of going on to
    /// Min, as far as the request can say.
    ///
    /// Behavior: true for an order-0 request that can wait, is not confined (is_confined()), and
    /// allows no zone above Normal. The watchdog's levels and FrameWaiters relief cover order-0
    /// floors against a request that allows up to Normal (zone_floor_frame_count()); higher orders
    /// or higher zones have floors nothing covers, so nothing is bound to end their wait either.
    /// The gate decides the rest: with no watchdog armed, no request waits (AllocationRun).
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto waits_at_low() const -> bool {
        return m_order == 0 && may_wait() && !is_confined() && m_highest_zone <= ZoneType::Normal;
    }

    /// Whether the block is zeroed before it is handed out (Gaf::Zero).
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto zeroes() const -> bool {
        return !!(m_alloc_flags & Gaf::Zero);
    }

    /// This request restricted to |nodes|, as a new value: the way to vary a resolved request, so
    /// that the one every layer below reads is still the one AllocRequest::resolve() produced.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto with_nodes(NodeMask const &nodes) const -> Self {
        auto derived = *this;
        derived.m_allowed_nodes = nodes;
        return derived;
    }

    /// This request restricted to the zone types [|lowest|, |highest|], as a
    /// new value. Both bounds together, because a range with one end moved is
    /// still one fact.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto with_zone_range(ZoneType const lowest, ZoneType const highest) const -> Self {
        auto derived = *this;
        derived.m_lowest_zone = lowest;
        derived.m_highest_zone = highest;
        return derived;
    }

    /// Resolves a caller's ask into the request every layer below reads. Pure: everything it needs
    /// is an argument, including |origin| (the calling CPU and node) and the thread's placement
    /// policy, so the same code runs in a host test without a kernel.
    ///
    /// |policy| is the calling thread's, for an allocation that names no node; none for one that
    /// does, since a node named is the caller's choice and no policy moves it. Gaf::ThisNode keeps
    /// the policy out too: the request is its home node's alone. Otherwise the policy places it
    /// (AllocPolicy::place()): it may move the home and narrow the nodes, and a request whose nodes
    /// it narrowed is confined. |policy_turn| is how many allocations the thread handed |policy|
    /// before this one, which is what Interleave counts. The only way to build an AllocRequest from
    /// scratch, which makes "resolved" true of every request that exists.
    [[nodiscard]]
    FORCE_INLINE
    static auto resolve(Gaf const alloc_flags, usize const order, NodeMask const &nodes,
                        Origin origin, ustl::Option<AllocPolicy const &> const policy = ustl::NONE,
                        usize const policy_turn = 0) -> Self {
        auto allowed = nodes;
        auto resolved = Resolved::None;
        if (!!(alloc_flags & Gaf::ThisNode)) {
            allowed &= NodeMask::of(origin.node);
        } else if (policy) {
            auto const placement = policy->place(origin.node, nodes, policy_turn);
            origin.node = placement.home;
            allowed = placement.nodes;
            resolved |= Resolved::PolicyPlaced;
            if (allowed != nodes) {
                resolved |= Resolved::PolicyNarrowed;
            }
        }

        return Self{
            alloc_flags,
            order,
            allowed,
            origin,
            resolved,
            // No Gaf bit names a zone, so every allocation may use Dma through Normal. Movable and
            // Dynamic stay above the bound: a caller that has not said it can take movable memory
            // must not be given it.
            ZoneType::Dma,
            ZoneType::Normal,
        };
    }

  private:
    /// What resolving found out about the request that its caller's flags do
    /// not say. Set once, by resolve().
    enum class Resolved : u8 {
        None = 0,

        /// The thread's placement policy placed it (placed_by_policy()).
        PolicyPlaced = 1U << 0,

        /// The thread's placement policy left it fewer nodes than its caller
        /// allowed (Bind): the request is confined (is_confined()).
        PolicyNarrowed = 1U << 1,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Resolved);

    constexpr AllocRequest(Gaf const alloc_flags, usize const order, NodeMask const &allowed_nodes,
                           Origin const origin, Resolved const resolved, ZoneType const lowest_zone,
                           ZoneType const highest_zone)
        : m_alloc_flags(alloc_flags)
        , m_order(order)
        , m_allowed_nodes(allowed_nodes)
        , m_origin(origin)
        , m_resolved(resolved)
        , m_lowest_zone(lowest_zone)
        , m_highest_zone(highest_zone) {}

    Gaf m_alloc_flags;
    usize m_order;
    NodeMask m_allowed_nodes;

    /// Kept whole rather than unpacked into two members, so the type that keeps the node and the
    /// CPU from being confused is the one a reader of this class sees. home_node() and initiator()
    /// are the way out.
    Origin m_origin;

    Resolved m_resolved;

    ZoneType m_lowest_zone;
    ZoneType m_highest_zone;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_PRIV_ALLOC_REQUEST_HPP
