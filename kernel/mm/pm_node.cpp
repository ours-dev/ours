#include <ours/assert.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/early_mem.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/pm_zone.hpp>
#include <ours/panic.hpp>
#include <ours/sync/spin_lock.hpp>

#include <algorithm>

#include <arch/auto_interrupt_disabler.hpp>
#include <logz4/log.hpp>
#include <numa/topology.hpp>
#include <ustl/function/bind.hpp>
#include <ustl/mem/object.hpp>
#include <ustl/util/enum_sequence.hpp>
namespace ours::mm {
/// Chains the zones of every node in |order| behind this node's own, in the order given. Each
/// remote node contributes its own zones from its highest type down (push_zones_of()), and each
/// node once. The order is derived by numa::build_fallback_orders(), asked once by bring-up; what
/// arrives here is already a list of node ids.
auto ZoneList::connect(ustl::views::Span<NodeId const> const order) -> void {
    // Each node's zones once: a hop given twice would put its zones in the
    // walk twice, and every allocation that falls back that far would ask
    // them twice.
    NodeMask chained;
    for (auto const next: order) {
        DEBUG_ASSERT(next != m_nid, "node {} was given itself as a fallback hop", m_nid);
        DEBUG_ASSERT(find_node(next), "node {} is a fallback hop but was not brought up", next);
        DEBUG_ASSERT(!chained.test(next), "node {} appears twice in node {}'s fallback order", next,
                     m_nid);
        chained.set(next);
        push_zones_of(next);
    }
}

auto ZoneList::dump_fallback() const -> void {
    log::debug("Node[{}-fallback]", m_nid);
    for (auto const *const zone: m_fallback) {
        log::debug("    Node-{}| ZoneType-{:<6}| [0x{:X}, 0x{:X})", zone->which_node(),
                   to_string(zone->zone_type()), zone->start_pfn(), zone->end_pfn());
    }
}

PmNode::PmNode(NodeId nid)
    : m_canary(this)
    , m_id(nid)
    , m_hard_affinity()
    , m_soft_affinity()
    , m_start_pfn()
    , m_zone_list(nid)
    , m_page_queues()
    , m_short_zones(0) {}

namespace {
    /// Whether an allocation made here may wait for the other CPUs, as Gaf::CanBlock says it may. A
    /// CPU alone has none to wait for: the boot allocates with interrupts off until there are more.
    [[maybe_unused]]
    auto may_block_here() -> bool {
        if (Cpu::num_online_cpus() == 1) {
            return true;
        }
        if (arch::irqs_disabled()) {
            return false;
        }
        // The count is this CPU's: off, so that it is read where the caller runs.
        arch::AutoInterruptDisabler const pinned;
        return sync::SpinLock::num_held_cpu() == 0;
    }
} // namespace

auto PmNode::alloc_frames(AllocRequest const &request, AdmissionPass const pass)
    -> ustl::Result<PmFrame *, BlockFailure> {
    m_canary.verify<Self>();
    DEBUG_ASSERT(request.home_node() == m_id, "node {} was handed a request whose home is node {}",
                 m_id, request.home_node());

    DEBUG_ASSERT(!request.may_block() || may_block_here(),
                 "an allocation with Gaf::CanBlock where the caller cannot block");

    ustl::Option<PmZone const &> depleted_zone;
    for (auto &zone: m_zone_list.candidates(request)) {
        // Taking the block would leave the zone's buddy below the pass's floor.
        // Short for this request, unless the zone's caches make it up: passed
        // over, and the first such zone named in the failure, should the walk
        // fail.
        if (!zone.admits(request.order(), pass, request.may_block(), request.highest_zone())) {
            if (auto const cached = zone.alloc_cached(request.order(), pass, request.may_block(),
                                                      request.highest_zone())) {
                return ustl::ok(&cached.value());
            }
            if (!depleted_zone) {
                depleted_zone = ustl::some_ref(zone);
            }
            continue;
        }

        auto const block = zone.alloc_frames(request.order());
        if (!block) {
            if (request.order() == 0 && !depleted_zone && zone.shortfall_to_high() != 0) {
                depleted_zone = ustl::some_ref(zone);
            }
            continue;
        }

        return ustl::ok(&block.value());
    }

    return ustl::err(BlockFailure{.depleted_zone = depleted_zone});
}

auto PmNode::free_frames(PmFrame &frame) -> void {
    m_canary.verify<Self>();
    DEBUG_ASSERT(frame.nid() == m_id, "frame {:#x} of node {} was returned to node {}",
                 frame_to_phys(&frame), frame.nid(), m_id);

    auto *const zone = m_zone_list.local_zone(frame.zone());
    DEBUG_ASSERT(zone, "frame {:#x} is in no zone", frame_to_phys(&frame));

    zone->free_frames(frame);
}

auto PmNode::mark_short(PmZone const &zone) -> bool {
    m_canary.verify<Self>();
    DEBUG_ASSERT(zone.which_node() == m_id, "a zone of node {} was marked short on node {}",
                 zone.which_node(), m_id);

    // The bits carry no other data with them (the take reads the zones' counts afresh), so the
    // order only has to keep each read-modify-write whole, which any order does. acq_rel is the
    // order the record has in the reclaimer.
    return m_short_zones.fetch_or(ShortZones::bit_of(zone.zone_type()),
                                  std::memory_order_acq_rel) == 0;
}

auto PmNode::take_short_zones() -> ShortZones {
    m_canary.verify<Self>();

    return ShortZones{m_short_zones.exchange(0, std::memory_order_acq_rel)};
}

auto PmNode::drain_short_zones(ShortZones const marked) -> usize {
    m_canary.verify<Self>();

    usize wanted = 0;
    m_zone_list.for_each_local_zone([marked, &wanted](PmZone &zone) {
        if (marked.contains(zone.zone_type())) {
            zone.drain_every_pcpu();
            // Read now: the mark says an allocation found the zone short, not how short it is.
            wanted += zone.shortfall_to_high();
        }
    });
    return wanted;
}

auto PmNode::contains(usize const order, ZoneType const type) -> bool {
    m_canary.verify<Self>();

    auto *const zone = m_zone_list.local_zone(type);
    if (!zone) {
        return false;
    }
    return zone->contains(order);
}

auto PmNode::dump() const -> void {
    // TODO(SmallHuaZi) merge them to a log sentence.
    // The node's own present and reserved counts went: they were the sum of
    // its zones' and only this function read them. The per-zone lines below
    // carry the same information, once each.
    log::info(
        R"(Node[{}]: 
                start pfn: {}
                spanned frames: {}
            )",
        m_id, m_start_pfn, m_spanned_frames.load());

    m_zone_list.for_each_local_zone([](PmZone &zone) {
        log::info(R"(ZoneType[{}]: 
                    start pfn: {}
                    spanned frames: {}
                    present frames: {}
                    reserved frames: {}
                )",
                  to_string(zone.zone_type()), zone.start_pfn(), zone.spanned_frames(),
                  zone.present_frames(), zone.reserved_frames());
    });
}

auto PmNode::add_cpu(CpuNum const cpu, CpuPlacementKey) -> void {
    m_canary.verify<Self>();
    DEBUG_ASSERT(cpu < MAX_CPU);

    Guard<sync::SpinLock, IrqSave> guard{get_lock()};
    m_work_cpus.set(cpu);
}

auto PmNode::remove_cpu(CpuNum const cpu, CpuPlacementKey) -> void {
    m_canary.verify<Self>();
    DEBUG_ASSERT(cpu < MAX_CPU);

    Guard<sync::SpinLock, IrqSave> guard{get_lock()};
    m_work_cpus.set(cpu, 0);
}

auto PmNode::join_hard_affinity(CpuNum const cpu, CpuPlacementKey) -> void {
    m_canary.verify<Self>();
    DEBUG_ASSERT(cpu < MAX_CPU);

    if (numa::Topology::firmware_node(cpu) == m_id) {
        m_hard_affinity.set(cpu);
    }
}

} // namespace ours::mm
