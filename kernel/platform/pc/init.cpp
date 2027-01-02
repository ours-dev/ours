/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/arch/mp.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/init.hpp>
#include <ours/platform/acpi.hpp>
#include <ours/platform/init.hpp>

#include <arch/x86/pic.hpp>
#include <gktl/init_hook.hpp>

namespace ours {
extern "C" INIT_CODE
auto init_platform_early() -> void {
    gktl::set_init_level(gktl::InitLevel::Pmm);
    platform_init_pmm();
}

FORCE_INLINE
static auto platform_init_mp() -> void {
    x86_bring_aps(Cpu::possible_mask());
}

extern "C" INIT_CODE
auto init_platform() -> void {
    platform_init_mp();
}

} // namespace ours
