/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_OBJECT_PAGED_HPP
#define OURS_MM_VM_OBJECT_PAGED_HPP 1

#include <ours/mm/vm_cow_pages.hpp>
#include <ours/mm/vm_object.hpp>
#include <ours/sync/mutex.hpp>

#include <atomic>

#include <logz4/log.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/function/function.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace ours::mm {
template <typename T>
class ObjectCache;

/// Memory made of pages the kernel allocates, or that a page source supplies: a
/// window over a VmCowPages, which several objects may share (create_slice()).
class VmObjectPaged final: public VmObject {
    using Base = VmObject;
    using Self = VmObjectPaged;

  public:
    enum class Flags : u8 {
        /// Every page is there from the start and never leaves.
        Pinned = 0_bit,

        /// Never pre-commit pages, only when the page access fault occurs.
        Lazy = 1_bit,

        /// resize() is allowed, and with it neither a clone nor a slice.
        Resizable = 2_bit,

        /// The holes are filled a 2 MiB block at a time where one fits, so that
        /// mappings can use 2 MiB leaves (decision D2 of
        /// .agents/tasks/archive/2610/large-pages: kernel-internal, not offered to
        /// programs). See VmCowPages::Flags::LargeBlocks.
        LargePages = 3_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    enum class SupplyOptions : u8 {
        /// Overwrite those pages which already exists.
        TransferData = 0_bit,

        /// If the range already exists, release the pages supplied.
        AutoRelease = 1_bit,

        Default = AutoRelease,
    };
    /// Using enum bitflags for the extension in future.
    USTL_ENABLE_INNER_ENUM_BITMASK(SupplyOptions);

    /// The largest size a paged VMO may have, in bytes: the last whole page below the top of the
    /// 64-bit range, less one more page, so no offset or size inside a VMO can be rounded up to a
    /// page, or have a page added to it, without overflowing. What vmo_create checks a request
    /// against. The bound is the arithmetic, not the page tree's reach, which is further.
    constexpr static u64 MAX_SIZE = (~u64(0) & ~u64(PAGE_SIZE - 1)) - PAGE_SIZE;
    static_assert(MAX_SIZE % PAGE_SIZE == 0);
    static_assert(MAX_SIZE + PAGE_SIZE > MAX_SIZE, "a page more than MAX_SIZE must not wrap");

    static auto create(Gaf alloc_flags, usize size, Flags vmof, ustl::Arc<VmObjectPaged> *out)
        -> Status;

    /// A VMO of |size| bytes, rounded up to whole pages, whose pages are one run of physical memory
    /// starting on a multiple of 2^|alignment_log2| bytes, for a device to read and write as one
    /// buffer (a ring the device is given one address of). Every page is there from the start,
    /// zero, and none is ever reclaimed, as a Pinned object's are not; they are not pinned in the
    /// sense of pin_range(), which counts, so the VMO is pinned for a device in the usual way
    /// (BtiDispatcher::pin()).
    ///
    /// One block of the buddy allocator, so the run is a power of two pages, aligned to itself, and
    /// what is asked for beyond |size| is given back page by page. The block is as big as the size
    /// needs, or as the alignment does if that is bigger: a 2-page buffer on 64 KiB is a 16-page
    /// block with 14 pages returned. It cannot exceed the allocator's largest block
    /// (MAX_FRAME_ORDER), 4 MiB: past it, and when no block of the size is free, the answer is
    /// NoMemory.
    ///
    /// |alignment_log2| 0 means a page. A value below the page's own, one that does not fit a
    /// shift, and an empty |size| are InvArgs; OutOfRange for a |size| past MAX_SIZE; checked in
    /// that order, then NoMemory. |vmof| is for the future: Lazy and LargePages say the opposite of
    /// what this is, and are InvArgs. |alloc_flags| must not carry CanWait: the call answers
    /// NoMemory where a caller that waits would sleep. The run can be anywhere in memory; nothing
    /// limits it to what a device with a 32-bit address can reach.
    static auto create_contiguous(Gaf alloc_flags, usize size, usize alignment_log2, Flags vmof,
                                  ustl::Arc<VmObjectPaged> *out) -> Status;

    /// A VMO of |size| bytes whose pages come from |source| rather than being
    /// zero: a fault on a page nobody has supplied raises a request against the
    /// source and sleeps until the provider supplies it (supply_pages()). See
    /// VmCowPages::with_source().
    ///
    /// Nothing is committed, whatever |vmof| says: there is nothing to commit
    /// until the provider supplies it. So Pinned, which promises that no access
    /// faults, is InvArgs. On any failure the source is closed, as the VMO
    /// would have closed it.
    static auto with_source(ustl::Arc<PageSource> source, Gaf alloc_flags, usize size, Flags vmof,
                            ustl::Arc<VmObjectPaged> *out) -> Status;

    /// A VMO that takes over |size| bytes of frames at |base|, reserved since
    /// boot, as its own pages: no allocation and no copy, and when the VMO
    /// dies the frames go to the buddy like any page it allocated. The boot
    /// image is handed to userboot this way.
    ///
    /// Both ends must be page-aligned (InvArgs). Every frame must be reserved,
    /// and each is taken off the reserved books (unwire_frame()) and added
    /// (VmCowPages::add_new_page_locked()), in that order; a frame that is
    /// not reserved, or a page list that cannot hold them all, is a panic:
    /// this runs once, at boot, for memory nothing else can use.
    /// Neither Lazy nor Pinned: every page is there from the start, and
    /// nothing pins them.
    ///
    /// |alloc_flags| is what the VMO allocates with afterwards -- a copy-on-write
    /// clone of it inherits it -- so a VMO user space can reach takes the user
    /// class, as create()'s callers choose theirs.
    static auto create_from_wired_pages(Gaf alloc_flags, PhysAddr base, usize size,
                                        ustl::Arc<VmObjectPaged> *out) -> Status;

    ///
    /// A slice of this object: [offset, offset + size) of it, as an object of
    /// its own, over the very same pages. A write through either is seen
    /// through the other; the child has no pages and no lock of its own
    /// (VmCowPages::lock()), so a fault through it commits into the tree the
    /// parent reads.
    ///
    /// InvArgs unless both ends are page-aligned and the range lies wholly
    /// inside this object; a slice of a slice is a slice of the first
    /// object's pages at the sum of the offsets.
    auto create_slice(usize offset, usize size, ustl::Arc<VmObjectPaged> *out) -> Status;

    /// A copy-on-write clone of [offset, offset + size) of this object, as an
    /// object of its own: it reads what this one holds there, and neither ever
    /// sees the other's writes after the clone. Nothing is copied; the pages
    /// are shared until one side writes one, and that side then gets a page of
    /// its own. Write is taken from every mapping of the pages, this object's
    /// and every other object's over them, so that the first write faults.
    ///
    /// |offset| and |size| must be page aligned and |offset| no further than the
    /// end of this object, else InvArgs; |size| may be more than what is left,
    /// and the clone reads zero past this object's end, and never the bytes of
    /// the pages past a slice's window. BadState for an object with a pinned
    /// page (Pinned), whose pages cannot be shared: pinning is the object's
    /// and not the pages', which is why the refusal is here.
    ///
    /// The clone is not resizable and has no pages of its own until it writes;
    /// its flags are this object's.
    ///
    /// Its sibling for a window with no copy-on-write is create_slice().
    auto create_clone(usize offset, usize size, ustl::Arc<VmObjectPaged> *out) -> Status;

    /// The pages this object is over, for an operation that acts on the tree of
    /// them: the clone. Not for reaching into the pages, which are under the
    /// lock this object hands out.
    [[nodiscard]]
    auto cow_pages() const -> ustl::Arc<VmCowPages> const & {
        return m_cow_pages;
    }

    /// Commit the given range [offset, offset + size) by materializing backing
    /// pages. Use pin_range() when physical residency must also be pinned.
    auto commit_range(usize offset, usize size) -> Status;

    /// Gives back the pages of [offset, offset + size): the range reads zero
    /// afterwards, and a write to it allocates again. Whether or not the range
    /// was mapped, no mapping keeps an entry for a page that has gone.
    ///
    /// OutOfRange for a range not inside the object; Ok for an empty one;
    /// InvArgs unless both ends are page aligned. NotSupported for a clone, whose
    /// holes read what is above them, and for an object with a page source.
    /// BadState for a range with a pinned page.
    auto decommit(usize offset, usize size) -> Status;

    /// Makes [offset, offset + size) read zero, as writing zeros would, without
    /// committing a page to hold them. Any byte range. A clone made before
    /// keeps reading what it read, and a pinned page keeps its frame.
    ///
    /// OutOfRange for a range not inside the object; Ok for an empty one.
    /// NotSupported for an object with a page source. OutOfMem may leave a prefix
    /// zeroed; calling again is safe.
    auto zero(usize offset, usize size) -> Status;

    /// Whether resize() can change the size.
    ///
    /// Behavior: Such an object has no parent, no child and no slice: create_clone()
    /// and create_slice() of one are NotSupported, so that nothing else sees its size
    /// change.
    [[nodiscard]]
    auto is_resizable() const -> bool {
        return m_resizable;
    }

    /// Makes the object |size| bytes long, which must be a whole number of
    /// pages. Growing gives it a tail that reads zero; shrinking gives back the
    /// pages of the tail, takes every entry that maps it, and leaves a mapping
    /// that reached into it with nothing there: a fault in the tail is
    /// OutOfRange. What the tail held does not come back when the object grows
    /// again.
    ///
    /// NotSupported for an object that is not resizable. OutOfRange past the
    /// largest size an object can have; InvArgs for a size off a page. BadState
    /// when a page of a tail that is being cut is pinned, and nothing is freed
    /// then.
    auto resize(usize size) -> Status;

    /// Commits [offset, offset + size) and pins it: the pages stay in the frames
    /// they are in, and in this object, until the pin is undone with
    /// unpin_range(), whatever else happens to the object, so that a device
    /// that was given their addresses finds its data where it left it. Page
    /// aligned and not empty (InvArgs); within the object (OutOfRange).
    /// Counted: a range pinned twice is unpinned twice.
    ///
    /// Commits as commit_range() does, one page source wait at a time; a failure
    /// part way undoes the pins already made, so the range is pinned whole or not
    /// at all. While any page of the object holds a pin, create_clone() and
    /// take_pages() are BadState: both would move or share a pinned page.
    auto pin_range(usize offset, usize size) -> Status;

    /// Undoes one pin_range() of exactly the pages of [offset, offset + size).
    /// BadState, and nothing changed, if any page of it holds no pin.
    auto unpin_range(usize offset, usize size) -> Status;

    /// The physical address of the first byte of [offset, offset + size), when
    /// every page of the range is there and the pages follow one another in
    /// physical memory: one run, which a device can be given as a single
    /// address. Looking is not using: nothing is committed to make the answer.
    /// Not empty and page aligned (InvArgs); within the object (OutOfRange); a
    /// page that is not committed, or a gap between two frames, BadState. A page
    /// this object only sees through an ancestor counts as there, at the
    /// ancestor's frame.
    auto lookup_contiguous(usize offset, usize size, PhysAddr *out) -> Status;

    /// Takes the slots of [offset, offset + size) out of this object into
    /// |pages|, in order -- its pages, its zero markers, and a gap for each
    /// page it has nothing at -- and unmaps them from every mapping first. |pages|
    /// is a fresh list of size / PAGE_SIZE slots (see
    /// VmCowPages::take_pages_locked()).
    /// Page aligned and the list's length, InvArgs otherwise; OutOfRange past
    /// the end; BadState for a Pinned object, whose pages the kernel's own
    /// mappings rely on staying put; NotSupported for an object with a page
    /// source. A clone's range reads zero afterwards, and its siblings still
    /// see what they saw.
    auto take_pages(usize, usize, VmPageSpliceList *) -> Status;

    /// Puts the slots of |pages| at [offset, offset + size) of an object made
    /// by with_source(), and wakes the faults waiting on them (see
    /// VmCowPages::supply_pages_locked()). Page aligned, an unread list of
    /// size / PAGE_SIZE slots, InvArgs otherwise; OutOfRange past the end.
    /// Only SupplyOptions::AutoRelease: a slot already full keeps what it has
    /// and the supplied page is freed. TransferData, which would replace it,
    /// is NotSupported.
    auto supply_pages(usize, usize, VmPageSpliceList *, SupplyOptions = SupplyOptions::Default)
        -> Status;

    /// Stops this object's pages coming from its page source: the waiters on
    /// pages not supplied fail, and so does every later fault on one. What was
    /// supplied stays. Nothing for an object with no source. Every object over the
    /// same pages, a slice included, is detached with it: the source is the
    /// pages'. See VmCowPages::detach_source_locked().
    auto detach_source() -> void;

    /// The owner id of the provider behind this object's page source, none
    /// for an object with no source: how a pager tells that a VMO is one it
    /// made (PageProvider::owner_id()).
    [[nodiscard]]
    auto source_owner_id() const -> ustl::Option<u64>;

    /// For the write-back of pages to their source, which does not exist yet.
    auto dirty_pages(usize, usize) -> Status {
        return Status::Unimplemented;
    }

    auto write_back_preamble(usize, usize) -> Status {
        return Status::Unimplemented;
    }

    auto write_back_postamble(usize, usize) -> Status {
        return Status::Unimplemented;
    }

    /// Copies |size| bytes starting at byte |offset| of this object into the
    /// kernel buffer |out|. Kernel buffers only: the copy runs under the object's
    /// lock and must not fault. A user buffer goes through read_user(). A range
    /// that does not lie wholly inside the object is OutOfRange and nothing is
    /// copied.
    ///
    /// A page nobody has written reads as zero without committing physical
    /// frames in an anonymous VMO. In a VMO made by with_source() an unsupplied
    /// page waits until the provider supplies it, and fails if the provider
    /// fails it. The same holds for read_user(); write() and write_user()
    /// commit every page they touch.
    auto read(void *out, usize offset, usize size) -> Status;

    /// Stores |value| at |offset| as one aligned 8-byte store.
    ///
    /// write() copies a byte at a time, and a sequence word published for
    /// another CPU to load has to change in one store: a torn word can look
    /// even while the other words do not agree. |offset| not a multiple of 8
    /// is InvArgs.
    auto store_u64(usize offset, u64 value) -> Status;

    /// How many pages of [offset, offset + len) this object's own node holds now:
    /// not the pages it would read from a parent it was cloned from, nor those no
    /// one has written. A range past the end counts as far as the end. Takes the
    /// lock of the pages, so a caller may hold an address space's lock but not
    /// this one.
    [[nodiscard]]
    auto committed_pages(usize offset, usize len) -> usize;

    /// Copies |size| bytes from the kernel buffer |in| into this object, starting
    /// at byte |offset|. The same rules as read(). Commits every page the range
    /// touches.
    auto write(void const *in, usize offset, usize size) -> Status;

    /// Copies |size| bytes starting at byte |offset| of this object straight
    /// into the user buffer |out|, with no kernel buffer in between.
    ///
    /// The copy runs under the object's lock, so a page fault on the user side
    /// is captured rather than resolved in place, and the lock is dropped to
    /// resolve it; see copy_page_by_page(). InvArgs when some page of the user
    /// buffer cannot be made present, OutOfRange as read() has it. The user bytes
    /// before a failure may have been written.
    auto read_user(user_copy::UserOutPtr<u8> out, usize offset, usize size) -> Status;

    /// Copies |size| bytes from the user buffer |in| straight into this object,
    /// starting at byte |offset|. The same rules as read_user().
    auto write_user(user_copy::UserInPtr<u8 const> in, usize offset, usize size) -> Status;

    /// The lock of this object's pages, which are its VmCowPages's and so is the
    /// lock: every object over the same pages, a slice and its parent, answers the
    /// same one.
    ///
    /// Taken inside an address space's lock, never the other way round, and outside
    /// VmObject::mappings_lock(). copy_page_by_page() lets go of it before it
    /// resolves a user fault.
    TA_RETURN_CAPABILITY(m_cow_pages->lock())
    FORCE_INLINE auto lock() const -> lockdep::Lock<sync::Mutex> & {
        return m_cow_pages->lock();
    }

    /// The order every guard of lock() names: the lock is one of a tree's, and
    /// others of the tree are taken while it is held.
    [[nodiscard]]
    FORCE_INLINE
    auto lock_order() const -> LockOrder {
        return m_cow_pages->lock_order();
    }

    /// A cursor walks VmCowPages::m_pages and inserts into it, and lock() is the
    /// one lock that tree has; TA_REQUIRES makes
    /// building one under the address space's lock alone a compile error. |offset| is in this
    /// object's bytes; the cursor walks the shared pages at m_cow_offset past it. The range is
    /// checked against this object's size first, because the page tree is the parent's too, and a
    /// mapping of a slice that ran past the slice's end would otherwise reach the parent's pages
    /// beyond it.
    TA_REQUIRES(m_cow_pages->lock())
    FORCE_INLINE
    auto lookup_cursor_locked(usize offset, usize size)
        -> ustl::Result<VmCowPages::Cursor, Status> {
        if (size > m_size || offset > m_size - size) {
            return ustl::err(Status::OutOfRange);
        }
        return ustl::ok(m_cow_pages->lookup_cursor_locked(m_cow_offset + offset, size));
    }

    /// Whether this object's 2 MiB at |offset| are one block of its pages; see
    /// VmCowPages::find_block_locked(). The range is checked against this
    /// object as lookup_cursor_locked() checks it, so a slice never answers for the
    /// pages past its end.
    [[nodiscard]]
    TA_REQUIRES(m_cow_pages->lock()) auto find_block_locked(usize const offset)
        -> ustl::Option<VmCowPages::FoundBlock> {
        constexpr usize BLOCK = VmCowPages::BLOCK_SIZE;
        if (BLOCK > m_size || offset > m_size - BLOCK) {
            return ustl::NONE;
        }
        return m_cow_pages->find_block_locked(m_cow_offset + offset);
    }

    /// Whether backing allocations attempt 2 MiB contiguous blocks.
    [[nodiscard]]
    auto uses_large_pages() const -> bool {
        return m_cow_pages->uses_large_blocks();
    }

    /// Whether backing pages are permanently resident and pinned.
    [[nodiscard]]
    auto is_pinned() const -> bool {
        return m_cow_pages->is_pinned();
    }

    TA_REQUIRES(m_cow_pages->lock())
    auto add_sibling_view_locked(VmObjectPaged &view) -> void {
        m_views.push_back(view);
    }

    TA_REQUIRES(m_cow_pages->lock())
    auto remove_sibling_view_locked(VmObjectPaged &view) -> void {
        m_views.erase(view);
    }

    TA_REQUIRES(m_cow_pages->lock())
    auto promote_next_view_locked() -> VmObjectPaged *;

    /// Propagate the node's notification through every view of its pages.
    /// Called on the representative with the shared tree lock held.
    TA_REQUIRES(m_cow_pages->lock())
    auto operate_views_locked(usize cow_offset, usize len, RangeOp op) -> void;

    /// Propagate the node's notification through every view of its pages,
    /// accumulating TLB invalidations into |batch| without flushing yet so a
    /// caller operating on several disjoint runs can flush once before freeing
    /// frames.
    TA_REQUIRES(m_cow_pages->lock())
    auto operate_views_locked(usize cow_offset, usize len, RangeOp op, TlbShootdownBatch &batch)
        -> void;

    /// Whether this representative or any sibling view in its group currently
    /// has at least one live VmMapping.
    [[nodiscard]]
    TA_REQUIRES(m_cow_pages->lock()) auto has_views_mappings_locked() const -> bool;

    /// Harvest hardware accessed bits across every view and user mapping
    /// overlapping [cow_offset, cow_offset + len), flushing affected TLBs in
    /// one coalesced batch before returning.
    TA_REQUIRES(m_cow_pages->lock())
    auto harvest_views_locked(usize cow_offset, usize len, AccessedVisitor visit, void *context)
        -> usize;

  private:
    friend class ObjectCache<VmObjectPaged>;

    /// |cow_offset| and |size| are the window of |cowpages| this object is:
    /// 0 and the pages' size for an object created on its own pages, a range
    /// inside them for a slice.
    VmObjectPaged(Flags vmof, ustl::Arc<VmCowPages> cowpages, usize cow_offset, usize size);
    ~VmObjectPaged() override;

    auto commit_range_internal(usize offset, usize size, VmCowPages::CommitMode mode) -> Status;

    /// How absent zero spans in an anonymous read are handed to |copy|.
    enum class ZeroCopyMode : u8 {
        /// Hand |copy| the shared zero page's physmap pointer one page at a
        /// time so user-buffer faults advance |done| page by page.
        PerPage,

        /// Coalesce consecutive absent pages via Cursor::skip_additional_absent()
        /// and hand |copy| a null page pointer for the whole zero span.
        Bulk,
    };

    /// Moves |chunk| bytes between |page| (or nullptr for a coalesced zero span
    /// in ZeroCopyMode::Bulk) and the caller's buffer at |done|, and says
    /// whether a user-side fault stopped it. |page| is writable even for a
    /// read, so that one type serves both directions; the read copies take it
    /// as `u8 const *`.
    using CopyPage =
        ustl::function::Function<auto(u8 *page, usize done, usize chunk)->UserCopyCaptureResult>;

    /// Copies [offset, offset + size) one page at a time, handing |copy| each page and the matching
    /// slice of the caller's buffer: the page walk read(), write(), read_user() and write_user()
    /// share. |copy| is a Function rather than a template parameter: one walk (range check, cursor,
    /// retry loop, livelock check) and one indirect call per page, each copying up to a page,
    /// instead of one instantiation per caller.
    auto copy_page_by_page(usize offset, usize size, bool will_write, CopyPage const &copy,
                           ZeroCopyMode zero_mode = ZeroCopyMode::PerPage) -> Status;

    ustl::Arc<VmCowPages> m_cow_pages;

    /// Where this object's byte 0 sits in m_cow_pages. Every offset into the
    /// pages goes through it, and every range check through the object's size,
    /// which is its window's and not its pages'. The window lives on the object
    /// because a slice shares one VmCowPages with the object it was cut from.
    usize const m_cow_offset;

    bool const m_resizable;

    /// A non-owning list of the other views, held by the representative.
    /// All members refer to the same COW node and share its lock.
    ustl::collections::intrusive::ListMemberHook<> m_view_hook;
    USTL_DECLARE_HOOK_OPTION(Self, m_view_hook, ViewOption);
    USTL_DECLARE_LIST(Self, ViewList, ViewOption);
    ViewList m_views TA_GUARDED(m_cow_pages->lock());
};

using VmoFlags = VmObjectPaged::Flags;

inline auto VmObject::as_paged() -> VmObjectPaged * {
    return type() == Type::Paged ? static_cast<VmObjectPaged *>(this) : nullptr;
}

inline auto VmObject::as_paged() const -> VmObjectPaged const * {
    return type() == Type::Paged ? static_cast<VmObjectPaged const *>(this) : nullptr;
}

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_OBJECT_PAGED_HPP