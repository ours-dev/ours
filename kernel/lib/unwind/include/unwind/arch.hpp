/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef UNWIND_ARCH_HPP
#define UNWIND_ARCH_HPP 1

#include <cstddef>
#include <cstdint>

namespace unwind {

/// Architecture-specific DWARF register numbers and initial CFA defaults used
/// by the CFI evaluator. Parameterizing the unwinder over this descriptor keeps
/// generic unwinding code free of hardcoded x86-64 register numbers while still
/// allowing host tests to exercise every supported architecture.
struct DwarfArch final {
    /// DWARF register number for the frame pointer (x86-64 RBP=6, ARM64 X29=29, RISC-V s0=8).
    std::uint64_t fp_reg;
    /// DWARF register number for the stack pointer (x86-64 RSP=7, ARM64 SP=31, RISC-V sp=2).
    std::uint64_t sp_reg;
    /// Default return-address column when CIE does not override it (x86-64 RIP=16, ARM64 X30=30,
    /// RISC-V ra=1).
    std::uint64_t ra_reg;
    /// Default initial CFA offset from `sp_reg` before CIE instructions run (8 on x86-64 where
    /// `call` pushes the return address; 0 on ARM64 and RISC-V where the link register holds it).
    std::int64_t initial_cfa_offset;

    /// Upper bound on DWARF register indices tracked in the rule table, covering
    /// x86-64 (0..16), ARM64 (0..31), and RISC-V (0..31).
    static constexpr std::size_t MAX_RULES = 34;
};

inline constexpr DwarfArch X86_64_ARCH = {
    .fp_reg = 6,
    .sp_reg = 7,
    .ra_reg = 16,
    .initial_cfa_offset = 8,
};

inline constexpr DwarfArch ARM64_ARCH = {
    .fp_reg = 29,
    .sp_reg = 31,
    .ra_reg = 30,
    .initial_cfa_offset = 0,
};

inline constexpr DwarfArch RISCV64_ARCH = {
    .fp_reg = 8,
    .sp_reg = 2,
    .ra_reg = 1,
    .initial_cfa_offset = 0,
};

/// Returns the DWARF register trait matching the target architecture being built.
[[nodiscard]]
inline constexpr auto native_arch() noexcept -> DwarfArch {
#if defined(ARCH_ARM)
    return ARM64_ARCH;
#elif defined(ARCH_RISCV)
    return RISCV64_ARCH;
#else
    return X86_64_ARCH;
#endif
}

} // namespace unwind

#endif // #ifndef UNWIND_ARCH_HPP
