/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// ktl::Vec on the kernel heap: an element lives from when it is added to when it is removed, in
// storage aligned for it, taken with the flags the caller gave. What each operation does to the
// elements is //system/lib/ustl:vec-test's to check, on the host.
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/cfg.hpp>
#include <ours/task/auto_preempt_disabler.hpp>

#include <utility>

#include <arch/auto_interrupt_disabler.hpp>
#include <heap/kmalloc.hpp>
#include <ktest/ktest.hpp>
#include <ktl/vec.hpp>

namespace ours {
namespace {
    using ustl::collections::Error;

    /// Move-only, with no default constructor, and counted in |alive| while it owns its place.
    class Token final {
      public:
        explicit Token(int &alive) : m_alive(&alive) {
            *m_alive += 1;
        }
        Token(Token &&other) noexcept : m_alive(std::exchange(other.m_alive, nullptr)) {}
        auto operator=(Token &&other) noexcept -> Token & {
            std::swap(m_alive, other.m_alive);
            return *this;
        }
        ~Token() {
            if (m_alive != nullptr) {
                *m_alive -= 1;
            }
        }

      private:
        int *m_alive;
    };

    KTEST(KtlVec, AnElementIsLetGoWhenItIsRemoved) {
        auto alive = 0;
        ktl::Vec<Token> vec;
        for (auto i = 0; i < 9; ++i) {
            ASSERT_FALSE(vec.try_emplace_back(alive).is_err());
        }
        EXPECT_EQ(alive, 9);

        vec.pop_back();
        EXPECT_EQ(alive, 8);
        vec.erase(vec.begin() + 2);
        EXPECT_EQ(alive, 7);
        vec.erase(vec.begin(), vec.begin() + 3);
        EXPECT_EQ(alive, 4);
        ASSERT_FALSE(vec.try_reserve(64).is_err());
        EXPECT_EQ(alive, 4);
        vec.clear();
        EXPECT_EQ(alive, 0);
        EXPECT_EQ(vec.capacity(), usize{64});
    }

    KTEST(KtlVec, AnOverAlignedElementIsAligned) {
        struct alignas(512) Wide {
            u8 bytes[512];
        };
        ktl::Vec<Wide> vec;
        auto aligned = 0;
        for (auto i = 0; i < 20; ++i) {
            auto added = vec.try_emplace_back();
            ASSERT_FALSE(added.is_err());
            aligned += reinterpret_cast<usize>(added.unwrap()) % alignof(Wide) == 0;
        }
        EXPECT_EQ(aligned, 20);
    }

    KTEST(KtlVec, GrowsWhereNothingMaySleep) {
        // Past the largest size class, so that the storage is a block of pages as well.
        constexpr auto COUNT = usize{4 * PAGE_SIZE};
        ktl::Vec<u8> vec;
        auto alive = 0;
        ktl::Vec<Token> tokens;
        {
            arch::AutoInterruptDisabler const irq;
            task::AutoPreemptDisabler const preempt;
            ASSERT_FALSE(vec.try_push_back(u8{7}, mm::ALLOC_ATOMIC).is_err());
            ASSERT_FALSE(vec.try_resize(COUNT, mm::ALLOC_ATOMIC).is_err());
            for (auto i = 0; i < 6; ++i) {
                ASSERT_FALSE(tokens.try_emplace_back_with(mm::ALLOC_ATOMIC, alive).is_err());
            }
        }
        EXPECT_EQ(vec.size(), COUNT);
        EXPECT_EQ(vec[0], u8{7});
        EXPECT_EQ(vec[COUNT - 1], u8{0});
        EXPECT_EQ(alive, 6);
        tokens.clear();
        EXPECT_EQ(alive, 0);
    }

    KTEST(KtlVec, WhatTheHeapCannotServeIsAnErrorAndChangesNothing) {
        ktl::Vec<u8> vec;
        ASSERT_FALSE(vec.try_push_back(u8{7}).is_err());
        EXPECT_TRUE(vec.try_reserve(heap::KMALLOC_MAX_SIZE + 1).unwrap_err() == Error::OutOfMemory);
        EXPECT_TRUE(vec.try_resize(heap::KMALLOC_MAX_SIZE + 1).unwrap_err() == Error::OutOfMemory);
        EXPECT_TRUE(vec.try_insert(vec.size() + 1, u8{9}).unwrap_err() == Error::InvArgs);

        ktl::Vec<u64> wide;
        EXPECT_TRUE(wide.try_reserve(~usize{0}).unwrap_err() == Error::CapacityOverflow);
        EXPECT_EQ(vec.size(), usize{1});
        EXPECT_EQ(vec[0], u8{7});
    }
} // namespace
} // namespace ours
