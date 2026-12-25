/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Where the scheduling domains come from: the memory manager's table of which node each CPU is on,
/// read once and given to each CPU's Balancer; this is the only file of the scheduler that knows the
/// table exists.
#include <ours/assert.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/cpu_node_map.hpp>
#include <ours/task/balancer.hpp>

#include <gktl/init_hook.hpp>

namespace ours::task {
namespace {
    auto build_all_domains() -> void {
        auto const &possible = Cpu::possible_mask();
        DEBUG_ASSERT(possible.any(), "the table is built before the possible CPUs are known");
        possible.for_each([&](CpuNum const cpu) {
            Scheduler::Balancer::Current::get(cpu).set_domains(sched_domain::build_domains(
                cpu, possible, [](CpuNum const other) { return mm::CpuNodeMap::node_of(other); }));
        });
    }

    /// After the MADT parse has filled the possible mask and the node table
    /// has placed every CPU in it (CpuNodeMap::claim_possible(), at
    /// InitLevel::Irq + 1), and before the other CPUs start: main.cpp announces
    /// Threading, which runs this, and only then creates the thread that calls
    /// init_platform() and with it x86_bring_aps(). Each CPU's Balancer has been
    /// there since InitLevel::CpuLocal.
    GKTL_INIT_HOOK(InitSchedDomains, build_all_domains, gktl::InitLevel::Threading);
} // namespace
} // namespace ours::task
