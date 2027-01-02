/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_PRIV_SPARSE_MEMMAP_HPP
#define OURS_MM_PRIV_SPARSE_MEMMAP_HPP 1

#include <ours/assert.hpp>
#include <ours/init.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/priv/memmap.hpp>
#include <ours/mm/types.hpp>
#include <ours/status.hpp>

#include <array>
#include <bit>

#include <ustl/bit.hpp>

namespace ours::mm::priv {

/// The sparse memory model: a fixed-depth 3-level radix tree mapping each
/// section number (SecNum) to an array of FRAMES_PER_SECTION frame descriptors.
///
/// Every table level holds ENTRIES_PER_TABLE (512) pointers in one 4 KiB page
/// (9 index bits per level, 27 bits total -> 16 PiB physical address space at
/// 128 MiB per section). Using plain pointers at fixed depth avoids pointer
/// bit-packing, alignment constraints, and variable-level leaf masks.
class SparseMemMap final {
    using Self = SparseMemMap;

  public:
    /// The one instance.
    FORCE_INLINE
    static auto get() -> Self & {
        static Self MODEL;
        return MODEL;
    }

    constexpr static usize FRAMES_PER_SECTION = usize{1} << (SECTION_SHIFT - PAGE_SHIFT);

    /// How far init_memmap() rounds the tail of the last range up: one section,
    /// the unit this model allocates descriptors in.
    constexpr static usize FRAMES_PER_MEMMAP_CHUNK = FRAMES_PER_SECTION;

    constexpr static usize ENTRIES_PER_TABLE = PAGE_SIZE / sizeof(void *);

    constexpr static usize INDEX_BITS = ustl::bit_width(ENTRIES_PER_TABLE - 1);

    constexpr static usize INDEX_MASK = ENTRIES_PER_TABLE - 1;

    constexpr static usize TREE_LEVELS = 3;

    constexpr static usize MAX_SECTIONS = usize{1} << (TREE_LEVELS * INDEX_BITS);

    static_assert(std::has_single_bit(ENTRIES_PER_TABLE),
                  "radix table fan-out must be a power of two");
    static_assert(TREE_LEVELS * INDEX_BITS + SECTION_SHIFT >= MAX_PHYSADDR_BITS,
                  "radix tree must cover MAX_PHYSADDR_BITS");
    // Each section's descriptors are one array, allocated on its own, so two
    // sections' arrays need be neither adjacent nor in order. The buddy reaches
    // a block's partner by offsetting the descriptor in hand, which stays
    // defined only while both are in one array: so a max-order block must fit
    // in one section.
    static_assert(MAX_FRAME_ORDER + PAGE_SHIFT <= SECTION_SHIFT,
                  "a max-order block must not cross a memmap section");

    /// Whether the frame descriptor for |pfn| exists (the frame itself may still
    /// be a reserved hole).
    [[nodiscard]]
    FORCE_INLINE
    auto exist(Pfn pfn) const -> bool {
        return section_frames(pfn_to_secnum(pfn)) != nullptr;
    }

    [[nodiscard]] FORCE_INLINE
    auto pfn_to_frame(Pfn pfn) -> PmFrame * {
        auto *const frames = section_frames(pfn_to_secnum(pfn));
        if (!frames) {
            return nullptr;
        }
        return &frames[pfn & PFN_SECTION_MASK];
    }

    [[nodiscard]]
    FORCE_INLINE
    auto frame_to_pfn(PmFrame const *frame) const -> Pfn {
        DEBUG_ASSERT(frame != nullptr);
        auto *const frames = section_frames(frame->secnum());
        if (!frames) {
            return 0;
        }
        return secnum_to_pfn(frame->secnum()) + static_cast<Pfn>(frame - frames);
    }

    /// Ensures descriptors exist for every section overlapping the half-open
    /// physical range [start, end).
    auto add_range(PhysAddr start, PhysAddr end, NodeId nid) -> Status;

    auto remove_range(PhysAddr start, PhysAddr end, NodeId nid) -> Status;

    /// Allocates the root table. Must run before any range is added.
    INIT_CODE
    auto init() -> Status;

    auto dump() const -> void;

  private:
    template <typename Child>
    struct Table final {
        std::array<Child *, ENTRIES_PER_TABLE> entries{};
    };

    using L0Table = Table<PmFrame>;
    using L1Table = Table<L0Table>;
    using L2Table = Table<L1Table>;

    static_assert(sizeof(L0Table) == PAGE_SIZE);
    static_assert(sizeof(L1Table) == PAGE_SIZE);
    static_assert(sizeof(L2Table) == PAGE_SIZE);

    SparseMemMap() = default;
    ~SparseMemMap() = default;

    SparseMemMap(SparseMemMap const &) = delete ("there is one memory map");
    auto operator=(SparseMemMap const &) -> SparseMemMap & = delete ("there is one memory map");

    template <usize Level>
    [[nodiscard]] FORCE_INLINE
    constexpr static auto index_at(SecNum secnum) -> usize {
        static_assert(Level < TREE_LEVELS);
        return (secnum >> (Level * INDEX_BITS)) & INDEX_MASK;
    }

    [[nodiscard]]
    FORCE_INLINE
    auto section_frames(SecNum secnum) const -> PmFrame * {
        if (!m_root || secnum >= MAX_SECTIONS) {
            return nullptr;
        }
        auto *const l1 = m_root->entries[index_at<2>(secnum)];
        if (!l1) {
            return nullptr;
        }
        auto *const l0 = l1->entries[index_at<1>(secnum)];
        if (!l0) {
            return nullptr;
        }
        return l0->entries[index_at<0>(secnum)];
    }

    auto ensure_section(SecNum secnum, NodeId nid) -> Status;

    L2Table *m_root = nullptr;
};

} // namespace ours::mm::priv

#endif // #ifndef OURS_MM_PRIV_SPARSE_MEMMAP_HPP
