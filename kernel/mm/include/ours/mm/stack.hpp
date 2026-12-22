/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_STACK_HPP
#define OURS_MM_STACK_HPP 1

#include <ours/init.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_area.hpp>

#include <ustl/util/noncopyable.hpp>

namespace ours::mm {
/// A kernel stack. One made by init() keeps the page below base() unmapped and to itself, so
/// running off the low end faults at the first write rather than writing into a neighbour. The
/// boot stack init_first() adopts has no such page.
class Stack final {
    using Self = Stack;

  public:
    /// Room for the deepest thing a thread does with an interrupt taken on top of it: the kernel
    /// tests' teardown paths alone reach 15 KiB of frames in the debug image.
    constexpr static auto DEFAULT_STACK_SIZE = 32_kb;

    Stack();

    ~Stack();

    [[nodiscard]]
    auto init(usize size = DEFAULT_STACK_SIZE) -> Status;

    INIT_CODE
    auto init_first() -> void;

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
    USTL_NO_MOVEABLE_AND_COPYABLE(Stack);

    /// The unmapped page and the mapping above it, destroyed together.
    ustl::Arc<VmArea> m_area;
    VirtAddr m_base;
    usize m_size;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_STACK_HPP
