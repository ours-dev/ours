/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_AREA_OR_MAPPING_HPP
#define OURS_MM_VM_AREA_OR_MAPPING_HPP 1

#include <ours/mm/types.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/status.hpp>
#include <ours/vma.hpp>

#include <atomic>
#include <functional>
#include <type_traits>

#include <gktl/canary.hpp>
#include <gktl/range.hpp>
#include <ustl/collections/btree.hpp>
#include <ustl/collections/intrusive/any_hook.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/collections/intrusive/set.hpp>
#include <ustl/option.hpp>
#include <ustl/rc.hpp>
#include <ustl/result.hpp>
#include <ustl/util/move.hpp>

namespace ours::mm {
class RetiredMappings;

enum class MapOptions : u8 {
    /// Register the mapping and defer page-table installation.
    Lazy = 0,

    /// Install entries for existing pages and leave holes to fault.
    Resident = 0_bit,

    /// Obtain owned pages for the entire range and install their entries.
    Commit = 1_bit,

    /// Reject unmap and protect requests. Can be combined with any mode.
    Sealed = 2_bit,

    /// Select the installation mode: at most one bit.
    ModeMask = Resident | Commit,

    /// Mask of known bits. Creation rejects any bits outside this mask.
    ValidMask = ModeMask | Sealed,
};
USTL_ENABLE_ENUM_BITMASK(MapOptions);

/// An area's or mapping's attributes, fixed at construction: its permission ceiling, kind, and
/// restrictions such as sealing. Not what a caller asked of a call, which is MapOptions; a request
/// that outlives the call is translated into a flag here at creation.
enum class VmaFlags : u32 {
    None = 0,

    // Permission ceiling carried by both VmArea and VmMapping.
    Write = 0_bit,
    Read = 1_bit,
    Exec = 2_bit,
    PermMask = Write | Read | Exec,

    // Set once, when a mapping is created with MapOptions::Sealed, and never cleared: an unmap,
    // protect or destroy that meets a sealed mapping is refused (AccessDenied) whole, touching
    // nothing else in its range. The address space's own teardown is not such an operation. Read
    // under the address space lock and never written after the mapping is linked.
    Sealed = 3_bit,

    // Only serves VmArea: whether a mapping or sub-area may go at a place its creator chose.
    // Without it, creation takes VirtAddr::Anywhere and the VMM chooses, so callers cannot fix
    // their own addresses and defeat randomisation. VmArea::reserve() asks it too; a mapping never
    // carries it. Every root area has it; a sub-area has it when made with it, whether or not its
    // parent does, since places chosen inside a VMM-placed sub-area fix only where things lie
    // relative to each other. Set when the area is made and never changed.
    CanMapSpecific = 4_bit,

    // Distinguishes VmMapping nodes from VmArea nodes.
    Mapping = 5_bit,
};
USTL_ENABLE_ENUM_BITMASK(VmaFlags);

FORCE_INLINE
constexpr auto extract_permissions(VmaFlags vmaflags) -> MmuFlags {
    MmuFlags mmuf{};
    if (!!(vmaflags & VmaFlags::Write)) {
        mmuf |= MmuFlags::Writable;
    }
    if (!!(vmaflags & VmaFlags::Read)) {
        mmuf |= MmuFlags::Readable;
    }
    if (!!(vmaflags & VmaFlags::Exec)) {
        mmuf |= MmuFlags::Executable;
    }

    return mmuf;
}

/// extract_permissions() the other way: the VmaFlags permission bits that
/// |mmuf| asks for. What a ceiling is compared against.
FORCE_INLINE
constexpr auto permissions_of(MmuFlags mmuf) -> VmaFlags {
    VmaFlags vmaf{};
    if (!!(mmuf & MmuFlags::Readable)) {
        vmaf |= VmaFlags::Read;
    }
    if (!!(mmuf & MmuFlags::Writable)) {
        vmaf |= VmaFlags::Write;
    }
    if (!!(mmuf & MmuFlags::Executable)) {
        vmaf |= VmaFlags::Exec;
    }
    return vmaf;
}

class VmAreaOrMapping: public ustl::RefCounted<VmAreaOrMapping, ustl::sync::ThreadSafePolicy> {
    using Self = VmAreaOrMapping;
    using Base = ustl::RefCounted<Self, ustl::sync::ThreadSafePolicy>;

    // Base::destroy() calls ~VmAreaOrMapping() through the base class on the final release(); the
    // destructor is protected, so the call needs this friend.
    friend Base;

  public:
    using Flags = VmaFlags;

    FORCE_INLINE
    auto aspace() -> ustl::Arc<VmAspace> & {
        return m_aspace;
    }

    /// An area's range never changes. A mapping's shrinks when part of it is
    /// unmapped, under the lock of the address space: read without it, base() and
    /// size() are a snapshot and need not belong together.
    FORCE_INLINE
    auto base() const -> VirtAddr {
        return m_base.load(std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto size() const -> usize {
        return m_size.load(std::memory_order_relaxed);
    }

    /// The name it was built with. Every name is a string literal, so the pointer outlives the
    /// node.
    [[nodiscard]]
    FORCE_INLINE
    auto name() const -> char const * {
        return m_name;
    }

    /// What this area allows mappings under it, or what this mapping's
    /// protection may ever be raised to: the ceiling, as permission bits.
    /// Read without the aspace lock because the attributes are immutable.
    [[nodiscard]]
    FORCE_INLINE
    auto permissions() const -> VmaFlags {
        return m_vmaf & VmaFlags::PermMask;
    }

    FORCE_INLINE
    auto is_sealed() const -> bool {
        return !!(m_vmaf & VmaFlags::Sealed);
    }

    [[nodiscard]]
    FORCE_INLINE
    auto is_active() const -> bool {
        return m_state == State::Active;
    }

    FORCE_INLINE
    auto is_mapping() const -> bool {
        return !!(m_vmaf & VmaFlags::Mapping);
    }

    TA_RETURN_CAPABILITY(m_aspace->get_lock())
    FORCE_INLINE auto get_lock() const -> lockdep::Lock<sync::RwLock> & {
        return m_aspace->get_lock();
    }

    FORCE_INLINE
    auto check_range(VirtAddr base, usize size) const -> bool {
        return base >= this->base() && size <= this->size() &&
               (base - this->base()) <= this->size() - size;
    }

    /// This for the collections to compare two VMA.
    FORCE_INLINE
    friend auto operator<(Self const &x, Self const &y) noexcept -> bool {
        return x.base() < y.base();
    }

    struct BaseOrder final {
        FORCE_INLINE
        auto operator()(Self const &x, Self const &y) const noexcept -> bool {
            return x.base() < y.base();
        }
    };

    /// The last address inside the area, not the first one past it: the kernel root VMA is
    /// [0xFFFFFF8000000000, 0x8000000000) and that sum is exactly 2^64, so an exclusive `m_base +
    /// m_size` wraps to 0. An inclusive last address cannot wrap while the area is non-empty, and
    /// every area is (resolve_range_locked() rejects a zero-length request). Containment stays in
    /// offset form (contains(), check_range()), which is wrap-free too; this serves comparing one
    /// area's extent against another's, where an offset would first have to be rebased onto a
    /// common origin.
    FORCE_INLINE
    auto last() const -> VirtAddr {
        DEBUG_ASSERT(size(), "an empty area has no last address");
        return base() + size() - 1;
    }

    /// Augmentation that lets `VmaSet::find_spot` locate a free gap by descending the tree instead
    /// of walking every area in order. The aggregate lives in the B-tree's nodes, not in the areas.
    /// A node folds its children and values strictly in key order, which makes the seam term well
    /// defined: `combine(left, right)` means "left is entirely below right in address order".
    struct GapAugment final {
        using Element = Self *;
        static constexpr auto EXTENSIONS = ustl::collections::intrusive::Extension::Augment;

        struct Aggregate {
            /// No areas underneath: the span terms are meaningless and the seam with a neighbour
            /// must not be computed.
            bool m_empty{true};
            VirtAddr m_min_start{};
            VirtAddr m_max_last{};
            usize m_max_gap{};

            friend auto operator==(Aggregate const &, Aggregate const &) -> bool = default;
        };

        static auto identity() noexcept -> Aggregate {
            return Aggregate{};
        }

        static auto of_element(Element area) noexcept -> Aggregate {
            return Aggregate{
                .m_empty = false,
                .m_min_start = area->base(),
                .m_max_last = area->last(),
                .m_max_gap = 0,
            };
        }

        static auto combine(Aggregate const &left, Aggregate const &right) noexcept -> Aggregate {
            if (left.m_empty) {
                return right;
            }
            if (right.m_empty) {
                return left;
            }

            auto max_gap = left.m_max_gap;
            if (right.m_max_gap > max_gap) {
                max_gap = right.m_max_gap;
            }
            // The seam the fold just closed: everything on the left ends at `left.m_max_last`,
            // everything on the right starts at `right.m_min_start`. Spelt as a subtraction, since
            // `left.m_max_last + 1 < right.m_min_start` is the wrap the inclusive form avoids. Two
            // adjacent extents give a seam of zero, which no request can want, so they need no case
            // of their own.
            if (right.m_min_start > left.m_max_last) {
                auto const seam = right.m_min_start - left.m_max_last - 1;
                if (seam > max_gap) {
                    max_gap = seam;
                }
            }
            return Aggregate{
                .m_empty = false,
                .m_min_start = left.m_min_start,
                .m_max_last =
                    left.m_max_last > right.m_max_last ? left.m_max_last : right.m_max_last,
                .m_max_gap = max_gap,
            };
        }
    };

  protected:
    /// `magic` is the derived class's own `gktl::magic<Derived>()`, passed in because only the
    /// derived constructor knows what it is being built as and the canary has to hold that from the
    /// start; the same shape as `VmObject`'s constructor. Seeding from the type rather than from a
    /// spelling of its name gives one identity per type, so every `Canary::verify<Self>()` agrees
    /// with the object.
    VmAreaOrMapping(u32 magic, VirtAddr base, usize size, VmaFlags vmaf, VmArea *, VmAspace *,
                    char const *);
    virtual ~VmAreaOrMapping() = default;

    /// Whether |mmuf| is a protection this node may be given: at least one
    /// permission, none past its ceiling, and nothing but permissions and User. How
    /// the memory is cached is the mapped object's to say (CachePolicy).
    auto validate_mmuflags(MmuFlags mmuf) const -> bool;

    /// Check whether a given `|vmaflags|` is valid. True if valid, otherwise invalid.
    FORCE_INLINE
    auto validate_vmaflags(VmaFlags vmaf) const -> bool {
        auto perm_allowed = (m_vmaf & VmaFlags::PermMask);
        if (((vmaf & VmaFlags::PermMask) | perm_allowed) != perm_allowed) {
            return false;
        }

        return true;
    }

    enum class State : u8 {
        /// Constructed but unpublished, or removed from the address space.
        Inactive,

        /// A mapping whose range is taken and whose pages are still being put in,
        /// without the address space's lock. Its maker alone knows of it: a fault
        /// there finds nothing, and an unmap or protect of it is refused.
        Publishing,

        /// Registered with every index required by this node.
        Active,
    };

    [[nodiscard]]
    FORCE_INLINE
    auto state() const -> State {
        return m_state;
    }

    /// Under the lock of the address space; a mapping of an object changes it under
    /// the object's locks as well (VmMapping::with_object_locked()).
    TA_REQUIRES(get_lock())
    FORCE_INLINE
    auto set_state_locked(State const state) -> void {
        m_state = state;
    }

    /// Shrinks the node to [base, base + size) of what it is. Its key in the
    /// VmaSet moves with it, which VmaSet::refresh() has to be told.
    TA_REQUIRES(get_lock())
    FORCE_INLINE
    auto narrow_locked(VirtAddr const base, usize const size) -> void {
        DEBUG_ASSERT(size && check_range(base, size), "a node only ever shrinks");
        m_base.store(base, std::memory_order_relaxed);
        m_size.store(size, std::memory_order_relaxed);
    }

    /// Takes the node out of its parent and makes it Inactive. What an override
    /// destroys with it goes to |retired|, which lets go of it once the lock has
    /// been released.
    TA_REQUIRES(get_lock())
    virtual auto destroy(RetiredMappings &retired) -> Status;

    friend class VmAspace;
    friend class VmArea;

    gktl::Canary m_canary;
    char const *m_name;
    VmaFlags const m_vmaf;
    VmArea *m_parent;
    ustl::Arc<VmAspace> m_aspace;

  private:
    std::atomic<VirtAddr> m_base;
    std::atomic<usize> m_size;
    State m_state = State::Inactive;
};

/// Areas are held by pointer: the tree allocates only its own node storage,
/// never the areas, which keep coming from the object cache as before. The
/// subtree aggregates live in the tree's nodes rather than in the areas.
struct VmaBaseOfPointer final {
    FORCE_INLINE
    auto operator()(VmAreaOrMapping *area) const noexcept -> VirtAddr {
        return area->base();
    }
};

/// The set of areas a `VmArea` owns, keyed by base address. The B-tree is a member, not a base: the
/// set holds a strong reference on every area it points at, and inheriting would re-expose the
/// tree's own `insert`/`erase`, which take and drop pointers with no reference counting.
/// Composition makes the retain/release pairing the only way in or out.
class VmaSet {
    using Self = VmaSet;
    using Tree =
        ustl::collections::BTree<VirtAddr, VmAreaOrMapping *, VmaBaseOfPointer, std::less<>,
                                 ustl::collections::Allocator<VmAreaOrMapping *>,
                                 VmAreaOrMapping::GapAugment>;

  public:
    class Enumerator;
    using Element = VmAreaOrMapping *;
    using IterMut = Tree::iterator;
    using Iter = Tree::const_iterator;

    VmaSet() = default;
    VmaSet(VmaSet const &) = delete;
    auto operator=(VmaSet const &) -> VmaSet & = delete;

    /// Drops the reference the set holds on anything still present, so no
    /// area outlives the set only to be leaked, and none is left pointed at
    /// by a tree that is going away.
    ~VmaSet();

    [[nodiscard]]
    FORCE_INLINE
    auto empty() const -> bool {
        return m_tree.empty();
    }

    [[nodiscard]]
    FORCE_INLINE
    auto size() const -> usize {
        return m_tree.size();
    }

    FORCE_INLINE
    auto begin() -> IterMut {
        return m_tree.begin();
    }
    FORCE_INLINE
    auto begin() const -> Iter {
        return m_tree.begin();
    }
    FORCE_INLINE
    auto end() -> IterMut {
        return m_tree.end();
    }
    FORCE_INLINE
    auto end() const -> Iter {
        return m_tree.end();
    }

    /// Takes a reference once the area is actually in the tree. Insertion allocates node storage
    /// and can fail; no reference is taken when it does, nor when an area with the same base is
    /// already present.
    auto insert(VmAreaOrMapping &value) -> Status;

    /// Removes `value` and drops the set's reference. The area may be
    /// destroyed by the time this returns, if nothing else holds it.
    auto erase(VmAreaOrMapping &value) -> void;

    /// Removes what `pos` names and returns the position after it, so a walk that erases as it goes
    /// keeps its place. The successor costs O(log n) where a plain ++ costs O(1) amortised: the
    /// tree remembers the next key, erases, and looks the key up again, since an erase can
    /// rebalance and no iterator survives that. Use it only on the steps that erase. Drops the
    /// set's reference, so the area may be gone when this returns unless the caller holds one of
    /// its own.
    auto erase(IterMut pos) -> IterMut;

    /// The area at |pos| has shrunk (VmAreaOrMapping::narrow_locked()): what the set
    /// keeps of the gaps around it is worked out again. Iterators stay valid.
    auto refresh(IterMut pos) -> void {
        m_tree.refresh(pos);
    }

    /// The first area that can cover an address at or above |addr|, or end(). Two candidates, one
    /// the lower bound: the first area whose base is at or after |addr|, and the one before it,
    /// which starts lower and may still reach |addr|; anything before that ends below |addr|, since
    /// the areas are disjoint and ordered. Every range walk begins here (Enumerator, has_range(),
    /// the erasing walk in VmArea::unmap_locked()), so the step-back is never omitted.
    auto seek(VirtAddr addr) -> IterMut;
    auto seek(VirtAddr addr) const -> Iter;

    /// Releases every area and empties the set.
    auto clear() -> void;

    /// Whether a region in this set contains the range [base, base + size).
    auto has_range(VirtAddr base, usize size) const -> bool;

    auto find_spot(usize size, usize align, VirtAddr lower_bound, VirtAddr upper_bound) const
        -> ustl::Result<VirtAddr, Status>;

    /// The first area whose base is at or after |addr|, or NONE when every area starts below it.
    /// Keyed on base alone: an area starting below |addr| may still reach past it, so this is not
    /// the complete answer to "what covers |addr|"; Enumerator's constructor and has_range() also
    /// look at the area before it.
    FORCE_INLINE
    auto lower_bound(VirtAddr addr) -> ustl::Option<IterMut> {
        return m_tree.lower_bound(addr);
    }
    FORCE_INLINE
    auto lower_bound(VirtAddr addr) const -> ustl::Option<Iter> {
        return m_tree.lower_bound(addr);
    }

  private:
    Tree m_tree;
};

/// Walks the areas overlapping [min, max), in address order. The set is a B-tree keyed by base, so
/// the first area of a range is O(log n) away. The walk is collected here so the "area before the
/// lower bound may reach into the window" case is written once.
class VmaSet::Enumerator final {
  public:
    /// The window is [first, last], both ends inclusive, since an exclusive end cannot name a
    /// window that runs to the top of the address space (VmAreaOrMapping::last()); dumping or
    /// tearing down the kernel root VMA is such a window.
    Enumerator(VmaSet &, VirtAddr first, VirtAddr last);
    ~Enumerator() = default;

    /// The next area overlapping the window, or nullptr once the walk is past it. Every area handed
    /// out genuinely overlaps. The iterator advances before the area is returned, so a caller may
    /// drop its own reference to what it receives. It may not erase from the set: a B-tree erase
    /// can rebalance nodes and this iterator does not survive that; VmArea::unmap_locked() shows
    /// how a walk that destroys its children is written.
    auto next() -> VmAreaOrMapping *;

  private:
    VmaSet *m_set;
    IterMut m_iter;
    VirtAddr m_last;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_AREA_OR_MAPPING_HPP
