/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef ARCH_ARM_TICK_HPP
#define ARCH_ARM_TICK_HPP 1

// Reached only through <arch/tick.hpp>'s own #include, after Tick's shape is declared there; do not
// include this file directly.

namespace arch {

// Physical counter (CNTPCT_EL0) rather than the virtual one (CNTVCT_EL0): the kernel is privileged
// software, not a hypervisor guest, so there is no CNTVOFF_EL2 offset to apply.
inline auto Tick::get() -> Tick {
    usize count;
    asm volatile("mrs %0, cntpct_el0" : "=r"(count));
    return {.value = count};
}

} // namespace arch

#endif // ARCH_ARM_TICK_HPP
