/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_AREA_HPP
#define OURS_MM_VM_AREA_HPP 1

#include <ours/mm/object_cache.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_area_or_mapping.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/status.hpp>

#include <type_traits>

#include <gktl/canary.hpp>
#include <gktl/range.hpp>
#include <ktl/result.hpp>
#include <ustl/collections/intrusive/set.hpp>
#include <ustl/option.hpp>
#include <ustl/rc.hpp>
#include <ustl/result.hpp>
#include <ustl/util/pair.hpp>

namespace ours::mm {
/// `VmArea` is a representation of a contiguous range of virtual memory space.
class VmArea final: public VmAreaOrMapping {
    using Self = VmArea;
    using Base = VmAreaOrMapping;

  public:
    /// Whether unmap may also destroy fully covered child VMAs.
    /// A request that only partly covers a child VMA is always rejected.
    enum class UnmapScope : u8 {
        /// Unmap mappings and reject ranges that include a child VMA.
        Mapping,

        /// Also destroy fully covered child VMAs and their contents.
        Subarea,
    };

    FORCE_INLINE
    static auto create(VirtAddr va, usize size, VmaFlags vmaf, VmArea *parent, VmAspace *aspace,
                       char const *name, ustl::Arc<Self> *out) -> Status {
        DEBUG_ASSERT(parent);
        return create_common(va, size, vmaf, parent, aspace, name, out);
    }

    FORCE_INLINE
    static auto create_root(VirtAddr va, usize size, VmaFlags vmaf, VmAspace *aspace,
                            char const *name, ustl::Arc<Self> *out) -> Status {
        return create_common(va, size, vmaf, nullptr, aspace, name, out);
    }

    /// Every address this class takes is an absolute virtual address, never an
    /// offset from |m_base|.
    ///
    /// It used to be split: unmap/protect/reserve/create_subvma took offsets
    /// while map/map_at handed absolute addresses back and
    /// contains/find_mapping_locked took them, so callers converted in both
    /// directions -- init_vmm.cpp literally wrote
    /// `phys_vma.base - root_vma->base()`. Two of those conversions were
    /// wrong: VmArea::unmap_locked() handed VmMapping::unmap_locked() an
    /// offset where it wanted an address, and create_mapping() passed its VMA
    /// offset as the VMO offset. Neither could be seen at the call site,
    /// because both spellings were a bare u64.
    ///
    /// The one offset that stays an offset is |vmo_ofs|: it indexes into the
    /// object, which has no address of its own. Keeping exactly one offset in
    /// the interface is what makes it hard to mistake for the other.
    ///
    /// Internally the *_locked helpers were already absolute, so the
    /// conversions did not buy anything even inside the class.

    /// Create a sub-VMA at |where|, with the same placement rules as map_vmo().
    ///
    /// |vmaf| is the new area's allowance, and it may narrow this area's but
    /// never widen it. Narrowing is the point: it is the ceiling every
    /// protect() under the new area is checked against.
    auto create_subvma(VirtAddr where, usize size, VmaFlags vmaf, char const *name,
                       ustl::Arc<Self> *out) -> Status;

    /// The two coarse-grained ways to get memory mapped into this area. They
    /// differ in what backs the mapping, which is what their names say: a
    /// range of physical memory that already exists, or anonymous pages this
    /// creates. Where it lands is |where|'s business in both, and the address
    /// it landed on is the returned mapping's base().
    ///
    /// This used to be map_at() and map(), a pair whose names read as a
    /// placement distinction -- "at an address" versus not -- while the actual
    /// distinction was the backing; placement was a `VirtAddr *` argument both
    /// of them took. Two axes were spelt as one, and neither was spelt as
    /// itself.
    ///
    /// With |MapOptions::Resident| the mapping is populated immediately rather
    /// than left for a page fault to resolve.

    /// Map |size| bytes of physical memory starting at |phys_base|.
    auto map_phys(PhysAddr phys_base, VirtAddr where, usize size, MmuFlags, MapOptions,
                  char const *name) -> ktl::Result<ustl::Arc<VmMapping>>;

    /// Map |size| bytes of anonymous memory.
    auto map_anon(VirtAddr where, usize size, MmuFlags, MapOptions, char const *name)
        -> ktl::Result<ustl::Arc<VmMapping>>;

    /// Map |size| bytes of an existing VMO, starting at its byte offset |vmo_ofs|.
    /// The offset is page-aligned and the rounded window must fit in the VMO.
    /// VirtAddr::Anywhere chooses a free range. Zero is a concrete address.
    /// Other reserved values are InvArgs and an occupied range is AlreadyExists.
    ///
    /// |mmuf| is the initial protection. The mapping retains the permission
    /// ceiling |ceiling & permissions()| for later protect() calls.
    ///
    /// The mapping is registered before the selected mode installs entries.
    /// Lazy registers it for demand faults. A failed immediate installation
    /// tears the mapping down before returning its error.
    auto map_vmo(VirtAddr where, usize size, usize vmo_ofs, MmuFlags mmuf, VmaFlags ceiling,
                 ustl::Arc<VmObject> vmo, MapOptions option, char const *name)
        -> ktl::Result<ustl::Arc<VmMapping>>;

    /// Tear down everything mapped in [base, base + size). AccessDenied, with
    /// nothing torn down, if a sealed mapping (MapOptions::Sealed) overlaps
    /// the range. A sub-area wholly inside the range is destroyed when
    /// |scope| allows it and refuses the whole call (InvArgs) when it
    /// does not; one only partly inside always refuses it. BadState once this
    /// area has been destroyed, asked under the address space lock.
    ///
    /// destroy() does not look: it is the address space's own teardown (and
    /// the way a region is dissolved), and a vma_destroy that a program can
    /// call has to check the region for sealed mappings first, as this does.
    ///
    /// |scope| defaults to Subarea for the kernel's own callers,
    /// which own every area they unmap in. vma_unmap passes what the handle's rights say.
    auto unmap(VirtAddr base, usize size, UnmapScope scope = UnmapScope::Subarea) -> Status;

    /// Destroys |child|, and everything under it, if it is still one of this
    /// area's children: unmap() names a range, this names the object. The
    /// address space lock is taken here. BadState if it is not linked here
    /// any more: something destroyed it first -- an unmap() over its range,
    /// or the teardown of an area above it -- and whatever lies in its range
    /// now is not |child|.
    ///
    /// The caller holds a reference to |child| across the call. The question
    /// compares the object at |child|'s base with |child| by address, and
    /// without that reference a |child| destroyed in the meantime could have
    /// its memory reused for another object at the same base, which would
    /// then answer as |child|.
    ///
    /// For the call that made |child| and then could not hand it out, as the
    /// undo of that call (object::VmaDispatcher::undo_map() and
    /// undo_allocate()). The range is public from the moment the child is
    /// linked, so another holder of this area can unmap it and put something
    /// of its own in the same place before the undo runs; an undo by range
    /// would then destroy that instead.
    ///
    /// Seals are not asked, as destroy() does not ask them: a child its maker
    /// could not report has been promised to nobody, so its seal has promised
    /// nothing yet. A sealed mapping that was reported is not this call's to
    /// take; a program reaches only unmap(), which refuses it.
    auto destroy_child(VmAreaOrMapping &child) -> Status;

    /// Update rights of the subset of the area covering [base, base + size).
    auto protect(VirtAddr base, usize size, MmuFlags flags) -> Status;

    /// Claim [base, base + size) for an already-mapped range, so the VMM
    /// accounts for memory the boot path installed behind its back.
    auto reserve(VirtAddr base, usize size, MmuFlags flags, char const *name) -> Status;

    /// Walks a VmArea subtree overlapping [first, last] in address order
    /// without recursion.
    ///
    /// What replaces the call stack is |m_parent|: the walk descends into a
    /// sub-area and, when that sub-area is exhausted, climbs one link and
    /// re-finds where it was by the child's base, which is the tree's key.
    /// Nothing is remembered per level, so nesting costs no memory at all --
    /// and nothing bounds that nesting, since create_subvma() will build a
    /// sub-area inside a sub-area as deep as it is asked to.
    ///
    /// Like VmaSet::Enumerator, this must not be used by a walk that erases:
    /// a B-tree erase can rebalance and unseat the iterator, and the climb
    /// relies on the child it came out of still being findable by its base.
    enum class EnumeratorMode : u8 {
        /// Leaf mappings only, flattening nested sub-areas away.
        Mappings,

        /// The root area and every sub-area and mapping overlapping the window,
        /// depth first in pre-order by base address, each paired with its depth.
        AreasAndMappings,
    };

    struct EnumeratedNode {
        VmAreaOrMapping *node;
        usize depth;
    };

    template <EnumeratorMode Mode>
    class Enumerator;

    using MappingEnumerator = Enumerator<EnumeratorMode::Mappings>;
    using TreeEnumerator = Enumerator<EnumeratorMode::AreasAndMappings>;

    auto contains(VirtAddr addr) const -> bool;

    TA_REQUIRES_SHARED(get_lock())
    auto find_mapping_locked(VirtAddr va) -> VmMapping *;

    auto dump() const -> void;

  protected:
    static auto create_common(VirtAddr, usize, VmaFlags, VmArea *, VmAspace *, char const *,
                              ustl::Arc<Self> *) -> Status;

    VmArea(VirtAddr, usize, VmaFlags, VmArea *, VmAspace *, char const *);

    /// Settle where a new child goes and how big it is, or say why it cannot.
    ///
    /// Placement only. Permissions used to be checked here too, through a
    /// VmaFlags argument that both callers filled in with this area's own
    /// m_vmaf -- so the check compared m_vmaf against m_vmaf and passed
    /// unconditionally. The two callers do not even want the same check
    /// (an area is bounded by a VmaFlags allowance, a mapping by the MmuFlags
    /// it is being created with), which is why each now makes its own.
    ///
    /// |block_phase|, when there is one, is where in a block the child must
    /// start if the VMM places it: the object offset modulo a block, for a
    /// mapping of an object that takes blocks, so that the mapping's addresses
    /// and the object's offsets agree modulo a block and every whole block of
    /// the object can be mapped as one leaf (decision D6 of
    /// .agents/tasks/large-pages). A child placed by its creator ignores it.
    TA_REQUIRES(get_lock())
    auto resolve_range_locked(VirtAddr where, usize size,
                              ustl::Option<usize> block_phase = ustl::NONE)
        -> ktl::Result<ustl::Pair<VirtAddr, usize>>;

    TA_REQUIRES(get_lock())
    auto alloc_spot(usize size, usize align, VirtAddr lower_limit, VirtAddr upper_limit)
        -> ktl::Result<VirtAddr>;

    auto dump_locked() const -> void;

    /// Unmap everything inside [base, base + size), assuming the aspace lock is
    /// already held and the range was validated against this area. See
    /// unmap() for |scope|.
    TA_REQUIRES(get_lock())
    auto unmap_locked(VirtAddr base, usize size, UnmapScope scope) -> Status;

    /// Whether a sealed mapping overlaps [base, base + size); the aspace lock
    /// held. See unmap().
    TA_REQUIRES(get_lock())
    auto has_sealed_mapping_locked(VirtAddr base, usize size) -> bool;

    /// Fan a protect() down to the children overlapping [base, base + size),
    /// assuming the aspace lock is already held.
    TA_REQUIRES(get_lock())
    auto protect_locked(VirtAddr base, usize size, MmuFlags mmuf) -> Status;

    /// Whether every child overlapping [base, base + size) would accept
    /// |mmuf|. Run before protect_locked() applies anything; see there.
    TA_REQUIRES(get_lock())
    auto can_protect_locked(VirtAddr base, usize size, MmuFlags mmuf) -> bool;

    TA_REQUIRES(get_lock())
    auto destroy() -> Status override;

  private:
    /// Registers a mapping and leaves page-table installation to the caller.
    auto create_mapping(VirtAddr where, usize size, usize vmo_ofs, MmuFlags mmuf, VmaFlags ceiling,
                        ustl::Arc<VmObject> vmo, char const *name, MapOptions option,
                        ustl::Arc<VmMapping> *out) -> Status;

    // ObjectCache<VmArea> placement-news T; VmArea's constructor stays
    // protected otherwise.
    friend class ObjectCache<VmArea>;

    friend class VmAspace;
    friend class VmMapping;
    friend class VmAreaOrMapping;

    TA_REQUIRES(get_lock())
    auto link_child_locked(VmAreaOrMapping &child) -> Status;

    TA_REQUIRES(get_lock())
    auto unlink_child_locked(VmAreaOrMapping &child) -> void;

    VmaSet m_subvmas;
};

template <VmArea::EnumeratorMode Mode>
class VmArea::Enumerator final {
  public:
    using NextResult = std::conditional_t<Mode == EnumeratorMode::Mappings, VmMapping *,
                                          ustl::Option<EnumeratedNode>>;
    using DerefResult =
        std::conditional_t<Mode == EnumeratorMode::Mappings, VmMapping &, EnumeratedNode>;

    /// Walks the entire subtree rooted at |root|. In AreasAndMappings mode,
    /// |root| itself is yielded at |root_depth| and its children one deeper.
    explicit Enumerator(VmArea &root, usize root_depth = 0);

    /// [first, last] is inclusive at both ends, for the reason spelt out in
    /// VmAreaOrMapping::last(): an exclusive end cannot name a window that runs
    /// to the top of the address space, which is exactly what the whole of the
    /// kernel root VMA is.
    Enumerator(VmArea &root, VirtAddr first, VirtAddr last, usize root_depth = 0);
    ~Enumerator() = default;

    /// The next item overlapping the window, or nullptr / NONE once exhausted.
    auto next() -> NextResult;

    struct Sentinel final {};

    class Iter final {
      public:
        explicit Iter(Enumerator &owner) : m_owner(&owner), m_current(owner.next()) {}

        auto operator*() const -> DerefResult {
            return *m_current;
        }

        auto operator++() -> Iter & {
            m_current = m_owner->next();
            return *this;
        }

        friend auto operator==(Iter const &it, Sentinel) noexcept -> bool {
            if constexpr (Mode == EnumeratorMode::Mappings) {
                return it.m_current == nullptr;
            } else {
                return it.m_current.is_none();
            }
        }

      private:
        Enumerator *m_owner;
        NextResult m_current;
    };

    auto begin() -> Iter {
        return Iter{*this};
    }

    static constexpr auto end() noexcept -> Sentinel {
        return Sentinel{};
    }

  private:
    /// Where the walk stops climbing. Not necessarily the root of the address
    /// space -- an operation on a sub-area enumerates only that sub-area.
    VmArea *m_root;
    /// The area whose children |m_iter| is positioned in; nullptr before |m_root|
    /// itself has been yielded in AreasAndMappings mode.
    VmArea *m_area;
    VmaSet::IterMut m_iter;
    VirtAddr m_first;
    VirtAddr m_last;
    usize m_depth;
};
} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_AREA_HPP
