/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef BOOTMEM_TYPES_HPP
#define BOOTMEM_TYPES_HPP 1

#include <limits>

#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ustl/result.hpp>
#include <ustl/views/span.hpp>

namespace bootmem {
using ours::NodeId;
using ours::PhysAddr;
using ours::Status;

inline constexpr auto ANY_NODE = std::numeric_limits<NodeId>::max();

struct Range final {
    PhysAddr base{};
    usize size{};

    [[nodiscard]]
    static constexpr auto from(PhysAddr const base, usize const size)
        -> ustl::Result<Range, Status> {
        if (size == 0) {
            return ustl::err(Status::InvArgs);
        }
        if (base > PhysAddr{~0_usize} - size) {
            return ustl::err(Status::OutOfRange);
        }
        return ustl::ok(Range{.base = base, .size = size});
    }

    [[nodiscard]]
    constexpr auto end() const -> PhysAddr {
        return base + size;
    }
};

struct MemoryRegion final {
    Range range{};
    NodeId node{};
};

/// What a range of physical memory is, and when reserved, what it is reserved *for*. The type lets
/// the kernel tell a live page table from a gap in RAM and lets its frame descriptors say what they
/// hold (mm::init_memmap_reserved()).
///
/// One enum rather than a bool plus a purpose, because two fields can disagree: `Free` is a value
/// here, so a range cannot be both free and a page table. The zero value is `Unknown`, not `Free`:
/// a default-constructed or memset range reads as "reserved, purpose unrecorded", the safe
/// direction to be wrong in.
enum class MemoryType : u8 {
    /// Reserved, purpose not recorded. It keeps a range whose bytes were never set from reading as
    /// free.
    Unknown,

    /// Usable RAM that nobody has claimed.
    Free,

    /// The firmware said this is not RAM.
    FirmwareReserved,

    /// Memory-mapped device registers.
    Peripheral,

    /// The phys program's own image: physload and the modules it loaded.
    PhysImage,

    /// The OBI boot package, where the bootloader placed it.
    BootPackage,

    /// The kernel image, as physboot loaded it.
    KernelImage,

    /// Page tables describing mappings that outlive the phys program -- the
    /// tables the kernel goes on walking.
    PageTable,

    /// The handoff structures themselves, and anything the handoff has to keep
    /// alive across the jump into the kernel.
    Handoff,

    /// The kernel's own early bookkeeping, kept for the life of the kernel:
    /// node and zone descriptors, the frame memmap.
    KernelData,

    /// Reserved early and handed back to the page allocator once its one user is done with it: the
    /// boot CPU's provisional per-CPU unit, the AP trampoline buffer. Unlike KernelData these
    /// frames become the buddy's; unlike Free they must not be taken until then.
    Transient,

    /// Handed to the memory manager at EarlyMem::do_handoff(): mm owns it, and bootmem never gives
    /// it out again. The handover turns a Free range into this, so after it nothing in bootmem is
    /// Free and find_free() finds nothing; the two allocators never both own the same frames.
    Mmu,

    /// The crash record's region, which the image declares with `kernel.crashlog=<size>@<address>`.
    /// It is reserved on every boot so a panic's record written on one boot is still there on the
    /// next, and never handed to the page allocator: unlike Transient, it outlives the boot that
    /// reserved it.
    Crashlog,

    /// Not a type: the bound for arrays indexed by one, the way Role::Count and
    /// ZoneType::Count are used in this tree.
    Count,
};

[[nodiscard]]
constexpr auto to_string(MemoryType const type) -> char const * {
    switch (type) {
        case MemoryType::Unknown:
            return "unknown";
        case MemoryType::Free:
            return "free";
        case MemoryType::FirmwareReserved:
            return "firmware-reserved";
        case MemoryType::Peripheral:
            return "peripheral";
        case MemoryType::PhysImage:
            return "phys image";
        case MemoryType::BootPackage:
            return "boot package";
        case MemoryType::KernelImage:
            return "kernel image";
        case MemoryType::PageTable:
            return "page table";
        case MemoryType::Handoff:
            return "handoff";
        case MemoryType::KernelData:
            return "kernel data";
        case MemoryType::Transient:
            return "transient";
        case MemoryType::Mmu:
            return "mmu";
        case MemoryType::Crashlog:
            return "crashlog";
        case MemoryType::Count:
            break;
    }
    return "invalid";
}

/// One reserved range and what it is for.
struct Reservation final {
    Range range{};
    MemoryType type{MemoryType::Unknown};
};

/// One range plus what it is, for handing the whole memory map to a consumer
/// that should read it rather than share this allocator's live state -- see
/// PhysicalMemory::snapshot() and ours::phys::MemoryHandoff.
struct MemRange final {
    Range range{};
    MemoryType type{MemoryType::Unknown};

    /// Whether the range is claimed. `type` says by whom; this is for the
    /// callers that only need to know whether the page allocator may have it.
    [[nodiscard]]
    constexpr auto used() const -> bool {
        return type != MemoryType::Free;
    }
};

enum class AllocationDirection : u8 {
    BottomUp,
    TopDown,
};

struct AllocationRequest final {
    usize size{};
    usize alignment{};
    PhysAddr lower{};
    PhysAddr upper{};
    NodeId node{ANY_NODE};
    AllocationDirection direction{AllocationDirection::BottomUp};
    /// What the allocation is for; recorded on the reservation it creates.
    MemoryType type{MemoryType::Unknown};
};

enum class MemoryView : u8 {
    Usable,
    Free,
};

struct MemoryQuery final {
    PhysAddr lower{};
    PhysAddr upper{};
    NodeId node{ANY_NODE};
    MemoryView view{MemoryView::Usable};
};

struct PhysicalMemoryStorage final {
    ustl::views::Span<MemoryRegion> usable{};
    ustl::views::Span<Reservation> reservations{};
};

using MemoryVisitor = auto (*)(void *, MemoryRegion) -> bool;

} // namespace bootmem

namespace bootmm = bootmem;

#endif // #ifndef BOOTMEM_TYPES_HPP
