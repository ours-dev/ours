/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_OBJECT_PHYSICAL_HPP
#define OURS_MM_VM_OBJECT_PHYSICAL_HPP 1

#include <ours/cpu_mask.hpp>
#include <ours/mm/vm_object.hpp>

#include <array>
#include <span>

#include <ustl/option.hpp>

namespace ours::mm {
/// One piece of a physical VMO: the bytes [base, base + size) of physical memory.
struct PhysRun {
    PhysAddr base;
    usize size;
};

/// The object to describe a section of physical memory (Unpaged RAM fragment, Device Memory and e.g.)
///
/// The memory is a list of runs, and the object's bytes are the first run's, then the second's, and
/// so on: the runs need not lie next to one another in physical memory, which is how one VMO can
/// show a program frames that are scattered, such as one page in each CPU's unit. A window onto
/// one stretch of memory is the list of length one. The object owns none of the memory: nothing is
/// freed when it dies, and the frames stay the business of whoever gave them.
class VmObjectPhysical final: public VmObject {
    using Self = VmObjectPhysical;
    using Base = VmObject;

  public:
    /// Where a byte of the object is in physical memory, and how much of its run is left from there.
    struct Located {
        PhysAddr phys;
        usize available;
    };

    /// The most runs one object keeps. They are held in the object itself, so making one allocates
    /// nothing but the object. The longest list anyone asks for is a run per CPU (the counters, a
    /// page of each CPU's unit), so the bound is the number of CPUs the kernel is built for; a
    /// longer list is refused when the object is made.
    constexpr static auto MAX_RUNS = MAX_CPU;

    /// A window onto the one run [pa, pa + size).
    static auto create(PhysAddr pa, usize size, Flags flags, ustl::Arc<Self> *out) -> Status;

    /// A window onto |runs|, in order. InvArgs for no run, more than MAX_RUNS, a run that is empty
    /// or at address 0, a run that reaches past the top of memory, or runs whose sizes together do
    /// not fit a usize; OutOfMem when the object cannot be allocated. Whether the runs are whole
    /// pages is not asked here: a
    /// window onto one run may begin and end inside a page, and the callers that map one hold
    /// themselves to whole pages.
    static auto create(std::span<PhysRun const> runs, Flags flags, ustl::Arc<Self> *out) -> Status;

    auto commit_range(usize offset, usize size) -> Status override {
        m_canary.verify<Self>();

        if (!check_range(offset, size)) {
            return Status::OutOfRange;
        }
        return Status::Ok;
    }

    [[nodiscard]]
    auto size() const -> usize override {
        return m_size;
    }

    [[nodiscard]]
    auto is_pinned() const -> bool override {
        return true;
    }

    /// The address of the byte at |offset| and the bytes that follow it in the same run, for a
    /// mapping that goes page by page; none when |offset| is not inside the object.
    [[nodiscard]]
    auto locate(usize offset) const -> ustl::Option<Located>;

    /// The address of the first byte of [offset, offset + size) when the whole range lies in one run:
    /// a window onto one run is contiguous by being one. BadState when it runs from one run into the
    /// next, since the two are not one stretch of memory even when they happen to touch. A window
    /// that does not start on a page can still be asked for a run of its own bytes, so the alignment
    /// the paged object demands is not asked here.
    auto lookup_contiguous(usize offset, usize size, PhysAddr *out) -> Status override {
        m_canary.verify<Self>();

        if (!size) {
            return Status::InvArgs;
        }
        if (!check_range(offset, size)) {
            return Status::OutOfRange;
        }

        // Inside the object, so there is a run that holds the first byte.
        auto const first = locate(offset);
        DEBUG_ASSERT(first, "offset {} of {} bytes has no run", offset, m_size);
        if (size > first->available) {
            return Status::BadState;
        }

        *out = first->phys;
        return Status::Ok;
    }

  private:
    VmObjectPhysical(std::span<PhysRun const> runs, usize size, Flags flags);

    auto check_range(usize offset, usize size) const -> bool {
        return !(offset > m_size || size > m_size || offset > m_size - size);
    }

    /// The first m_num_runs entries are the runs, fixed when the object is made. There is at least
    /// one, and none of them is empty; the rest are unused.
    std::array<PhysRun, MAX_RUNS> m_runs{};
    usize m_num_runs;
    usize m_size;

    /// The lock VmObject::lock() answers for this object. Its own, because
    /// a physical VMO shares no pages with anything, so there is no tree's
    /// lock for it to take. The base is handed a reference to it before it is
    /// constructed, which is sound: the base only stores the reference, and
    /// nothing locks it until the object is whole.
    lockdep::Lock<sync::Mutex> m_own_lock{lockdep::lock_class<struct VmObjectPhysicalLock>()};
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_OBJECT_PHYSICAL_HPP
