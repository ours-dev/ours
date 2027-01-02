/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_BOOT_HANDOFF_HPP
#define OURS_BOOT_HANDOFF_HPP 1

#include <ours/phys/boot_obi.hpp>
#include <ours/phys/handoff.hpp>
#include <ours/types.hpp>

#include <ustl/views/span.hpp>

namespace ours::boot {
/// Validates and installs the phys-to-kernel handoff during kernel entry.
auto setup_handoff(PhysAddr handoff) -> void;

/// The validated handoff, the kernel's own copy.
///
/// Behavior: what it points at is named through the physmap, so it can be read for as long as the
/// kernel runs.
[[nodiscard]]
auto handoff() -> phys::Handoff const &;

/// Reconstructs the validated top-level OBI package from the retained handoff range. Panics once
/// the image has been taken (take_boot_image()).
[[nodiscard]]
auto boot_package() -> phys::BootObi::Result;

/// Takes the boot image away from the kernel, for userboot: returns its physical range (whole pages
/// from a page-aligned base; `size` is the image's own length). Once only, by
/// userabi::userboot_init(), after the kernel has read all it needs; from then on boot_package()
/// and kernel_package() panic, and the pages belong to the VMO userboot is handed.
[[nodiscard]]
auto take_boot_image() -> phys::PackagePayloadHandoff;

/// The boot-critical kernel package (a StorageKernel BootFS), viewed in place in memory the kernel
/// never reclaims; its files are valid for the life of the kernel. Its envelope() is not: that item
/// header goes with take_boot_image(), after which this panics.
[[nodiscard]]
auto kernel_package() -> phys::KernelPackage::Result;
} // namespace ours::boot

#endif // OURS_BOOT_HANDOFF_HPP
