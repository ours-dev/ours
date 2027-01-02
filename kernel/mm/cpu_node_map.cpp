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

auto CpuNodeMap::seed(NodeId const fallback, NodeMask const &nodes) -> usize {
    DEBUG_ASSERT(fallback < MAX_NODES, "the fallback node does not exist");
    DEBUG_ASSERT(nodes.test(fallback), "the fallback node is not one that exists");

    // The only place the two tables meet: afterwards the running placement is mm's and a move
    // writes only it, while the firmware's stays what the firmware said, from which a node's hard
    // affinity is built and which therefore must not follow a move.
    usize refused = 0;
    Cpu::possible_mask().for_each([fallback, &nodes, &refused](CpuNum const cpu) {
        auto const declared = numa::Topology::firmware_node(cpu);
        if (declared < MAX_NODES && nodes.test(declared)) {
            set_node_of(cpu, declared);
            return;
        }
        if (declared < MAX_NODES) {
            refused += 1;
        }
        set_node_of(cpu, fallback);
    });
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

/// Not through move(): seed() has placed every CPU, so move() finds the old and new ids equal and
/// returns before it reaches the cache, which is for a CPU moving between nodes at run time.
auto CpuNodeMap::publish_all() -> void {
    Cpu::possible_mask().for_each([](CpuNum const cpu) {
        auto *const node = find_node(node_of(cpu));
        DEBUG_ASSERT(node, "CPU {} is on node {}, which does not exist", cpu, node_of(cpu));
        node->add_cpu(cpu, CpuPlacementKey{});
        cache_local_node(cpu, node);
    });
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

GKTL_INIT_HOOK(PublishCpus, CpuNodeMap::publish_all, gktl::InitLevel::CpuPlacement);

} // namespace ours::mm
