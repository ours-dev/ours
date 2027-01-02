/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
// What ACPI says about the machine's CPUs: the MADT which there are, the SRAT which node each is
// on. The two name a CPU by its APIC id and by nothing else, so the SRAT is read against the
// numbers the MADT gave, whatever order either lists its entries in.
#ifndef CPU_TOPOLOGY_ACPI_HPP
#define CPU_TOPOLOGY_ACPI_HPP 1

#include <acpi/structures/madt.hpp>
#include <acpi/structures/srat.hpp>
#include <cpu_topology/cpu_topology.hpp>

namespace ours::cpu_topology {
/// The CPUs a MADT names.
struct Census {
    CpuTopology topology;
    /// CPUs the machine has beyond the MAX_CPU this kernel has numbers for.
    u32 num_left_out = 0;
    /// The entry list broke off at an entry that makes no sense; the CPUs before it count.
    bool malformed = false;
};

/// Numbers the CPUs of |madt| that run or may be brought to run, with |boot| as CPU 0.
///
/// Behavior: a processor is listed by an APIC or an x2APIC entry, and one listed by both is
/// counted once. An entry that is neither enabled nor online capable is a socket with nothing in
/// it.
[[nodiscard]]
auto count_cpus(acpi::madt::Table const &madt, CpuTopology::ArchId boot) -> Census;

/// What place_cpus() did with the SRAT's CPU entries.
struct Placement {
    /// CPUs whose node is recorded.
    u32 num_placed = 0;
    /// Entries about an APIC id the MADT does not list as a CPU of this machine.
    u32 num_unknown = 0;
    /// Entries that name a domain beyond the MAX_NODES this kernel holds.
    u32 num_homeless = 0;
    /// The entry list broke off at an entry that makes no sense; the CPUs before it are placed.
    bool malformed = false;
};

/// Records in numa::Topology the node that |srat| puts each CPU of |topology| on.
auto place_cpus(acpi::srat::Table const &srat, CpuTopology const &topology) -> Placement;
} // namespace ours::cpu_topology

#endif // #ifndef CPU_TOPOLOGY_ACPI_HPP
