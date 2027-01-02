/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
// The one table between the kernel's CPU numbers and the numbers the hardware gives its CPUs.
//
// It is made once, before anything asks which node a CPU is on, and never changes: the SRAT reader
// (kernel/arch/x86/mm/srat.cpp) finds the CPU a binding is about in it, and the interrupt
// controller finds where to send an interrupt. Neither numbers a CPU itself.
#ifndef CPU_TOPOLOGY_CPU_TOPOLOGY_HPP
#define CPU_TOPOLOGY_CPU_TOPOLOGY_HPP 1

#include <ours/assert.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/types.hpp>

#include <array>

#include <ustl/option.hpp>

namespace ours {
/// Which hardware CPU each CPU number is.
///
/// A number is dense: the boot CPU is 0 and the others follow in the order they are added, so
/// count() CPUs are the numbers below count(). A hardware id is whatever the machine says, as
/// sparse as it likes: an x2APIC id is 32 bits and an MPIDR is 64.
class CpuTopology {
  public:
    using ArchId = u64;

    /// A machine with the boot CPU alone.
    constexpr explicit CpuTopology(ArchId const boot) : m_count(1) {
        m_arch_ids[0] = boot;
    }

    /// Gives |id| the next number, or finds the one it has.
    ///
    /// Returns:
    ///   - Some(cpu): |id| is this CPU.
    ///   - None: all MAX_CPU numbers are taken, and |id| has none.
    [[nodiscard]]
    constexpr auto add(ArchId const id) -> ustl::Option<CpuNum> {
        if (auto const known = cpu_for_arch_id(id)) {
            return known;
        }
        if (m_count == MAX_CPU) {
            return ustl::NONE;
        }
        m_arch_ids[m_count] = id;
        return ustl::some(static_cast<CpuNum>(m_count++));
    }

    /// The CPU with the hardware id |id|, or None when this kernel has no number for it.
    [[nodiscard]]
    constexpr auto cpu_for_arch_id(ArchId const id) const -> ustl::Option<CpuNum> {
        for (auto cpu = usize{0}; cpu < m_count; ++cpu) {
            if (m_arch_ids[cpu] == id) {
                return ustl::some(static_cast<CpuNum>(cpu));
            }
        }
        return ustl::NONE;
    }

    /// The hardware id of |cpu|, which is below count().
    [[nodiscard]]
    constexpr auto arch_id_of(CpuNum const cpu) const -> ArchId {
        DEBUG_ASSERT(cpu < m_count, "CPU[{}] is not one this machine has", cpu);
        return m_arch_ids[cpu];
    }

    /// How many CPUs have a number.
    [[nodiscard]]
    constexpr auto count() const -> usize {
        return m_count;
    }

    /// The topology of the machine this kernel runs on.
    ///
    /// Pre:
    ///   - install() has run, which it has from InitLevel::CpuTopology on.
    [[nodiscard]]
    static auto of_machine() -> CpuTopology const &;

    /// Makes |found| the topology of the machine, for good.
    ///
    /// Pre:
    ///   - Called once, on the boot CPU, before any other CPU runs.
    static auto install(CpuTopology const &found) -> void;

  private:
    std::array<ArchId, MAX_CPU> m_arch_ids{};
    usize m_count;
};
} // namespace ours

#endif // #ifndef CPU_TOPOLOGY_CPU_TOPOLOGY_HPP
