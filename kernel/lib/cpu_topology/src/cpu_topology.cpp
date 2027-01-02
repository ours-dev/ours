/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <cpu_topology/cpu_topology.hpp>

namespace ours {
namespace {
    /// Written once while one CPU runs, and read from then on by all of them, so it has no lock.
    constinit ustl::Option<CpuTopology> MACHINE;
} // namespace

auto CpuTopology::of_machine() -> CpuTopology const & {
    DEBUG_ASSERT(MACHINE.is_some(), "the CPUs have not been counted yet");
    return *MACHINE;
}

auto CpuTopology::install(CpuTopology const &found) -> void {
    ASSERT(MACHINE.is_none(), "the CPUs are counted once");
    MACHINE = ustl::some(found);
}
} // namespace ours
