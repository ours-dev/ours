/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_ARCH_ENTRY_HPP
#define OURS_ARCH_ENTRY_HPP 1

#include <ours/arch/aspace_layout.hpp>
#include <ours/arch/x86/descriptor.hpp>
#include <ours/arch/x86/entry.hpp>
#include <ours/assert.hpp>

#include <arch/interrupt.hpp>
#include <arch/x86/macro/system.hpp>

namespace ours {
namespace {
    /// Whether `pc` may be where a user thread starts or resumes: an address inside the user
    /// address space.
    ///
    /// This keeps IRETQ and SYSRET from faulting in ring 0. On Intel both raise #GP on a
    /// non-canonical return address *before* the privilege change: in ring 0, after the swapgs that
    /// put the user's %gs back, and for SYSRET on the user's stack too. interrupt_common sees a
    /// kernel CS in that #GP's frame, skips its swapgs, and runs the handler on per-CPU data the
    /// user placed. AMD raises the fault in ring 3 instead, as does QEMU's TCG, so booting under
    /// QEMU shows nothing worse than a killed process.
    ///
    /// The user range lies wholly below the 2^47 split, so anything inside it is canonical. Every
    /// path that sets a user pc asks this (ThreadDispatcher::start() does, and so must thread-state
    /// writes, signal returns and exception resumes). SYSRET's own return address needs no check;
    /// see USER_ASPACE_SIZE.
    ///
    /// 0 is refused: TaskState's entry defaults to 0, so accepting it would only let a caller that
    /// forgot to set one start a thread nowhere.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto arch_is_valid_user_pc(VirtAddr pc) -> bool {
        return pc >= USER_ASPACE_BASE && pc < USER_ASPACE_BASE + USER_ASPACE_SIZE;
    }

    /// The caller must have interrupts off. x86_enter_uspace swaps GS to the
    /// user's base before it reaches iretq, and an interrupt taken in between
    /// sees a kernel CS in its frame, so the entry stub skips its own swapgs
    /// and runs the handler with the user's GS base under every per-CPU access.
    /// IF=1 in the frame being built is what turns interrupts back on,
    /// atomically with the privilege change.
    ///
    /// The entry point is checked once more here, in every build: this is the
    /// last moment a bad one is a kernel panic with the kernel's own %gs
    /// rather than a ring-0 #GP on the user's. Callers are expected to have
    /// refused it already (ThreadDispatcher::start()).
    [[noreturn]] FORCE_INLINE
    auto arch_enter_uspace(arch::IrqFrame *frame) -> void {
        DEBUG_ASSERT(arch::irqs_disabled());
        ASSERT(arch_is_valid_user_pc(VirtAddr{frame->ip}), "entering user mode at {:#x}",
               frame->ip);
        x86_enter_uspace(frame);
    }

    FORCE_INLINE
    auto arch_build_uspace_irqframe(arch::IrqFrame *frame, VirtAddr ip, VirtAddr sp, usize arg1,
                                    usize arg2) -> void {
        using arch::ArchCpuState;

        frame->ip = std::to_underlying(ip);
        frame->usp = std::to_underlying(sp);

        frame->cs = X86_GDT_USER_CODE64;
        frame->uss = X86_GDT_USER_DATA;
        // IOPL 0, stated rather than left to the zeroed frame: IOPL is the highest CPL allowed to
        // run in/out/cli/sti without faulting, and ring 3 is CPL 3, so a nonzero value below 3
        // grants nothing. Port access for a user driver is the TSS I/O bitmap's job, per task, not
        // a flag every process inherits.
        frame->flags.set<ArchCpuState::IOPL>(0).set<ArchCpuState::IF>(1);

        // The entry point's first argument (rdi).
        frame->di = arg1;
        frame->si = arg2;
    }

} // namespace
} // namespace ours

#endif // #ifndef OURS_ARCH_ENTRY_HPP