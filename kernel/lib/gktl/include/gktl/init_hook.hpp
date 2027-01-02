/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
// Init hooks: what a subsystem asks the boot to run once the things it needs are up. The boot path
// (kernel/top/main.cpp) brings one thing up after another and announces each level as it passes
// it; a hook names the level it waits for, and nobody names the hook.
#ifndef GKTL_INIT_HOOK_HPP
#define GKTL_INIT_HOOK_HPP 1

#include <gktl/types.hpp>

#include <algorithm>
#include <functional>
#include <span>

/// Registers |HOOK|, a function that takes and returns nothing, to run at |LEVEL|.
///
/// Behavior: the descriptor is a constant. What the boot sorts is a table of pointers to the
/// descriptors, since a constant object must not be written to.
#define GKTL_INIT_HOOK(NAME, HOOK, LEVEL)                                                          \
    static_assert((LEVEL) != ::gktl::InitLevel::Complete,                                          \
                  "InitLevel::Complete runs no hooks: register at an earlier level");              \
    LINK_SECTION(".init.rodata.gktl.init_hook")                                                    \
    FORCE_USED constexpr static ::gktl::InitHook const GKTL_INIT_HOOK_##NAME = {HOOK, LEVEL,       \
                                                                                #NAME};            \
    LINK_SECTION(".init.data.gktl.init_hooks")                                                     \
    FORCE_USED constinit static ::gktl::InitHook const *GKTL_INIT_HOOK_ENTRY_##NAME =              \
        &GKTL_INIT_HOOK_##NAME;

namespace gktl {
/// The stages of the boot, in order. A hook at a level runs once that stage is up and before the
/// next one starts, so what it may use is every stage up to its own. A hook that has to follow
/// another hook needs a level of its own after that one: within a level the order is the linker's.
enum class InitLevel : u8 {
    /// The boot CPU has its descriptor tables and its console; the handoff can be read.
    ArchEarly,
    /// The firmware's tables are found.
    Acpi,
    /// Every CPU the machine may run has its number and is in the possible mask.
    CpuTopology,
    /// The last memory anyone takes from the boot allocator by address.
    EarlyMemory,
    /// Memory and CPUs are known by NUMA node.
    Numa,
    /// The page allocator owns memory.
    Pmm,
    /// Every possible CPU has its per-CPU unit, with its objects constructed.
    CpuLocal,
    /// Every possible CPU is on a node.
    CpuPlacement,
    /// kmalloc and the object caches.
    Heap,
    /// The kernel's address space and vmalloc.
    Vmm,
    /// The kernel objects that other objects need to exist.
    KernelObjects,
    /// The interrupt controllers, with a line for every pin.
    Irq,
    /// Devices that only need an interrupt line, the boot's periodic tick among them.
    IrqDevices,
    /// The timer with a known frequency that the next two are measured against.
    ReferenceTimer,
    /// The boot CPU's own timer.
    CpuTimer,
    /// The clock that time is read from.
    ClockSource,
    /// Every possible CPU has a scheduler and an idle thread.
    Threading,
    /// The kernel threads that serve the whole machine.
    KernelThreads,
    /// The rest of the architecture, which runs on a thread and may sleep.
    Arch,
    /// Every CPU that starts has started.
    Platform,
    /// The boot is over, and the `.init*` sections are about to go.
    Complete,
};

struct InitHook {
    using Fn = auto (*)() -> void;

    Fn fn;
    InitLevel level;
    char const *name;
};

/// A set of hooks on its way through the levels.
class InitSequence {
  public:
    /// Takes the table |hooks|, in any order, and sorts it in place at the first advance_to().
    constexpr explicit InitSequence(std::span<InitHook const *> const hooks) : m_waiting(hooks) {}

    /// Runs every hook that waits for a level below |level|, each once.
    ///
    /// Behavior: they run by level, and within a level in the order of their descriptors in
    /// memory, which is the order the linker laid them out in. A level that was passed already
    /// has nothing left to run.
    constexpr auto advance_to(InitLevel const level) -> void {
        if (!m_sorted) {
            std::ranges::sort(m_waiting, [](InitHook const *const lhs, InitHook const *const rhs) {
                if (lhs->level != rhs->level) {
                    return lhs->level < rhs->level;
                }
                return std::less<>{}(lhs, rhs);
            });
            m_sorted = true;
        }

        while (!m_waiting.empty() && m_waiting.front()->level < level) {
            // Off the list before it runs, so that a hook is never run twice.
            auto const *const hook = m_waiting.front();
            m_waiting = m_waiting.subspan(1);
            hook->fn();
        }
    }

    /// The hooks that have not run.
    [[nodiscard]]
    constexpr auto num_waiting() const -> usize {
        return m_waiting.size();
    }

  private:
    std::span<InitHook const *> m_waiting;
    bool m_sorted = false;
};

/// Says that the boot is about to bring |level| up: every registered hook that waits for an
/// earlier level runs.
auto set_init_level(InitLevel level) -> void;

} // namespace gktl

#endif // GKTL_INIT_HOOK_HPP
