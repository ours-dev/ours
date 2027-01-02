/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <acpi/numa.hpp>
#include <cpu_topology/acpi.hpp>
#include <numa/topology.hpp>

namespace ours::cpu_topology {
namespace {
    /// Adds the processors that the entries of type |Entry| name; |id_of| reads an entry's APIC id.
    /// Entries carrying the architecture's broadcast sentinel id do not name a processor and are
    /// ignored.
    template <typename Entry>
    auto count_entries(acpi::madt::Table const &madt, Census &census, auto const id_of,
                       auto const broadcast_id) -> void {
        using acpi::madt::LocalApicFlag;

        auto const list = acpi::entries<Entry>(madt);
        for (auto const &entry: list) {
            if (!(entry.flags & (LocalApicFlag::Enabled | LocalApicFlag::OnlineCapable))) {
                continue;
            }
            auto const id = id_of(entry);
            if (id == broadcast_id) {
                continue;
            }
            if (census.topology.add(id).is_none()) {
                ++census.num_left_out;
            }
        }
        census.malformed |= list.malformed();
    }
} // namespace

auto count_cpus(acpi::madt::Table const &madt, CpuTopology::ArchId const boot) -> Census {
    constexpr auto XAPIC_BROADCAST_ID = u8{0xFF};
    constexpr auto X2APIC_BROADCAST_ID = u32{0xFFFFFFFF};

    auto census = Census{.topology = CpuTopology{boot}};
    count_entries<acpi::madt::LocalApicEntry>(
        madt, census, [](acpi::madt::LocalApicEntry const &entry) { return entry.apic_id; },
        XAPIC_BROADCAST_ID);
    count_entries<acpi::madt::LocalX2ApicEntry>(
        madt, census, [](acpi::madt::LocalX2ApicEntry const &entry) { return entry.x2apic_id; },
        X2APIC_BROADCAST_ID);
    return census;
}

auto place_cpus(acpi::srat::Table const &srat, CpuTopology const &topology) -> Placement {
    auto placement = Placement{};
    auto const status = acpi::numa::for_each_cpu_binding(
        srat, [&topology, &placement](acpi::numa::CpuBinding const &binding) {
            auto const cpu = topology.cpu_for_arch_id(binding.apic_id);
            if (cpu.is_none()) {
                ++placement.num_unknown;
                return;
            }
            if (binding.domain >= MAX_NODES) {
                ++placement.num_homeless;
                return;
            }
            ::numa::Topology::set_firmware_node(*cpu, NodeId{binding.domain});
            ++placement.num_placed;
        });
    placement.malformed = status != Status::Ok;
    return placement;
}
} // namespace ours::cpu_topology
