/// SPDX-License-Identifier: MIT

#include <ours/cpu.hpp>
#include <ours/mm/cpu_local.hpp>

#include <array>
#include <atomic>

namespace ours {

std::array<CpuMask, static_cast<usize>(Cpu::State::Count)> Cpu::STATES;
std::atomic<CpuMask> Cpu::ONLINE;

/// The CPU number lives in the per-CPU area, written when a CPU attaches to its unit.
auto Cpu::id() -> CpuNum {
    return mm::CpuLocal::current_cpu();
}

} // namespace ours
