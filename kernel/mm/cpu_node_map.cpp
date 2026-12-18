/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/cpu.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/cpu_node_map.hpp>
#include <ours/mm/pm_node.hpp>

#include <algorithm>

#include <gktl/init_hook.hpp>
#include <numa/topology.hpp>

namespace ours::mm {
/// MAX_NODES is the "not placed yet" sentinel; constinit keeps it there from the first instruction,
/// since current_node() reads this table before any init hook could have filled it.
constinit decltype(CpuNodeMap::NODE_OF_CPU) CpuNodeMap::NODE_OF_CPU = [] {
    decltype(CpuNodeMap::NODE_OF_CPU) value;
    std::fill(std::begin(value), std::end(value), NodeId(MAX_NODES));
    return value;
}();

auto CpuNodeMap::seed_from_firmware(NodeId const fallback, NodeMask const &nodes) -> usize {
    DEBUG_ASSERT(fallback < MAX_NODES, "the fallback node does not exist");
    DEBUG_ASSERT(nodes.test(fallback), "the fallback node is not one that exists");

    // The firmware's answer where it names a node that exists (|nodes|, not merely below MAX_NODES:
    // a proximity domain with CPUs and no memory has no PmNode behind it), the fallback otherwise.
    // This is the only place the two tables meet: afterwards the running placement is mm's and a
    // move writes only it, while the firmware's stays what the firmware said, from which a node's
    // hard affinity is built and which therefore must not follow a move.
    usize refused = 0;
    auto const seed = [fallback, &nodes, &refused](CpuNum const cpu) {
        auto const declared = numa::Topology::firmware_node(cpu);
        if (declared < MAX_NODES && nodes.test(declared)) {
            set_node_of(cpu, declared);
            return;
        }
        if (declared < MAX_NODES) {
            refused += 1;
        }
        set_node_of(cpu, fallback);
    };

    // The possible mask, and the CPU this is running on by name. The mask is empty the first time
    // this is called unless an SRAT parse has filled it, since the MADT parse runs several init
    // levels after init_pmm(); a machine that handed us no MADT still has the CPU executing this,
    // and leaving it unplaced would make current_node() answer MAX_NODES, which its callers index
    // arrays with. One walk over the union, so no CPU is counted twice. Idempotent: the later call
    // once the MADT is parsed places the CPUs that were not in the mask yet.
    auto cpus = Cpu::possible_mask();
    cpus.set(CpuLocal::current_cpu());
    cpus.for_each(seed);
    return refused;
}

auto CpuNodeMap::local_node() -> PmNode * {
    // The cache, and the only answer needed once the publish hook has run.
    if (auto *const node = Slot::get()) {
        return node;
    }

    // The miss: recompute it from the table the cache is a copy of. node_of() rather than
    // current_node(), the same expression under mm's public name, so the node layer does not depend
    // on the allocator's front door to answer a question it owns.
    auto const nid = node_of(CpuLocal::current_cpu());
    if (nid >= MAX_NODES) {
        return nullptr;
    }
    return find_node(nid);
}

auto CpuNodeMap::cache_local_node(CpuNum const cpu, PmNode *const node) -> void {
    DEBUG_ASSERT(cpu < MAX_CPU, "Invalid CPU Number");
    DEBUG_ASSERT(node, "the cache holds a node or stays a miss, never null");
    DEBUG_ASSERT(node->nid() == node_of(cpu),
                 "CPU {} is placed on node {}, so its cache cannot hold node {}", cpu, node_of(cpu),
                 node->nid());
    // move() writes another CPU's slot while that CPU may be reading it.
    std::atomic_ref<PmNode *>{Slot::get(cpu)}.store(node, std::memory_order_relaxed);
}

auto CpuNodeMap::publish(CpuNum const cpu) -> void {
    auto const nid = node_of(cpu);
    if (nid == MAX_NODES) {
        // Not claimed yet. Node bring-up claims only the CPU it runs on;
        // claim_possible() and the NUMA topology parse claim the rest.
        return;
    }

    auto *const node = find_node(nid);
    DEBUG_ASSERT(node, "CPU {} was claimed by node {}, which does not exist", cpu, nid);

    node->add_cpu(cpu, CpuPlacementKey{});
    // The node's init() builds the hard affinity from numa::Topology::firmware_node() when the node
    // is made; a CPU published here joins it the same way, so the node's mask matches the
    // firmware's table whenever the CPU was claimed.
    node->join_hard_affinity(cpu, CpuPlacementKey{});
    cache_local_node(cpu, node);
}

/// Publishes each CPU's node into its per-CPU slot, now that the slots exist. Not through move():
/// node bring-up has already claimed every CPU with seed_from_firmware(), so move() finds the old
/// and new ids equal and returns before it reaches the cache, which is for a CPU moving between
/// nodes at run time. The first publish is unconditional. The running CPU is covered by name, as
/// node bring-up covers it: the possible mask is filled by the MADT parse (platform_init_apic(),
/// InitLevel::Irq), three levels after this hook, so a walk of it alone publishes nothing.
auto CpuNodeMap::publish_all() -> void {
    Cpu::possible_mask().for_each(&CpuNodeMap::publish);
    publish(CpuLocal::current_cpu());
}

/// Every CPU the MADT reported gets a node, before any of them runs. Node bring-up claims only the
/// CPU it runs on, since the possible mask is filled by the MADT parse (platform_init_apic(),
/// InitLevel::Irq) long after the PMM, and the only other claimant, the SRAT parse, is absent from
/// a kernel built without NUMA or on a machine without an SRAT; a CPU left on the MAX_NODES
/// sentinel would index m_node_caches one past the end at its first kmalloc(). A CPU no topology
/// source placed goes where the boot CPU went: the first node that owns memory, the fallback node
/// bring-up chose, and on a machine without an SRAT the only node there is.
auto CpuNodeMap::claim_possible() -> void {
    auto const fallback = node_of(CpuLocal::current_cpu());
    DEBUG_ASSERT(fallback < MAX_NODES, "the boot CPU has no node");

    // The seed is idempotent: a CPU the firmware placed keeps that node, and one it did not lands
    // on |fallback|; running it again once the MADT has been parsed places the CPUs not in the
    // possible mask during init_pmm(). The count is dropped on purpose: node bring-up already said
    // it for every CPU the firmware bound. node_online_mask() keeps CPUs on nodes that have a
    // PmNode.
    auto _ = seed_from_firmware(fallback, node_online_mask());
    Cpu::possible_mask().for_each(&CpuNodeMap::publish);
}

auto CpuNodeMap::move(CpuNum const cpu, NodeId const new_nid) -> void {
    DEBUG_ASSERT(cpu < MAX_CPU);
    DEBUG_ASSERT(new_nid < MAX_NODES);

    auto const old_nid = node_of(cpu);
    if (old_nid == new_nid) {
        return;
    }

    auto *const target = find_node(new_nid);
    DEBUG_ASSERT(target != nullptr, "cannot move CPU {} to absent node {}", cpu, new_nid);
    if (target == nullptr) {
        return;
    }

    if (old_nid != MAX_NODES) {
        if (auto *const node = find_node(old_nid)) {
            node->remove_cpu(cpu, CpuPlacementKey{});
        }
    }

    // The table before the cache, because the cache asserts it agrees with the table. Neither
    // node's lock is held across both: the two masks are separate invariants, and a CPU appearing
    // in neither for an instant is what a reader of PmNode::work_cpus(), which takes a copy,
    // already tolerates.
    set_node_of(cpu, new_nid);
    target->add_cpu(cpu, CpuPlacementKey{});
    cache_local_node(cpu, target);
}

/// Once per-CPU storage exists, so an allocation with no home can be made at all. main.cpp
/// announces CpuLocal right after CpuLocal::init() returns, and that call runs every hook from
/// CpuLocal up to the next level, so a hook at CpuLocal and one at CpuLocal + 1 run in the same
/// call; the + 1 only orders this one after any hook registered at exactly CpuLocal.
GKTL_INIT_HOOK(PublishCpus, CpuNodeMap::publish_all, gktl::InitLevel::CpuLocal + 1);

/// After InitLevel::Irq, where the MADT parse fills the possible mask, and
/// before InitLevel::Platform, where x86_bring_aps() starts the CPUs in it.
GKTL_INIT_HOOK(ClaimPossibleCpus, CpuNodeMap::claim_possible, gktl::InitLevel::Irq + 1);

} // namespace ours::mm
