/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef ARCH_X86_CODE_PATCHES_HPP
#define ARCH_X86_CODE_PATCHES_HPP 1

/// Canonical x86 boot-time code-patching case identifiers shared between
/// kernel assembly patch sites and physboot's alternative selector.
#ifdef __ASSEMBLER__

// clang-format off
.set CASE_ID_X86_MEMCPY_ERMS, 1
.set CASE_ID_X86_MEMSET_ERMS, 2
// clang-format on

#else

#include <ours/types.hpp>

namespace arch {

enum class X86CodePatchCase : u64 {
    /// Replaces the >= 32-byte `rep movsq` tail in `memcpy` with `rep movsb`
    /// when CPUID advertises ERMS.
    MemcpyErms = 1,

    /// Replaces the >= 32-byte `rep stosq` tail in `memset` with `rep stosb`
    /// when CPUID advertises ERMS.
    MemsetErms = 2,
};

} // namespace arch

#endif // __ASSEMBLER__

#endif // ARCH_X86_CODE_PATCHES_HPP
