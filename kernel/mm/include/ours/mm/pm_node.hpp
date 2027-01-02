/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_PM_NODE_HPP
#define OURS_MM_PM_NODE_HPP 1

#include <ours/assert.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/init.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/node_table.hpp>
#include <ours/mm/page_queues.hpp>
#include <ours/mm/pm_zone.hpp>
#include <ours/mm/priv/alloc_policy.hpp>
#include <ours/mm/priv/alloc_request.hpp>
#include <ours/mm/priv/zone_candidates.hpp>
#include <ours/node_mask.hpp>
#include <ours/sync/spin_lock.hpp>

#include <array>
#include <atomic>
#include <concepts>
#include <type_traits>
#include <utility>

#include <gktl/canary.hpp>
#include <ktl/result.hpp>
#include <ustl/collections/intrusive/slist.hpp>
#include <ustl/collections/static_vec.hpp>
#include <ustl/function/bind.hpp>
#include <ustl/function/invoke.hpp>
#include <ustl/iterator/traits.hpp>
#include <ustl/mem/address_of.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>
#include <ustl/util/pair.hpp>
#include <ustl/views/span.hpp>

namespace ours::mm {
class CpuNodeMap;
class PmNode;

/// A pass to a node's CPU bookkeeping (PmNode::add_cpu(), remove_cpu(), join_hard_affinity()).
/// CpuNodeMap keeps the table, the nodes' masks and the per-CPU cache in step, so it is the one
/// that makes a key; the node makes one too, for the hard affinity it builds when it is made. A
/// friend would open every private member; the key opens these three calls.
class CpuPlacementKey {
    friend class CpuNodeMap;
    friend class PmNode;
    CpuPlacementKey() = default;
};

/// A node's zones as its allocations see them: its own, which are its row of PmZone's table, and
/// the fallback order an allocation looks through: this node's own zones first, then every other
/// node's, nearest first, each node's from its highest zone type down. Only the fallback order is
/// kept here; the node's own zones are read from the table, their one record.
class ZoneList {
    using Self = ZoneList;

  public:
    using ZoneRef = PmZone *;
    using Zones = ustl::views::Span<ZoneRef const>;

    explicit ZoneList(NodeId nid) : m_fallback(), m_nid(nid) {}

    /// This node's zone of |ztype|, or null when the node has none.
    [[nodiscard]]
    FORCE_INLINE
    auto local_zone(ZoneType ztype) const -> ZoneRef {
        return PmZone::at(m_nid, ztype);
    }

    /// This node's own zones in type order, skipping the types it has none of.
    template <typename F>
        requires std::invocable<F, PmZone &>
    auto for_each_local_zone(F &&f) const -> void {
        for (auto *const zone: PmZone::row(m_nid)) {
            if (zone) {
                f(*zone);
            }
        }
    }

    /// Visits the zones in fallback order: this node's own first, then the remote ones in the order
    /// connect() was given. A callback returning void visits every zone; one returning a value
    /// stops at the first result that tests true and yields it, which makes this "take from the
    /// first zone that can spare it" and not only a traversal. Defined in the header because it is
    /// a template.
    template <typename F>
    auto for_each_zone(F &&f) const -> std::invoke_result_t<F, PmZone &> {
        using Result = std::invoke_result_t<F, PmZone &>;
        if constexpr (std::is_void_v<Result>) {
            for (auto *const zone: m_fallback) {
                f(*zone);
            }
        } else {
            for (auto *const zone: m_fallback) {
                if (auto result = f(*zone)) {
                    return result;
                }
            }
            return Result{};
        }
    }

    /// The node's row of the table, by type, holes included, for a walk that
    /// filters as it goes.
    [[nodiscard]]
    FORCE_INLINE
    auto local_zones() const -> Zones {
        return PmZone::row(m_nid);
    }

    /// The fallback order.
    [[nodiscard]]
    FORCE_INLINE
    auto fallback() const -> Zones {
        return Zones{m_fallback.data(), m_fallback.size()};
    }

    /// Eligible zones in fallback order. Availability is decided by each zone.
    [[nodiscard]]
    FORCE_INLINE
    auto candidates(AllocRequest const &request) const -> ZoneCandidates {
        return ZoneCandidates{fallback(), request};
    }
    [[nodiscard]]
    auto candidates(AllocRequest const &&) const -> ZoneCandidates = delete;

    auto dump_fallback() const -> void;

  private:
    /// Only the node that owns the list builds it, at bring-up: every allocation walks the fallback
    /// order without a lock, on the premise that nothing writes it after boot, which the two
    /// builders being reachable from the node alone keeps.
    friend class PmNode;

    /// Puts this node's own zones, its row of the table, at the head of the
    /// fallback order, from the highest type down -- before connect() appends
    /// anyone else's.
    auto take_local_zones() -> void {
        DEBUG_ASSERT(m_fallback.size() == 0, "node {}'s own zones taken twice, or after connect()",
                     m_nid);
        push_zones_of(m_nid);
    }

    /// Chains the zones of every node in |order| behind this node's own, in the order given, each
    /// node's from its highest type down. The order comes from numa::build_fallback_orders(); this
    /// appends what it is handed.
    auto connect(ustl::views::Span<NodeId const> order) -> void;

    FORCE_INLINE
    auto push_fallback(PmZone *zone) -> void {
        auto const pushed = m_fallback.push_back(zone);
        DEBUG_ASSERT(pushed, "fallback order overflowed its {} zones", MAX_ZONES);
    }

    /// Appends node |nid|'s zones to the fallback order from its highest type down, skipping the
    /// types it has none of. Highest first because the zones are not interchangeable in the other
    /// direction: any request may be served from a high zone, but only a low one can serve a
    /// request with an address limit (a device that reaches only the first 16 MiB, or 4 GiB), so
    /// taking ordinary requests from low zones first would spend the memory that has no substitute.
    /// Node first, zone second: a node's low zones are still tried before the next node's high
    /// ones, because a frame on another node costs every access, and a low zone spent costs only a
    /// later constrained request.
    auto push_zones_of(NodeId const nid) -> void {
        auto const row = PmZone::row(nid);
        for (auto type = row.size(); type > 0; --type) {
            if (auto *const zone = row[type - 1]) {
                push_fallback(zone);
            }
        }
    }

    ustl::collections::StaticVec<ZoneRef, MAX_ZONES> m_fallback;
    NodeId m_nid;
};

/// Describes a NUMA domain: its zones and the order an allocation tries them in, its page queues,
/// and the CPUs working on it. Which nodes exist is not a node's: see ours/mm/node_table.hpp. The
/// memory regions of different nodes are mutually exclusive and never overlap.
class PmNode {
    using Self = PmNode;

  public:
    static auto bootstrap(ustl::views::Span<Pfn> max_zone_pfn) -> Status;

    /// Why a walk for one block gave nothing: no zone both admitted the request at the pass's floor
    /// and had a block. What status that becomes is the caller's (ShouldWait after a Low pass a
    /// waiting request stops at, OutOfMem after the Min pass), so the failure carries only the
    /// first zone the walk passed that is short, if any, for whoever asks the reclaimer. A zone is
    /// short when it did not admit the request (taking the block would have left it below the
    /// pass's floor, so a large block can find a zone short that a single frame would not), or when
    /// an order-0 request found no frame in it while it was below its high watermark. A zone with
    /// no free block of a larger order is not short on that account alone: it may still have plenty
    /// of single frames.
    struct BlockFailure {
        ustl::Option<PmZone const &> depleted_zone = ustl::NONE;
    };

    /// The node's layer of mm::alloc_frames(): walks this node's zones in fallback order for
    /// |request|, whose home this node is, and takes one block from the first zone that admits the
    /// request in |pass| and has the block. A zone that does not admit it is passed over and, the
    /// first time, named in the failure as short. The block comes back as the zone gave it; making
    /// it ready for its owner, the free-memory gate, the thread's allocation state and the request
    /// itself are the caller's. AllocRequest::resolve() builds a request and the mm:: functions are
    /// the intended callers: a caller that builds its own request and comes here skips the gate,
    /// the allocation-state check, the order bound, the second pass and prepare_alloc(); the
    /// watermark of the pass it names still holds.
    [[nodiscard]]
    auto alloc_frames(AllocRequest const &request, AdmissionPass pass)
        -> ustl::Result<PmFrame *, BlockFailure>;

    /// Returns a block to the zone it came from, as the node's layer of mm::free_frames().
    ///
    /// Behavior: |frame| heads the block, and names the zone and the order.
    ///
    /// Pre:
    ///   - the block is this node's, and the pipeline has checked the frame (prepare_free()).
    auto free_frames(PmFrame &frame) -> void;

    /// Whether this node's zone of |type| could serve an allocation of |order| from its free lists
    /// right now; false when the node has no such zone. A snapshot, like PmZone::contains(), which
    /// answers it.
    [[nodiscard]]
    auto contains(usize order, ZoneType type) -> bool;

    auto dump() const -> void;

    FORCE_INLINE
    constexpr auto nid() const -> NodeId {
        return m_id;
    }

    /// A copy, taken under the node lock: the mask changes whenever a CPU is re-homed
    /// (CpuNodeMap::move()), so a reference could be rewritten under the caller, and a copy is the
    /// only thing that can be handed out without the lock.
    auto work_cpus() -> CpuMask {
        Guard guard{get_lock(), IrqSave};
        return m_work_cpus;
    }

    /// Records |cpu| as working on this node; remove_cpu() takes it out again. Each takes this
    /// node's lock for this node's mask and nothing else: which node a CPU is on is CpuNodeMap's
    /// table, and CpuNodeMap is the caller, which keeps the table, the two nodes' masks and the
    /// per-CPU cache in step.
    auto add_cpu(CpuNum cpu, CpuPlacementKey) -> void;
    auto remove_cpu(CpuNum cpu, CpuPlacementKey) -> void;

    /// Adds |cpu| to the hard affinity if the firmware placed it on this node. init() already does
    /// this for every CPU the firmware's table names when the node is made, and the table is
    /// complete by then (the SRAT parse fills it at PrePmm + 1, before any node exists), so this
    /// adds nothing today; it covers a firmware table filled later. For the init hooks alone, which
    /// run on the boot CPU before any other CPU is started: the mask is read without a lock for the
    /// rest of the system's life, so nothing may write it once another CPU can read it. A CPU moved
    /// between nodes at run time does not come here: the hard affinity is what the firmware said
    /// and does not follow a move.
    auto join_hard_affinity(CpuNum cpu, CpuPlacementKey) -> void;

    FORCE_INLINE
    constexpr auto hard_affinity() const -> CpuMask const & {
        return m_hard_affinity;
    }

    FORCE_INLINE
    constexpr auto soft_affinity() const -> CpuMask const & {
        return m_soft_affinity;
    }

    /// The node's zones and the order its allocations try them in, to read. Only the node builds
    /// the list, at bring-up (connect_all()); a caller gets it const, so nothing can rewrite the
    /// order the allocations walk without a lock.
    FORCE_INLINE
    constexpr auto zone_list() const -> ZoneList const & {
        return m_zone_list;
    }

    /// The queues this node's VMO pages are filed on, by kind and by age.
    FORCE_INLINE
    auto page_queues() -> PageQueues & {
        return m_page_queues;
    }

    /// Marks |zone|, which an allocation found below its floor, as short.
    ///
    /// Behavior: the node records the mark and wakes nobody, so that it does not depend on the
    /// reclaimer above it. The pipeline's observe_pressure() signals the event the reclaimer
    /// registered (set_reclaim_signal()).
    ///
    /// Returns:
    ///   - true: the first mark since take_short_zones(); the caller wakes whatever takes it.
    ///   - false: an earlier mark waits, and its wake has gone out, or goes out when the reclaimer
    ///     starts or the last Pause ends.
    ///
    /// Pre:
    ///   - |zone| is one of this node's.
    [[nodiscard]]
    auto mark_short(PmZone const &zone) -> bool;

    /// The zones a node has on record as short.
    class ShortZones final {
      public:
        ShortZones() = default;

        [[nodiscard]]
        auto empty() const -> bool {
            return m_bits == 0;
        }

        [[nodiscard]]
        auto contains(ZoneType const type) const -> bool {
            return (m_bits & bit_of(type)) != 0;
        }

      private:
        friend class PmNode;

        explicit ShortZones(u32 const bits) : m_bits(bits) {}

        [[nodiscard]]
        static constexpr auto bit_of(ZoneType const type) -> u32 {
            static_assert(NR_ZONES_PER_NODE <= 32, "a bit for each zone type in a u32");
            return u32{1} << std::to_underlying(type);
        }

        u32 m_bits = 0;
    };

    /// Takes the node's record of short zones, and leaves it empty: each mark
    /// is taken once.
    [[nodiscard]]
    auto take_short_zones() -> ShortZones;

    /// Gives |marked|, zones of this node, the free frames that the CPUs' caches hold of them.
    ///
    /// Behavior: for the requests that cannot block, which are not served from another CPU's cache.
    ///
    /// Returns:
    ///   - how many frames the zones are still short of High: what there is to reclaim.
    ///
    /// Pre:
    ///   - interrupts are on, and the caller holds no spin lock.
    auto drain_short_zones(ShortZones marked) -> usize;

    /// TA_RETURN_CAPABILITY ties the accessor to the member for the thread-safety analysis, so
    /// `TA_GUARDED(get_lock())` on the masks below and a
    /// `Guard guard{node->get_lock(), IrqSave}` at a call site name the same lock.
    TA_RETURN_CAPABILITY(m_lock)
    FORCE_INLINE constexpr auto get_lock() -> lockdep::Lock<sync::SpinLock> & {
        return m_lock;
    }

  private:
    PmNode(NodeId nid);

    ~PmNode() = default;

    PmNode(PmNode const &) = delete ("there is one for each node");
    auto operator=(PmNode const &) -> PmNode & = delete ("there is one for each node");

    /// Creates and registers a PmNode for every node in |nodes|; one of
    /// bootstrap()'s steps. See pm_node_init.cpp.
    static auto create_nodes(NodeMask const &nodes) -> Status;

    /// Gives every node in |nodes| its fallback order, from one derivation
    /// over the machine; one of bootstrap()'s steps. See pm_node_init.cpp.
    static auto connect_all(NodeMask const &nodes) -> void;

    /// Initializes this node: its span, its zones, its hard affinity, after verifying that the PFN
    /// range exists. Called by bootstrap() only; defined in pm_node_init.cpp.
    ///
    /// Requires:
    ///     1). Range [start, end) is sorted by address.
    auto init() -> Status;

    [[no_unique_address]]
    gktl::Canary m_canary;

    NodeId m_id;

    /// Held with interrupts off: CpuNodeMap::publish_all() publishes every CPU under it at
    /// InitLevel::CpuLocal + 1, long before InitLevel::Threading gives the boot CPU a thread whose
    /// preemption could be held off, and work_cpus() reads it at run time; IrqSave is right in
    /// both.
    lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct PmNodeLock>};

    /// The hardware and software CPU affinities; the rule is `m_hard_affinity & m_soft_affinity`.
    /// Not under m_lock: both are written in init(), before the node is marked Online, and the hard
    /// one once more by join_hard_affinity() from the init hooks, on the boot CPU before any other
    /// CPU is started; they are only read after that. The accessors hand out references, which a
    /// lock could not cover; the one reader outside tests, the per-CPU unit mapper
    /// (CpuLocal::Mapper), reads the hard mask once, on the boot CPU, while CpuLocal::init() lays
    /// out the units.
    CpuMask m_hard_affinity;
    CpuMask m_soft_affinity;

    /// Which CPUs work on this node. Unlike the two above it changes after bring-up
    /// (CpuNodeMap::move()), so it stays under the lock, and work_cpus() copies it out.
    CpuMask m_work_cpus TA_GUARDED(get_lock());

    Pfn m_start_pfn;

    std::atomic<usize> m_spanned_frames;

    ZoneList m_zone_list;
    PageQueues m_page_queues;

    /// The zones of this node an allocation has marked short since the reclaimer last took the
    /// record, one bit per zone type. One word, so one exchange takes the whole record and one
    /// fetch_or tells a marker whether it is the first; those two atomic read-modify-writes are its
    /// only writes.
    std::atomic<u32> m_short_zones;

    [[no_unique_address]]
    AllocPolicy m_node_policy;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_PM_NODE_HPP
