/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/cpu.hpp>
#include <ours/init.hpp>
#include <ours/platform/acpi.hpp>

#include <acpi/structures/madt.hpp>
#include <arch/x86/apic/id.hpp>
#include <cpu_topology/acpi.hpp>
#include <gktl/init_hook.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    /// The machine's CPUs as the MADT lists them. A machine without one has the CPU this runs on.
    INIT_CODE
    auto find_cpus(CpuTopology::ArchId const boot) -> cpu_topology::Census {
        auto *const tables = get_acpi_tables();
        if (tables == nullptr) {
            return {.topology = CpuTopology{boot}};
        }
        auto const *const madt = tables->find<acpi::madt::Table>();
        if (madt == nullptr) {
            return {.topology = CpuTopology{boot}};
        }
        return cpu_topology::count_cpus(*madt, boot);
    }

    /// Numbers every CPU the machine may run. It needs the firmware's tables and nothing of the
    /// interrupt controllers, so it comes before all that is sized or placed by CPU: the node each
    /// is on, the per-CPU units, the schedulers.
    INIT_CODE
    auto init_cpu_topology() -> void {
        auto const census = find_cpus(arch::current_apic_id());
        if (census.malformed) {
            log::warn("cpu: the MADT's list of CPUs is cut short; those before the cut are used");
        }
        if (census.num_left_out != 0) {
            log::warn("cpu: this kernel holds {} CPUs; {} more stay off", MAX_CPU,
                      census.num_left_out);
        }

        CpuTopology::install(census.topology);
        for (auto cpu = CpuNum{0}; cpu < census.topology.count(); ++cpu) {
            Cpu::set_state(cpu, Cpu::State::Possible);
        }
        log::info("cpu: the machine has {} CPU(s), and the boot CPU is APIC {:#x}",
                  census.topology.count(), census.topology.arch_id_of(0));
    }
    GKTL_INIT_HOOK(CpuTopologyInit, init_cpu_topology, gktl::InitLevel::CpuTopology);
} // namespace
} // namespace ours
