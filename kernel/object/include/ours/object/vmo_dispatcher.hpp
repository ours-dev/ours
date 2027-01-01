/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_VMO_DISPATCHER_HPP
#define OURS_OBJECT_VMO_DISPATCHER_HPP 1

#include <ours/assert.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/syscall.hpp>
#include <ours/vmo.hpp>

#include <user_copy/user_copy.hpp>

namespace ours::object {
/// Rights a freshly created VMO handle carries. Execute is not among them: mapping a VMO executable
/// takes a handle that was granted it separately. Mint and Destroy let the first holder stamp a
/// badge on a copy and revoke it.
constexpr auto RIGHTS_DEFAULT_VMO = Rights::Basic | Rights::Io | Rights::Property | Rights::Map |
                                    Rights::Signal | Rights::Mint | Rights::Destroy;

using VmoDispatcherBase = SoloDispatcher<VmoDispatcher, RIGHTS_DEFAULT_VMO, Signals::None>;

/// The object-layer face of one mm::VmObject: a range of memory that exists independently of any
/// address space, and that a VmaDispatcher can map. The split between this and VmaDispatcher is the
/// shape of the VM ABI: a VMO is *what* the memory is, a VMA is *where* it appears. That is what
/// lets the same pages be mapped twice, at different addresses with different protections, and
/// makes "hand a program some memory" (pass a VMO handle) a different operation from "put it in
/// that program's address space" (map it into its VMA).
class VmoDispatcher final: public VmoDispatcherBase {
    using Self = VmoDispatcher;
    using Base = VmoDispatcherBase;

  public:
    /// Wraps an already-built VmObject: what kind of VmObject to build is the
    /// caller's decision, not this layer's.
    static auto create(ustl::Arc<mm::VmObject> vmo, KernelHandle<Self> &handle_out,
                       Rights &rights_out) -> Status;

    /// The two kinds of VMO this kernel builds, named here so that a caller in the object layer
    /// never spells mm::VmObjectPaged or mm::VmObjectPhysical itself: the layer above uses
    /// kernel/object and nothing below it, so the object layer owes it a way to say what it wants
    /// without naming mm's types.

    /// Anonymous, zero-filled memory that is resident from the start and never paged out (Pinned,
    /// not lazy): the backing for a stack or an ELF image the kernel loads, which nothing could
    /// service a fault on. A program's own memory is create_user(). `size` is rounded up to a page
    /// by the VMO itself.
    static auto create_resident(usize size, KernelHandle<Self> &handle_out, Rights &rights_out)
        -> Status;

    /// A VMO of |size| bytes (rounded up to whole pages) of physically
    /// contiguous, zeroed memory that starts on a multiple of
    /// 2^|alignment_log2| bytes (0 is a page): a buffer a device is given one
    /// address of (mm::VmObjectPaged::create_contiguous(), which says what it
    /// can and cannot be). The handle has the default VMO rights.
    static auto create_contiguous(usize size, usize alignment_log2, KernelHandle<Self> &handle_out,
                                  Rights &rights_out) -> Status;

    /// A paged VMO that takes over |size| bytes of frames at |base|, reserved
    /// since boot, as its own pages (mm::VmObjectPaged::create_from_wired_pages()):
    /// no copy, and the frames go to the page allocator when the VMO dies.
    /// For the boot image, handed to userboot. Both ends page-aligned.
    static auto create_from_wired_pages(PhysAddr base, usize size, KernelHandle<Self> &handle_out,
                                        Rights &rights_out) -> Status;

    /// The VMO a vmo_create call makes: |size| bytes of anonymous memory, committed lazily (a page
    /// exists only once it is touched), unlike create_resident(), which the kernel uses for memory
    /// that must be resident before ring 3 runs.
    ///
    ///   - InvArgs for an option bit that means nothing. Resizable makes a VMO whose size
    ///     set_size() can change.
    ///   - OutOfRange when |size| is past mm::VmObjectPaged::MAX_SIZE.
    ///   - |size| is rounded up to a page; zero is a valid, empty VMO.
    ///   - The handle's rights are the default VMO rights, which have no Execute (D3).
    ///
    /// The options and the size are both checked before the VmObject is built, the options first.
    static auto create_user(u64 size, VmoOptions options, KernelHandle<Self> &handle_out,
                            Rights &rights_out) -> Status;

    /// A child of this VMO, for vmo_create_child; see the definition. The
    /// rights are the caller's to decide -- they come from the parent's
    /// handle, which this object never sees.
    auto create_child(VmoChildOptions options, u64 offset, u64 size, KernelHandle<Self> &handle_out)
        -> Status;

    /// Whether |options| names a snapshot, of any kind, whatever is beside
    /// it. The one list of them: create_child() makes a clone for exactly
    /// these, and vmo_create_child() gives exactly these Write and takes
    /// Execute away, so a kind added here is added to both. Whether what is
    /// beside it is allowed is not asked here: create_child() refuses
    /// anything but one kind alone.
    static constexpr auto is_snapshot(VmoChildOptions const options) -> bool {
        constexpr auto MASK = VmoChildOptions::SnapshotFull | VmoChildOptions::SnapshotOnWrite |
                              VmoChildOptions::SnapshotModified;
        return !!(options & MASK);
    }

    /// A window onto physical memory that already exists and that this object does not own, such as
    /// MMIO. Nothing here frees it. |base| and |size| are whole pages and neither is 0, or InvArgs;
    /// a window that runs past the top of the address space is OutOfRange. Whether the caller may
    /// have this memory at all is not asked here: that is validate_range()'s, and
    /// vmo_create_physical() asks it first.
    static auto create_physical(PhysAddr base, usize size, KernelHandle<Self> &handle_out,
                                Rights &rights_out) -> Status;

    /// Whether this is a window onto physical memory rather than pages of the
    /// kernel's own. Such a window is installed whole when it is mapped, since
    /// no fault could supply a page of it later (vma_map).
    [[nodiscard]]
    auto is_physical() const -> bool {
        return m_vmo->type() == mm::VmObject::Type::Physical;
    }

    /// The object as pages of the kernel's own, or empty for a window onto physical
    /// memory.
    ///
    /// Behavior: What takes pages, pins them or supplies them asks here and refuses
    /// an empty one.
    [[nodiscard]]
    auto paged() -> ustl::Arc<mm::VmObjectPaged> {
        return ustl::Arc<mm::VmObjectPaged>::adopt(m_vmo.as_ptr_mut()->as_paged());
    }

    FORCE_INLINE
    auto vmo() const -> ustl::Arc<mm::VmObject> const & {
        return m_vmo;
    }

    /// The VMO's size in bytes: the body of the vmo_get_size system call, and the bound
    /// read_user(), write_user() and a mapping check a range against. A whole number of pages,
    /// since every way this kernel builds a VMO rounds its size up to one. No rights are checked
    /// here, and the system call checks none either: any handle may ask. No lock is taken: the size
    /// of a VMO made Resizable can change, so this is a snapshot (see mm::VmObject::size()),
    /// and whatever acts on it checks again under the VMO's lock. It returns the size and no
    /// Status, because asking cannot fail.
    [[nodiscard]]
    auto size() const -> u64 {
        return m_vmo->size();
    }

    /// Where the vDSO's code lies in its VMO: whole pages, from |offset|.
    struct VdsoCode {
        u64 offset = 0;
        u64 size = 0;
    };

    /// The koid of the pager that supplies this VMO's pages, KOID_INVALID for
    /// one no pager does (mm::VmObjectPaged::source_owner_id()): what a pager's
    /// operations check the VMO they are handed against, and what a program
    /// can be told of a VMO.
    [[nodiscard]]
    auto pager_koid() const -> KoId;

    /// Marks this as the vDSO's VMO, the one kernel object every process's system calls go through,
    /// whose one executable segment is |code|. Done once, by whoever lays the vDSO out, before any
    /// process exists; nothing unmarks it.
    ///
    /// What the mark changes (VmaDispatcher::map()): an executable mapping of it is the
    /// registration of the address space's vDSO range, and is allowed only as exactly |code|,
    /// sealed, once per address space; any other mapping of it is read-only and registers nothing.
    /// It is a property of this object and not of a handle to it, so every handle, duplicate and
    /// holder is subject to it alike; a child of it (vmo_create_child) is another object and is not
    /// the vDSO.
    ///
    /// |code| is read from the vDSO file of the kernel package when it is laid out, since the vDSO
    /// is not linked into the kernel, so it cannot disagree with that file. The mark is the code
    /// itself: a VMO nobody marked holds an empty segment, and the vDSO's never is, so is_vdso()
    /// asks whether the segment is empty rather than keeping a second fact that could disagree with
    /// it.
    auto mark_vdso(VdsoCode const code) -> void {
        ASSERT(code.size != 0, "the vDSO's code segment is empty");
        m_vdso_code = code;
    }

    [[nodiscard]]
    FORCE_INLINE
    auto is_vdso() const -> bool {
        return m_vdso_code.size != 0;
    }

    /// The vDSO's code, as mark_vdso() was given it. Meaningful only when
    /// is_vdso().
    [[nodiscard]]
    FORCE_INLINE
    auto vdso_code() const -> VdsoCode {
        return m_vdso_code;
    }

    /// Copies |size| bytes starting at byte |offset| of the VMO into the
    /// kernel buffer |out|. A range not wholly inside the VMO is OutOfRange
    /// and copies nothing; a kind of VMO that cannot be read this way (a
    /// physical one) is NotSupported.
    ///
    /// For the kernel's own use (userabi fills and checks the BootFS VMO
    /// through this and write()). The copy runs under the VMO's lock
    /// (mm::VmObjectPaged::read()) and must not fault, which is why it takes a
    /// kernel buffer; a user buffer goes through read_user(). No rights are
    /// checked here -- that is the caller's, against its handle.
    auto read(void *out, u64 offset, usize size) -> Status {
        return on_paged([&](auto &paged) { return paged.read(out, offset, size); });
    }

    /// Copies [offset, offset + length) of the VMO to the user buffer |out|:
    /// the body of the vmo_read system call.
    ///
    ///   - OutOfRange when the range does not lie wholly inside the VMO,
    ///     checked before anything is read, so nothing is delivered. A
    ///     zero-length range is in range up to and including the end.
    ///   - Zero length is then Ok without looking at |out|.
    ///   - InvArgs when |out| cannot take |length| bytes: outside the user
    ///     half (checked before the first page is read), or unmapped or
    ///     read-only somewhere along it (found while copying, and what was
    ///     copied before that stays there).
    ///   - NotSupported when the VMO cannot be read at all (a physical one),
    ///     but only once the checks above have passed; see the definition.
    ///   - All or nothing on success; no count on failure.
    ///
    /// No rights are checked here; the system call has checked Read.
    auto read_user(user_copy::UserOutPtr<u8> out, u64 offset, usize length) -> Status;

    /// Copies |size| bytes from the kernel buffer |in| into the VMO at byte
    /// |offset|. The same rules as read().
    auto write(void const *in, u64 offset, usize size) -> Status {
        return on_paged([&](auto &paged) { return paged.write(in, offset, size); });
    }

    /// One aligned 8-byte store at |offset|. See mm::VmObjectPaged::store_u64().
    auto store_u64(u64 offset, u64 value) -> Status {
        return on_paged([&](auto &paged) { return paged.store_u64(offset, value); });
    }

    /// Copies |length| bytes from the user buffer |in| into the VMO at byte
    /// |offset|: the body of the vmo_write system call, read_user()'s mirror.
    ///
    ///   - OutOfRange when the range does not lie wholly inside the VMO,
    ///     checked before anything is written.
    ///   - Zero length is then Ok without looking at |in|.
    ///   - InvArgs when |in| cannot give |length| bytes: outside the user half
    ///     (checked before the first page is touched), or unmapped somewhere
    ///     along it (found while copying). The VMO bytes before that point may
    ///     have been written by then.
    ///   - NotSupported when the VMO cannot be written this way (a physical
    ///     one), once the checks above have passed.
    ///
    /// No rights are checked here; the system call has checked Write.
    auto write_user(user_copy::UserInPtr<u8 const> in, u64 offset, usize length) -> Status;

    /// Makes the VMO |size| bytes long, rounded up to a page: the body of the
    /// vmo_set_size system call.
    ///
    ///   - NotSupported for a VMO that was not made Resizable, whatever |size|.
    ///   - OutOfRange past mm::VmObjectPaged::MAX_SIZE, checked before the
    ///     rounding.
    ///   - Otherwise the VMO's own answer (mm::VmObjectPaged::resize()): BadState
    ///     for a pinned page of a tail being cut.
    ///
    /// No rights are checked here; the system call has checked Write.
    auto set_size(u64 size) -> Status;

    /// Does |op| to [|offset|, |offset| + |size|): the body of the vmo_op_range
    /// system call.
    ///
    ///   - InvArgs for a value that is not a VmoOp, checked first.
    ///   - NotSupported for Commit, which is not built.
    ///   - Zero is the VMO's (mm::VmObjectPaged::zero()): any byte range;
    ///     OutOfRange, NotSupported for a VMO with a page source, OutOfMem.
    ///   - Decommit is the VMO's (mm::VmObjectPaged::decommit()): OutOfRange,
    ///     InvArgs for a range off a page, BadState for a pinned page,
    ///     NotSupported for a VMO that cannot say what a hole in it reads.
    ///
    /// No rights are checked here; the system call has checked Write.
    auto op_range(VmoOp op, u64 offset, u64 size) -> Status;

  private:
    /// Dispatcher::rc_destroy() calls ~Self() when the last reference goes, so
    /// the destructor stays private to callers.
    friend class Dispatcher;

    // VmaDispatcher::map() checks the canary of the VMO it is handed.
    friend class VmaDispatcher;

    /// Runs |op| on the pages: the one place that answers NotSupported for a window
    /// onto physical memory, which has none.
    template <typename Op>
    auto on_paged(Op const &op) -> Status {
        auto *const paged = m_vmo.as_ptr_mut()->as_paged();
        return paged != nullptr ? op(*paged) : Status::NotSupported;
    }

    explicit VmoDispatcher(ustl::Arc<mm::VmObject> vmo);
    ~VmoDispatcher();

    ustl::Arc<mm::VmObject> m_vmo;

    /// See mark_vdso(): empty until the mark, which is all is_vdso() reads.
    /// Written before the object is shared, read after: no synchronisation
    /// needed.
    VdsoCode m_vdso_code;
};

} // namespace ours::object

#endif // #ifndef OURS_OBJECT_VMO_DISPATCHER_HPP
