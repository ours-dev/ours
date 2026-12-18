/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_FAULT_HPP
#define OURS_MM_VM_FAULT_HPP 1

#include <ours/mm/page_request.hpp>
#include <ours/types.hpp>

#include <ustl/util/enum_bits.hpp>

namespace ours::mm {
/// One page fault, as it travels from the architecture's fault entry down to the mapping that has
/// to resolve it. Built on the faulting thread's own stack by VmAspace::page_fault_internal() and
/// handed down by pointer.
struct VmFault {
    enum class Cause {
        /// No fault attributes.
        None,

        /// The access writes to the page.
        Write = 0_bit,

        /// The translation was absent when the access faulted.
        Absent = 1_bit,

        /// The access originated in user mode.
        User = 2_bit,

        /// The fault was raised by the kernel (VmAspace::soft_fault()), not by the hardware: a copy
        /// that captured a fault resolves it out of line. For page aging: the access of a hardware
        /// fault is retried through the page-table entry, whose accessed bit records it, so the
        /// lookup that resolves a fault without this cause skips the software mark that every other
        /// lookup makes (VmCowPages::Cursor::disable_mark_accessed()).
        Software = 3_bit,

        /// The access was an instruction fetch. Without it a fetch looks like a read to the
        /// mapping, and a read is allowed on a page that is present but not executable, so a fetch
        /// from such a page (a user stack, which is NX) would be answered as a spurious fault and
        /// retried for ever instead of killing the process. VmMapping::page_fault() refuses this
        /// cause on a region without MmuFlags::Executable.
        Instruction = 4_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Cause);

    /// The faulting address exactly as the hardware reported it (x86 takes it from CR2), not page
    /// aligned; VmMapping::page_fault() aligns it down itself, so the unaligned value stays
    /// available to anything that wants to know which byte was touched.
    VirtAddr va;

    /// How many pages the resolver may serve in one go, the faulting one included: a ceiling, not a
    /// demand. fault() serves one page today.
    usize num_pages;

    Cause cause;

    /// The waiting token, held by value so it lives on the faulting thread's stack for as long as
    /// the retry loop around it runs. The fault path must not allocate, since an allocation can
    /// recurse into reclaim, which can fault again; so the require_page() chain threads a
    /// MultiPageRequest * down from the caller. A MultiPageRequest rather than a bare PageRequest
    /// because it bundles the read request with the anonymous one, and each layer picks out the
    /// slot it knows how to fill.
    MultiPageRequest page_request;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_FAULT_HPP