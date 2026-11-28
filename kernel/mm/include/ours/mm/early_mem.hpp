/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_EARLY_HPP
#define OURS_MM_EARLY_HPP 1

#include <ours/assert.hpp>
#include <ours/init.hpp>
#include <ours/mm/cfg.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/types.hpp>
#include <ours/phys/handoff.hpp>

#include <limits>

#include <gktl/range.hpp>
#include <ustl/mem/align.hpp>

#ifdef OURS_CONFIG_MEM_HOTPLUG
#define MEM_INIT_CODE
#define MEM_INIT_DATA
#else
#define MEM_INIT_CODE INIT_CODE
#define MEM_INIT_DATA INIT_DATA
#include <algorithm>
#endif

namespace ours::mm {
class EarlyMem final {
  public:
    EarlyMem() = delete;

    /// Binds the boot memory map constructed during PMM handoff. Called once
    /// before any EarlyMem query or allocation; cleared when
    /// reclaim_init_area() returns `.init.data` (where that map lives) to the
    /// buddy allocator.
    INIT_CODE
    static auto attach(phys::BootMem *const bootmem) -> void {
        DEBUG_ASSERT(bootmem != nullptr, "EarlyMem::attach() requires a non-null bootmem");
        DEBUG_ASSERT(BOOTMEM == nullptr, "EarlyMem::attach() called twice");
        BOOTMEM = bootmem;
    }

    static auto dump() -> void;

    [[nodiscard]]
    static auto reserve(PhysAddr const base, usize const size, bootmem::MemoryType const type)
        -> Status {
        auto const range = bootmem::Range::from(base, size);
        if (range.is_err()) {
            return range.unwrap_err();
        }
        if (BOOTMEM == nullptr) {
            return Status::BadState;
        }
        return BOOTMEM->reserve(range.unwrap(), type);
    }

    [[nodiscard]]
    static auto set_node(PhysAddr const base, usize const size, NodeId const node) -> Status {
        auto const range = bootmem::Range::from(base, size);
        if (range.is_err()) {
            return range.unwrap_err();
        }
        if (BOOTMEM == nullptr) {
            return Status::BadState;
        }
        return BOOTMEM->assign_node(range.unwrap(), node);
    }

    /// Every overload takes the type explicitly rather than defaulting it. A
    /// default would be the one value nobody chose, and the whole reason the
    /// type exists is that the kernel on the far side of the handoff cannot ask
    /// what a reserved range was for -- an allocation site that does not say is
    /// a range that can never be described again.
    template <typename T = u8>
    static auto allocate(usize const count, NodeId const node, bootmem::MemoryType const type)
        -> T * {
        return allocate<T>(count, alignof(T), min_address(), max_address(), node, type);
    }

    template <typename T = u8>
    static auto allocate(usize const count, usize const alignment, NodeId const node,
                         bootmem::MemoryType const type) -> T * {
        return allocate<T>(count, alignment, min_address(), max_address(), node, type);
    }

    template <typename T = u8>
    static auto allocate(usize const count, usize const alignment, PhysAddr const lower,
                         PhysAddr const upper, NodeId const node, bootmem::MemoryType const type)
        -> T * {
        if (BOOTMEM == nullptr || count > std::numeric_limits<usize>::max() / sizeof(T)) {
            return nullptr;
        }
        auto const allocation = BOOTMEM->allocate({
            .size = sizeof(T) * count,
            .alignment = alignment,
            .lower = lower,
            .upper = upper,
            .node = node,
            .direction = bootmem::AllocationDirection::TopDown,
            .type = type,
        });
        if (allocation.is_ok()) {
            return PhysMap::phys_to_virt<T>(allocation.unwrap().base);
        }
        return nullptr;
    }

    template <typename T>
    [[nodiscard]]
    static auto deallocate(T *const pointer, usize const count) -> Status {
        if (BOOTMEM == nullptr || count > std::numeric_limits<usize>::max() / sizeof(T)) {
            return Status::BadState;
        }
        auto const range = bootmem::Range::from(PhysMap::virt_to_phys(pointer), sizeof(T) * count);
        if (range.is_err()) {
            return range.unwrap_err();
        }
        return BOOTMEM->release(range.unwrap());
    }

    /// Every reserved range and what it holds. See
    /// bootmem::PhysicalMemory::visit_reservations().
    template <typename Visitor>
    static auto visit_reservations(Visitor &&visitor) -> void {
        if (BOOTMEM == nullptr) {
            return;
        }
        BOOTMEM->visit_reservations(visitor);
    }

    template <typename Visitor>
    [[nodiscard]]
    static auto visit(bootmem::MemoryQuery const query, Visitor &&visitor) -> Status {
        if (BOOTMEM == nullptr) {
            return Status::BadState;
        }
        return BOOTMEM->visit(query, visitor);
    }

    template <typename Visitor>
    [[nodiscard]]
    static auto visit_usable(PhysAddr const lower, PhysAddr const upper, NodeId const node,
                             Visitor &&visitor) -> Status {
        return visit(
            {
                .lower = lower,
                .upper = upper,
                .node = node,
                .view = bootmem::MemoryView::Usable,
            },
            visitor);
    }

    template <typename Visitor>
    [[nodiscard]]
    static auto visit_free(PhysAddr const lower, PhysAddr const upper, NodeId const node,
                           Visitor &&visitor) -> Status {
        return visit(
            {
                .lower = lower,
                .upper = upper,
                .node = node,
                .view = bootmem::MemoryView::Free,
            },
            visitor);
    }

    static auto get_pfn_range_node(NodeId nid) -> gktl::Range<Pfn>;

    static auto count_present_frames(Pfn start, Pfn end, NodeId nid = bootmem::ANY_NODE) -> usize;

    static auto do_handoff() -> void;

    static auto reclaim_init_area() -> void;

    [[nodiscard]]
    static auto min_address() -> PhysAddr {
        if (BOOTMEM == nullptr) {
            return PhysAddr{};
        }
        return BOOTMEM->min_address();
    }

    [[nodiscard]]
    static auto max_address() -> PhysAddr {
        if (BOOTMEM == nullptr) {
            return PhysAddr{};
        }
        return BOOTMEM->max_address();
    }

  private:
    /// Deliberately not INIT_DATA: reclaim_init_area() clears this to nullptr
    /// before freeing `.init.data` (which owns the backing BootMem storage),
    /// so every guard checking `BOOTMEM == nullptr` stays valid after boot.
    static inline phys::BootMem *BOOTMEM = nullptr;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_EARLY_HPP
