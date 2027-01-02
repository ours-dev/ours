/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef ARCH_X86_APIC_ID_HPP
#define ARCH_X86_APIC_ID_HPP 1

#include <ours/types.hpp>

namespace arch {
/// The APIC id of the CPU this runs on, read from the CPU itself.
///
/// Behavior: it is the x2APIC id where CPUID leaf 0xB has one, all 32 bits of it, and the initial
/// APIC id of leaf 1 otherwise. Both are what the firmware's tables name the CPU by, and neither
/// needs the local APIC mapped or in any mode.
[[nodiscard]]
inline auto current_apic_id() -> u32 {
    constexpr auto FEATURES = u32{0x1};
    constexpr auto EXTENDED_TOPOLOGY = u32{0xB};

    struct Leaf {
        u32 eax;
        u32 ebx;
        u32 ecx;
        u32 edx;
    };
    auto const read = [](u32 const leaf) {
        auto out = Leaf{};
        asm volatile("cpuid"
                     : "=a"(out.eax), "=b"(out.ebx), "=c"(out.ecx), "=d"(out.edx)
                     : "a"(leaf), "c"(0));
        return out;
    };

    // A leaf 0xB that counts no threads is there and empty.
    if (read(0).eax >= EXTENDED_TOPOLOGY) {
        if (auto const topology = read(EXTENDED_TOPOLOGY); topology.ebx != 0) {
            return topology.edx;
        }
    }
    return read(FEATURES).ebx >> 24;
}
} // namespace arch

#endif // #ifndef ARCH_X86_APIC_ID_HPP
