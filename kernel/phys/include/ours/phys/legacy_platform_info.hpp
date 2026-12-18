/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_PHYS_LEGACY_PLATFORM_INFO_HPP
#define OURS_PHYS_LEGACY_PLATFORM_INFO_HPP 1

#include <ours/types.hpp>

#include <string_view>

#include <obi/package_format.hpp>
#include <ustl/option.hpp>

namespace ours::phys {

/// Platform data boot-shim hands physload alongside the OBI container: what physload's arch-neutral
/// fallback paths (arch_detect_memory, ACPI RSDP) need that has not been converted into an OBI item
/// (see .agents/tasks/phys-module-and-obi-tree/DESIGN.md). Memory ranges use obi::MemoryRange, the
/// vocabulary init_memory() reads from a real OBI memory item, so a later conversion changes how
/// the data is delivered, not its shape.
///
/// Not a module-ABI boundary: boot-shim and physload are always built together from the same source
/// tree, so the same-build guarantee covers this struct's layout. The memory and ACPI members go
/// away once the OBI-item conversion lands; the two below stay.
struct LegacyPlatformInfo {
    ustl::Option<PhysAddr> acpi_rsdp;
    obi::MemoryRange const *memory_ranges;
    usize memory_range_count;

    /// The command line the legacy protocol supplied (GRUB's Multiboot2 MULTIBOOT_TAG_TYPE_CMDLINE,
    /// what the user typed in the boot menu), applied on top of the container's own Config item so
    /// a menu entry can override what was baked in at build time. Empty if the protocol carried
    /// none.
    ///
    /// It stays: an OBI container is laid out at build time and cannot be appended to at run time,
    /// so a command line that exists only at boot has no item to arrive in.
    ///
    /// Phys-only. It reaches BootOptions and stops there; it is not carried into Handoff, because
    /// vmours takes its own options from the container's Config item (ours::boot::boot_package()).
    /// It steers physload and physboot (`kernel.phys.next`, `kernel.name`, `aslr.disabled`) and
    /// nothing past them.
    std::string_view cmdline;

    /// What the bootloader called itself (MULTIBOOT_TAG_TYPE_BOOT_LOADER_NAME).
    /// Diagnostic only -- physload logs it so a boot transcript says which
    /// loader produced it.  Empty if the protocol carried none.
    std::string_view bootloader_name;
};

} // namespace ours::phys

#endif // #ifndef OURS_PHYS_LEGACY_PLATFORM_INFO_HPP
