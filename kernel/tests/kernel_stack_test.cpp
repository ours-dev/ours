/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// KernelStack: what lies below a thread's kernel stack. A thread that runs off
// the end has to fault there, so nothing may be mapped in the guard, and
// nothing may be placed in it later. What the fault then says is `crash
// how=stack-overflow`'s to check, since it ends the machine.
#include <ours/assert.hpp>
#include <ours/mm/cfg.hpp>
#include <ours/mm/stack.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/task/thread.hpp>

#include <ktest/ktest.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {

    constexpr auto GUARD = mm::Stack::GUARD_SIZE;

    /// How many pages of [base, base + size) the kernel's page tables map.
    auto pages_mapped(VirtAddr const base, usize const size) -> usize {
        auto &tables = mm::VmAspace::kernel_aspace()->arch_aspace();
        auto mapped = usize{0};
        for (auto at = usize{0}; at < size; at += PAGE_SIZE) {
            auto pa = PhysAddr{};
            auto flags = mm::MmuFlags{};
            if (tables.query(base + at, &pa, &flags) == Status::Ok) {
                mapped += 1;
            }
        }
        return mapped;
    }

    /// Asks the kernel's root area for |size| bytes at |where|, and gives them back at once.
    auto place_at(VirtAddr const where, usize const size) -> Status {
        auto root = mm::VmAspace::kernel_aspace()->root_vma();
        ustl::Arc<mm::VmArea> area;
        auto const status =
            root->create_subvma(where, size, mm::VmaFlags::Read, "kernel_stack_test", &area);
        if (status == Status::Ok) {
            auto _ = root->destroy_child(*area);
        }
        return status;
    }

    /// The bytes of this function's own frame. It has the two kinds of assertion a kernel function
    /// typically carries, one with a message that takes an argument and one without a message.
    [[gnu::noinline]]
    auto frame_of_a_function_that_asserts(usize const value) -> usize {
        DEBUG_ASSERT(value != 0, "value={}", value);
        DEBUG_ASSERT(value != 1);
        return reinterpret_cast<usize>(__builtin_frame_address(0)) -
               reinterpret_cast<usize>(__builtin_stack_address());
    }

    // Every function on a deep path carries what its assertions add to its frame, so a line buffer
    // there is paid for dozens of times over on a 16 KiB stack.
    KTEST(KernelStack, AnAssertionAddsNoBufferToItsCallersFrame) {
        auto volatile value = usize{2};
        EXPECT_TRUE(frame_of_a_function_that_asserts(value) < 128);
    }

    KTEST(KernelStack, NothingIsMappedBelowIt) {
        mm::Stack stack;
        ASSERT_EQ(stack.init(), Status::Ok);

        EXPECT_EQ(stack.size(), mm::Stack::DEFAULT_STACK_SIZE);
        EXPECT_EQ(pages_mapped(stack.base(), stack.size()), stack.size() / PAGE_SIZE);
        EXPECT_EQ(pages_mapped(stack.base() - GUARD, GUARD), usize{0});
    }

    KTEST(KernelStack, NothingCanBePlacedInItsGuard) {
        mm::Stack stack;
        ASSERT_EQ(stack.init(), Status::Ok);

        EXPECT_EQ(place_at(stack.base() - PAGE_SIZE, PAGE_SIZE), Status::AlreadyExists);
        EXPECT_EQ(place_at(stack.base() - GUARD, PAGE_SIZE), Status::AlreadyExists);
    }

    KTEST(KernelStack, GivesItsGuardBackToo) {
        auto low = VirtAddr{};
        {
            mm::Stack stack;
            ASSERT_EQ(stack.init(), Status::Ok);
            low = stack.base() - GUARD;
        }
        EXPECT_EQ(place_at(low, GUARD + mm::Stack::DEFAULT_STACK_SIZE), Status::Ok);
    }

    KTEST(KernelStack, KnowsWhichAddressesItGuards) {
        mm::Stack stack;
        EXPECT_FALSE(stack.guards(VirtAddr{}), "a stack with no memory guards nothing");
        ASSERT_EQ(stack.init(), Status::Ok);

        EXPECT_FALSE(stack.guards(stack.base()));
        EXPECT_TRUE(stack.guards(stack.base() - 1));
        EXPECT_TRUE(stack.guards(stack.base() - GUARD));
        EXPECT_FALSE(stack.guards(stack.base() - GUARD - 1));
        EXPECT_FALSE(stack.guards(stack.top()));
    }

    KTEST(KernelStack, TheRunningThreadHasOne) {
        auto const &stack = task::Thread::Current::get()->kernel_stack();
        EXPECT_EQ(pages_mapped(stack.base() - GUARD, GUARD), usize{0});
        EXPECT_TRUE(stack.guards(stack.base() - 1));
    }

} // namespace
} // namespace ours
