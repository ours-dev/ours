// SPDX-License-Identifier: MIT

#include <arch/x86/processor.hpp>

#include <cstdlib>

auto main() -> int {
    arch::X86CpuInfo cpu;
    cpu.init();

    // Exercise both a populated and an absent/set-independent feature query.
    // The result intentionally depends on the executing CPU.
    auto const pcid = cpu.feature().has_feature(arch::CpuFeatureType::Pcid);
    auto const la57 = cpu.feature().has_feature(arch::CpuFeatureType::La57);
    if (pcid && !cpu.feature().has_feature(arch::CpuFeatureType::Pcid)) {
        std::abort();
    }
    if (la57 && !cpu.feature().has_feature(arch::CpuFeatureType::La57)) {
        std::abort();
    }

    // Verify InvariantTsc detection reads extended leaf 0x80000000 / 0x80000007:EDX[8] rather than
    // comparing 0x80000007 against basic max leaf 0 (T-0057).
    arch::X86CpuFeature inv_tsc;
    inv_tsc.init_from([](u32 leaf, u32, u32 &eax, u32 &ebx, u32 &ecx, u32 &edx) {
        eax = ebx = ecx = edx = 0;
        if (leaf == 0) {
            eax = 0x20;
        } else if (leaf == 0x80000000U) {
            eax = 0x80000008U;
        } else if (leaf == 0x80000007U) {
            edx = u32{1} << 8;
        }
    });
    if (!inv_tsc.has_feature(arch::CpuFeatureType::InvariantTsc)) {
        std::abort();
    }

    arch::X86CpuFeature no_ext;
    no_ext.init_from([](u32 leaf, u32, u32 &eax, u32 &ebx, u32 &ecx, u32 &edx) {
        eax = ebx = ecx = edx = 0;
        if (leaf == 0) {
            eax = 0x20;
        } else if (leaf == 0x80000000U) {
            eax = 0x80000006U;
        } else if (leaf == 0x80000007U) {
            edx = u32{1} << 8;
        }
    });
    if (no_ext.has_feature(arch::CpuFeatureType::InvariantTsc)) {
        std::abort();
    }
    return 0;
}
