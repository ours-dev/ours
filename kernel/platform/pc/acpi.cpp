/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/assert.hpp>
#include <ours/boot/handoff.hpp>
#include <ours/init.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/platform/acpi.hpp>

#include <gktl/init_hook.hpp>
#include <logz4/log.hpp>
#include <ustl/lazy_init.hpp>
#include <ustl/util/move.hpp>

namespace ours {
FORCE_USED
acpi::TableSet *ACPI_TABLES = nullptr;

namespace {
    FORCE_USED
    ustl::LazyInit<acpi::TableSet> ACPI_TABLES_STORAGE;

    /// The physmap is a permanent linear mapping of all usable physical memory, so a translation is
    /// readable for its whole length and never unmapped (both halves of acpi::PhysMapper's
    /// contract) provided the whole range is inside the window. The firmware chooses the length (a
    /// table's own header says how long it is), so the end is checked as well as the start: the
    /// window is one linear range, and a range whose last byte is in it is in it all.
    struct PhysMapMapper final: public acpi::PhysMapper {
        auto map(PhysAddr addr, usize size) -> ktl::Result<void const *> override {
            if (size == 0 || addr + (size - 1) < addr ||
                !mm::PhysMap::is_valid_phys_addr(addr + (size - 1))) {
                return ktl::err(Status::InternalError);
            }
            if (auto ptr = mm::PhysMap::phys_to_virt<void const>(addr)) {
                return ktl::ok(ptr);
            }

            return ktl::err(Status::InternalError);
        }
    };

    PhysMapMapper MAPPER;

    FORCE_USED INIT_CODE
    auto platform_init_acpi(PhysAddr rsdp) -> void {
        DEBUG_ASSERT(!ACPI_TABLES, "Duplicated calls");
        if (auto tables = acpi::TableSet::from_rsdp(MAPPER, rsdp)) {
            ACPI_TABLES_STORAGE.init(ustl::move(tables.unwrap()));
            ACPI_TABLES = ACPI_TABLES_STORAGE.data();
        }
    }

    FORCE_USED INIT_CODE
    auto platform_init_acpi() -> void {
        // global_handoff() lives in //kernel/phys and is not reachable from the kernel proper;
        // ours::handoff() is the accessor on this side.
        //
        // acpi_rsdp is an Option: phys fills it in only when it found an RSDP, so absence (no ACPI
        // on this machine) is a legitimate state, not an error. ACPI_TABLES stays null and
        // consumers see that.
        auto const &rsdp = boot::handoff().acpi_rsdp;
        if (!rsdp.is_some()) {
            log::warn("No ACPI RSDP was handed off; skipping ACPI table setup");
            return;
        }

        platform_init_acpi(rsdp.value());
    }
    GKTL_INIT_HOOK(AcpiInit, platform_init_acpi, gktl::InitLevel::Acpi);
} // namespace

} // namespace ours
