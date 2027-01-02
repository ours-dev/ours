/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_STACK_HPP
#define OURS_MM_STACK_HPP 1

#include <ours/init.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_area.hpp>


namespace ours::mm {
// Every byte a thread is made of has a name: a gap is a padding member, sized to be renamed into
// the next field that needs the room.
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wpadded"

/// The stack a thread runs on in the kernel. An interrupt taken there runs on it too.
///
/// It grows down, and nothing is ever mapped in the GUARD_SIZE bytes below it. So a thread that runs
/// off the end takes a fault at once, instead of writing over whatever the kernel mapped there. The
/// fault's report asks guards() whether that is what happened.
class Stack final {
    using Self = Stack;

  public:
    /// Set by the build, together with GUARD_SIZE and the largest frame a function may have
    /// (//kernel/products:kernel_stack).
    constexpr static auto DEFAULT_STACK_SIZE = usize{KERNEL_STACK_SIZE};
    constexpr static auto GUARD_SIZE = usize{KERNEL_STACK_GUARD_SIZE};
    static_assert(DEFAULT_STACK_SIZE % PAGE_SIZE == 0 && GUARD_SIZE % PAGE_SIZE == 0,
                  "a stack and its guard are whole pages");

    Stack();

    ~Stack();

    [[nodiscard]]
    auto init(usize size = DEFAULT_STACK_SIZE) -> Status;

    /// Takes over the stack the boot code has been running on, which has no guard.
    INIT_CODE
    auto init_first() -> void;

    /// Whether |addr| is in the guard below this stack: what was running there needed more stack
    /// than there is.
    [[nodiscard]]
    auto guards(VirtAddr addr) const -> bool;

    [[nodiscard]]
    FORCE_INLINE
    auto top() const -> VirtAddr {
        return m_base + m_size;
    }

    [[nodiscard]]
    FORCE_INLINE
    auto base() const -> VirtAddr {
        return m_base;
    }

    [[nodiscard]]
    FORCE_INLINE
    auto size() const -> usize {
        return m_size;
    }

  private:
    Stack(Stack const &) = delete ("a thread runs on it");
    auto operator=(Stack const &) -> Stack & = delete ("a thread runs on it");

    /// The guard and, above it, the one mapping. Both are given back with it. None for the boot stack.
    ustl::Arc<VmArea> m_area;
    VirtAddr m_base;
    usize m_size;
};
#pragma clang diagnostic pop

} // namespace ours::mm

#endif // #ifndef OURS_MM_STACK_HPP
