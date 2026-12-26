/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Builds the per-CPU scheduling domain hierarchy from the memory manager's CPU-to-node map.
#include <ours/assert.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/cpu_node_map.hpp>
#include <ours/task/scheduler.hpp>

#include <gktl/init_hook.hpp>
#include <sched_domain/sched_domain.hpp>

namespace ours::task {
namespace {
    constinit sched_domain::TopologyStorage TOPOLOGY{};

    auto build_all_domains() -> void {
        auto const &possible = Cpu::possible_mask();
        DEBUG_ASSERT(possible.any(), "the table is built before the possible CPUs are known");
        sched_domain::build_node_topology(
            TOPOLOGY, possible, [](CpuNum const cpu) { return mm::CpuNodeMap::node_of(cpu); });
        possible.for_each([](CpuNum const cpu) {
            Scheduler::of(cpu).set_topology(TOPOLOGY.sched_domain(cpu), TOPOLOGY.llc_domain(cpu));
        });
    }

    GKTL_INIT_HOOK(InitSchedDomains, build_all_domains, gktl::InitLevel::Threading);
} // namespace
} // namespace ours::task
