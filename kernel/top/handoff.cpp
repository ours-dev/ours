/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/boot/handoff.hpp>
#include <ours/mm/init.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/panic.hpp>
#include <ours/platform/debug_console.hpp>

#include <ustl/option.hpp>

namespace ours::boot {
namespace {
    /// The kernel's own copy of the record physboot left. Its spans name the physmap, which is
    /// mapped for good; physboot's name the identity map, which goes early in the boot.
    constinit ustl::Option<phys::Handoff> HANDOFF;

    /// Whether the boot image is still the kernel's to read. Written once by take_boot_image() from
    /// userboot_init() on the laborer thread; read by boot_package() on the boot thread before the
    /// laborer is spawned, and on the laborer itself, so plain access is enough.
    enum class BootImage : u8 {
        Held,
        Taken,
    };
    BootImage BOOT_IMAGE = BootImage::Held;

    auto fits_physmap(PhysAddr const base, usize const size) -> bool {
        if (base == PhysAddr{0} || base < mm::PhysMap::PHYS_BASE) {
            return false;
        }
        auto const offset = base - mm::PhysMap::PHYS_BASE;
        return offset <= mm::PhysMap::SIZE && size <= mm::PhysMap::SIZE - offset;
    }

    /// |span| as the physmap shows it. physboot fills it in under its identity map, so the pointer
    /// in it is a physical address. Panics if the physmap does not hold all of it.
    template <typename T>
    auto through_physmap(ustl::views::Span<T const> const span) -> ustl::views::Span<T const> {
        if (span.empty()) {
            return {};
        }
        auto const base = PhysAddr{reinterpret_cast<usize>(span.data())};
        if (!fits_physmap(base, span.size() * sizeof(T))) {
            panic("A list in the kernel handoff is outside the physmap");
        }
        return {mm::PhysMap::phys_to_virt<T const>(base), span.size()};
    }

    auto boot_package_from_handoff(phys::BootPackageHandoff const &record)
        -> phys::BootObi::Result {
        if (!record.fits_within(mm::PhysMap::PHYS_BASE, mm::PhysMap::SIZE)) {
            return ustl::err(Status::BadState);
        }

        auto const *const bytes = mm::PhysMap::phys_to_virt<u8 const>(record.package.base);
        if (bytes == nullptr) {
            return ustl::err(Status::BadState);
        }
        auto const container = obi::ContainerView::from(bytes, record.package.size);
        if (container.is_err()) {
            return ustl::err(container.unwrap_err());
        }
        return phys::BootObi::from(container.unwrap());
    }
} // namespace

auto setup_handoff(PhysAddr const handoff_phys) -> void {
    if (!fits_physmap(handoff_phys, sizeof(phys::Handoff))) {
        panic("Kernel handoff is outside the physmap");
    }

    auto const *const value = mm::PhysMap::phys_to_virt<phys::Handoff>(handoff_phys);
    if (value == nullptr || !value->verify()) {
        panic("Kernel handoff is invalid");
    }
    platform::debug_console_init(value->uart);
    if (!value->boot_package.fits_within(mm::PhysMap::PHYS_BASE, mm::PhysMap::SIZE)) {
        panic("Boot package is outside the physmap");
    }
    auto const package = boot_package_from_handoff(value->boot_package);
    if (package.is_err()) {
        panic("Boot package handoff does not match OBI payloads");
    }

    auto record = *value;
    record.mem.ranges = through_physmap(record.mem.ranges);
    record.mem.mappings = through_physmap(record.mem.mappings);

    auto const status = mm::handoff_early_pmm(record.mem);
    if (status != Status::Ok) {
        panic("Failed to accept kernel handoff");
    }
    HANDOFF = ustl::some(record);
}

auto handoff() -> phys::Handoff const & {
    if (HANDOFF.is_none()) {
        panic("Kernel handoff has not been installed");
    }
    return *HANDOFF;
}

auto boot_package() -> phys::BootObi::Result {
    if (BOOT_IMAGE == BootImage::Taken) {
        panic("the boot image was read after it was handed to userboot");
    }
    return boot_package_from_handoff(handoff().boot_package);
}

auto take_boot_image() -> phys::PackagePayloadHandoff {
    ASSERT(BOOT_IMAGE == BootImage::Held, "the boot image was taken twice");
    BOOT_IMAGE = BootImage::Taken;
    return handoff().boot_package.package;
}

auto kernel_package() -> phys::KernelPackage::Result {
    auto const package = boot_package();
    if (package.is_err()) {
        return ustl::err(package.unwrap_err());
    }
    auto const item = package.unwrap().kernel_package_item();
    if (item.is_err()) {
        return ustl::err(item.unwrap_err());
    }
    // setup_handoff() checked the range lies inside the physmap.
    auto const &storage = handoff().boot_package.kernel_storage;
    if (!storage.present) {
        return ustl::err(Status::NotFound);
    }
    auto const *const bytes = mm::PhysMap::phys_to_virt<u8 const>(storage.base);
    if (bytes == nullptr) {
        return ustl::err(Status::BadState);
    }
    return phys::KernelPackage::view(item.unwrap(), {bytes, storage.size});
}
} // namespace ours::boot
