/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_PROTECTION_RANGES_HPP
#define OURS_MM_PROTECTION_RANGES_HPP 1

#include <ours/assert.hpp>
#include <ours/mm/types.hpp>
#include <ours/status.hpp>

#include <algorithm>
#include <functional>
#include <utility>

#include <ustl/collections/allocator.hpp>
#include <ustl/collections/btree.hpp>
#include <ustl/collections/memory_resource.hpp>
#include <ustl/result.hpp>
#include <ustl/util/move.hpp>

namespace ours::mm {
/// Tracks which MMU protection flags govern each sub-range of one VmMapping.
///
/// init() sets the tracked window, which is the mapping's range, and narrow()
/// cuts it when part of the mapping goes. update() rewrites the flags of a
/// sub-range, splitting and coalescing the underlying regions as needed.
/// Access permissions only: what the page tables say about caching belongs to
/// the object that is mapped.
///
/// Fast path: when the whole window shares a single MmuFlags regime (the case
/// for almost every VmMapping), m_regions stays empty and m_default_flags
/// holds the flags inline with zero heap allocation. The B-tree is allocated
/// lazily on the first sub-range split and cleared back to inline mode
/// whenever coalescing returns to a single regime.
///
/// Multi-region invariant: when non-empty, m_regions holds >= 2 regions
/// ordered by base, starting at m_base, strictly before m_end, with no two
/// adjacent regions carrying the same flags. Each region covers
/// [region.base, next.base) (or [region.base, m_end) for the last region).
class ProtectionRanges final {
  public:
    class Enumerator;

    ProtectionRanges() = default;

    explicit ProtectionRanges(ustl::collections::MemoryResource &resource)
        : m_regions(RegionAllocator{resource}) {}

    /// RAII two-phase update transaction: prepare_update() allocates any
    /// boundary splits while leaving permissions intact; commit() applies the
    /// new flags and coalesces locally without allocating; destroying an
    /// uncommitted PendingUpdate collapses away any unused boundary splits.
    class PendingUpdate final {
      public:
        ~PendingUpdate() {
            if (m_ranges != nullptr) {
                m_ranges->abort_update(m_base, m_end);
            }
        }

        PendingUpdate(PendingUpdate const &) = delete;
        auto operator=(PendingUpdate const &) -> PendingUpdate & = delete;

        PendingUpdate(PendingUpdate &&other) noexcept
            : m_ranges(std::exchange(other.m_ranges, nullptr))
            , m_base(other.m_base)
            , m_end(other.m_end)
            , m_mmuf(other.m_mmuf) {}

        auto operator=(PendingUpdate &&) -> PendingUpdate & = delete;

        auto commit() -> void {
            DEBUG_ASSERT(m_ranges != nullptr, "committing a finished PendingUpdate");
            auto *const ranges = std::exchange(m_ranges, nullptr);
            ranges->apply_update(m_base, m_end, m_mmuf);
        }

      private:
        friend class ProtectionRanges;

        PendingUpdate(ProtectionRanges *ranges, VirtAddr base, VirtAddr end, MmuFlags mmuf)
            : m_ranges(ranges), m_base(base), m_end(end), m_mmuf(mmuf) {}

        ProtectionRanges *m_ranges = nullptr;
        VirtAddr m_base{};
        VirtAddr m_end{};
        MmuFlags m_mmuf{};
    };

    /// Claim the window [base, base + size) and give it |mmuf| throughout.
    /// Stores the initial uniform regime inline with zero heap allocation.
    auto init(VirtAddr base, usize size, MmuFlags mmuf) -> Status;

    /// Reserve the boundary splits needed to change [base, base + size) to
    /// |mmuf| without allocating after hardware page tables are modified.
    [[nodiscard]]
    auto prepare_update(VirtAddr base, usize size, MmuFlags mmuf)
        -> ustl::Result<PendingUpdate, Status>;

    /// Set the flags of [base, base + size) to |mmuf|. The range must fall
    /// inside the window. Boundary regions are split and
    /// equal-flag neighbours merged, so the region count stays proportional
    /// to the number of distinct flag regimes, not to the number of updates.
    auto update(VirtAddr base, usize size, MmuFlags mmuf) -> Status;

    /// Gives up everything outside [base, base + size), which lies inside the
    /// window and is not empty. Nothing is allocated, so it cannot fail.
    auto narrow(VirtAddr base, usize size) -> void;

    /// A tracker of its own for [base, base + size) of this window, with the
    /// flags this one has there.
    ///
    /// Returns:
    ///   - OutOfMem when there is no memory for its regions.
    [[nodiscard]]
    auto copy_window(VirtAddr base, usize size) const -> ustl::Result<ProtectionRanges, Status>;

    /// Look up the flags governing a single in-window address |addr|.
    /// O(1) with zero pointer indirection when the mapping has one regime.
    [[nodiscard]]
    FORCE_INLINE
    auto flags_at(VirtAddr const addr) const -> MmuFlags {
        DEBUG_ASSERT(m_base < m_end, "flags_at before init");
        DEBUG_ASSERT(addr >= m_base && addr < m_end, "address escapes the window");
        if (m_regions.empty()) {
            return m_default_flags;
        }
        return region_containing(addr)->mmuf;
    }

    /// Make an Enumerator over the regions intersecting [base, base + size),
    /// each clipped to the range. The Enumerator is transient: an update
    /// rebalances the tree it walks.
    [[nodiscard]]
    auto make_enumerator(VirtAddr base, usize size) const -> Enumerator;

    /// Check the tiling invariants across the whole window.
    auto validate() const -> void;

  private:
    /// Commit an update whose boundaries have already been prepared.
    auto apply_update(VirtAddr base, VirtAddr end, MmuFlags mmuf) -> void;

    /// Undo any boundary splits inserted by an uncommitted prepare_update().
    auto abort_update(VirtAddr base, VirtAddr end) -> void;

    /// Merge the region starting at |boundary| into its predecessor when both
    /// carry the same flags.
    auto coalesce_boundary(VirtAddr boundary) -> void;

    /// If m_regions holds a single region covering [m_base, m_end), store its
    /// flags inline in m_default_flags and release the B-tree storage.
    auto collapse_if_single() -> void;

    /// One flag regime. Because regions tile [m_base, m_end) seamlessly, a
    /// region's exclusive end is the next region's base (or m_end for the last
    /// region), keeping each entry to 16 bytes instead of 24.
    struct Region {
        VirtAddr base;
        MmuFlags mmuf;
    };

    struct RegionBaseOf final {
        [[nodiscard]]
        auto operator()(Region const &region) const noexcept -> VirtAddr {
            return region.base;
        }
    };

    using RegionAllocator = ustl::collections::Allocator<Region>;

    explicit ProtectionRanges(RegionAllocator const &allocator) : m_regions(allocator) {}

    /// Regions keyed by base, allocated through the configured ustl resource.
    using RegionTree =
        ustl::collections::BTree<VirtAddr, Region, RegionBaseOf, std::less<>, RegionAllocator>;

    [[nodiscard]]
    auto region_end(RegionTree::const_iterator iter) const -> VirtAddr {
        auto next = iter;
        ++next;
        if (next != m_regions.end()) {
            return next->base;
        }
        return m_end;
    }

    /// Iterator to the region containing |addr|, which always exists for an
    /// in-window |addr| when !m_regions.empty().
    auto region_containing(VirtAddr addr) -> RegionTree::iterator;
    auto region_containing(VirtAddr addr) const -> RegionTree::const_iterator;

    /// The tracked window.
    VirtAddr m_base{};
    VirtAddr m_end{};

    /// Uniform flags for [m_base, m_end) when m_regions is empty.
    MmuFlags m_default_flags{};

    /// Keyed by base, tiling [m_base, m_end), coalesced by flags; empty when
    /// the entire window carries m_default_flags.
    RegionTree m_regions;
};

/// Walks the regions intersecting one range, handing each out clipped to it.
class ProtectionRanges::Enumerator {
    using Self = ProtectionRanges::Enumerator;

  public:
    /// What next() hands back: the next region, clipped to the range, or an
    /// empty one when the walk is over. A plain aggregate, so consumers
    /// decompose it in the condition of their `while` (P0963R3).
    struct NextResult {
        VirtAddr base;
        usize size;
        MmuFlags mmuf;

        explicit operator bool() const {
            return size != 0;
        }
    };

    FORCE_INLINE
    auto next() -> NextResult {
        if (m_single) {
            m_single = false;
            return {m_lower, m_upper - m_lower, m_single_flags};
        }
        if (m_cursor == m_tree_end || m_cursor->base >= m_upper) {
            return {};
        }
        Region const &region = *m_cursor++;
        VirtAddr region_end = m_window_end;
        if (m_cursor != m_tree_end) {
            region_end = m_cursor->base;
        }
        VirtAddr const base = std::max(region.base, m_lower);
        VirtAddr const end = std::min(region_end, m_upper);
        return {base, end - base, region.mmuf};
    }

  private:
    friend class ProtectionRanges;

    Enumerator(VirtAddr const lower, VirtAddr const upper, MmuFlags const flags)
        : m_lower(lower), m_upper(upper), m_single_flags(flags), m_single(lower < upper) {}

    Enumerator(RegionTree::const_iterator first, RegionTree::const_iterator tree_end,
               VirtAddr const window_end, VirtAddr const lower, VirtAddr const upper)
        : m_cursor(first)
        , m_tree_end(tree_end)
        , m_window_end(window_end)
        , m_lower(lower)
        , m_upper(upper)
        , m_single(false) {}

    RegionTree::const_iterator m_cursor{};
    RegionTree::const_iterator m_tree_end{};
    VirtAddr m_window_end{};
    VirtAddr m_lower{};
    VirtAddr m_upper{};
    MmuFlags m_single_flags{};
    bool m_single = false;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_PROTECTION_RANGES_HPP
