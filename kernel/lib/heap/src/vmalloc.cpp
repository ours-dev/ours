/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <heap/vmalloc.hpp>

#include <utility>

#include <logz4/log.hpp>
#include <ours/arch/aspace_layout.hpp>
#include <ours/assert.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ustl/mem/align.hpp>

namespace heap {
using ours::ARCH_VMALLOC_SIZE;
using ours::ARCH_VMALLOC_VIRT_BASE;
using ours::Status;
using ours::VirtAddr;
using ours::mm::MapOptions;
using ours::mm::MmuFlags;
using ours::mm::VmaFlags;
using ours::mm::VmArea;
using ours::mm::VmObjectPaged;

namespace {
    /// A buffer holds data. Executable, it would be a place to put code.
    constexpr auto PERMS = VmaFlags::Read | VmaFlags::Write;

    constexpr auto GUARD_SIZE = usize{PAGE_SIZE};

    /// The window, a sub-area of the kernel's root. Each buffer is a sub-area of it, and the
    /// window's own set of them is the only record of what is live. Written once, by
    /// init_vmalloc(), before a second CPU runs; what hangs below it is under the address space's
    /// lock.
    ustl::Arc<VmArea> WINDOW;
} // namespace

auto init_vmalloc() -> void {
    auto const status = ours::mm::VmAspace::kernel_aspace()->root_vma()->create_subvma(
        ARCH_VMALLOC_VIRT_BASE, ARCH_VMALLOC_SIZE, PERMS | VmaFlags::CanMapSpecific, "k:vmalloc",
        &WINDOW);
    ASSERT(Status::Ok == status, "Failed to reserve the vmalloc window");
    log::info("vmalloc: window [{:X}, {:X}), {} pages", ARCH_VMALLOC_VIRT_BASE,
              ARCH_VMALLOC_VIRT_BASE + ARCH_VMALLOC_SIZE, ARCH_VMALLOC_SIZE / PAGE_SIZE);
}

auto vmalloc(usize const size, Gaf const alloc_flags) -> ustl::Option<VmBuffer> {
    DEBUG_ASSERT(!!(alloc_flags & Gaf::CanBlock), "vmalloc() for a caller that cannot sleep");

    // The size first: near the top of the address space the round-up and the guard would wrap.
    if (!WINDOW || size == 0 || size > ARCH_VMALLOC_SIZE - GUARD_SIZE) {
        return ustl::none();
    }
    auto const mapped = ustl::round_up(size, usize{PAGE_SIZE});

    // Pinned, and mapped whole below: a fault on a kernel address is never resolved.
    ustl::Arc<VmObjectPaged> vmo;
    if (Status::Ok !=
        VmObjectPaged::create(alloc_flags, mapped, ours::mm::VmoFlags::Pinned, &vmo)) {
        return ustl::none();
    }
    vmo->set_name("vmalloc");

    // An area of its own keeps the guard empty: the window places nothing inside it, and the buffer
    // is all that is ever mapped in it.
    ustl::Arc<VmArea> area;
    if (Status::Ok != WINDOW->create_subvma(VirtAddr::Anywhere, mapped + GUARD_SIZE,
                                            PERMS | VmaFlags::CanMapSpecific, "vmalloc", &area)) {
        return ustl::none();
    }
    auto const base = area->base();
    auto const mapping = area->map_vmo(base, mapped, 0, MmuFlags::Readable | MmuFlags::Writable,
                                       PERMS, ustl::move(vmo), MapOptions::Resident, "vmalloc");
    if (mapping.is_err()) {
        auto _ = WINDOW->destroy_child(*area);
        return ustl::none();
    }
    return ustl::some(VmBuffer{
        ustl::move(area),
        std::span{reinterpret_cast<std::byte *>(std::to_underlying(base)), size},
    });
}

VmBuffer::VmBuffer(ustl::Arc<VmArea> area, std::span<std::byte> const bytes)
    : m_area(ustl::move(area)), m_bytes(bytes) {}

VmBuffer::VmBuffer(VmBuffer &&other) noexcept
    : m_area(ustl::move(other.m_area)), m_bytes(std::exchange(other.m_bytes, {})) {}

auto VmBuffer::operator=(VmBuffer &&other) noexcept -> VmBuffer & {
    if (this != &other) {
        reset();
        m_area = ustl::move(other.m_area);
        m_bytes = std::exchange(other.m_bytes, {});
    }
    return *this;
}

VmBuffer::~VmBuffer() {
    reset();
}

auto VmBuffer::reset() -> void {
    if (!m_area) {
        return;
    }
    // Unlinks the area, so that its mapping, the mapping's pages and the addresses, the guard's
    // included, are free once the last reference goes below.
    auto const status = WINDOW->destroy_child(*m_area);
    DEBUG_ASSERT(Status::Ok == status, "a vmalloc buffer was taken down by someone else");
    m_area = {};
    m_bytes = {};
}

} // namespace heap
