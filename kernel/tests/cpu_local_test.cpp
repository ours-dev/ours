/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// CpuLocal.GrowsIntoVirtualWindowAndRollsBackOnOom: verifies that dynamic
// per-CPU allocations grow cleanly from an embedded chunk 0 into the reserved
// virtual window, isolate every CPU's copy, validate degenerate sizes, pin
// cleanly under IrqSave and IrqSaveAndPreemptDisable, and roll back partial
// chunk growth on frame OOM without wedging the slot.
#include <ours/arch/aspace_layout.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/priv/alloc_failure.hpp>
#include <ours/task/auto_preempt_disabler.hpp>

#include <cstdint>

#include <ktest/ktest.hpp>

namespace ours {
namespace {
    struct PageBlock {
        u64 tag = 0;
        u64 pad[511]{};
    };
    static_assert(sizeof(PageBlock) == PAGE_SIZE);

    KTEST(CpuLocal, GrowsIntoVirtualWindowAndRollsBackOnOom) {
        // Degenerate sizes must return empty without allocating.
        auto const zero = mm::CpuLocal::allocate<u64>(0, alignof(u64));
        EXPECT_FALSE(static_cast<bool>(zero), "zero-count allocation is empty");

        auto const overflow = mm::CpuLocal::allocate<u64>(~usize{0}, alignof(u64));
        EXPECT_FALSE(static_cast<bool>(overflow), "overflowing count allocation is empty");

        // Larger than DYN_FIRST_CHUNK_SIZE (16 KiB) so it forces a new dynamic
        // chunk in the reserved virtual window.
        constexpr auto BLOCKS = ArchCpuLocal::DYN_FIRST_CHUNK_SIZE / sizeof(PageBlock) + 1;

#if MM_TEST_ALLOC_FAILURE
        {
            using mm::test::AllocationFailure;
            using mm::test::AllocationSite;
            // skip = 0 fails the DynChunk metadata page; skip = 1 fails unit 0;
            // skip = 4 fails mid-loop after mapping earlier units, exercising
            // unmap_chunk() rollback and slot release.
            for (auto const skip: {usize{0}, usize{1}, usize{4}}) {
                AllocationFailure failure(AllocationSite::Frame, skip);
                auto failed = mm::CpuLocal::allocate<PageBlock>(BLOCKS, PAGE_SIZE);
                EXPECT_FALSE(static_cast<bool>(failed),
                             "chunk growth fails cleanly on frame allocation failure");
                EXPECT_TRUE(failure.triggered(), "frame allocation failure site was hit");
            }
        }
#endif

        // Retry after OOM (or initial growth when fault injection is off): must
        // succeed and place every CPU's copy in the reserved virtual window.
        auto blocks = mm::CpuLocal::allocate<PageBlock>(BLOCKS, PAGE_SIZE);
        ASSERT_TRUE(static_cast<bool>(blocks), "dynamic growth into virtual window succeeds");
        EXPECT_EQ(blocks.count(), BLOCKS);

        // Every CPU gets its own isolated, page-aligned copy inside the window.
        for (auto cpu = CpuNum{0}; cpu < MAX_CPU; ++cpu) {
            auto *const ptr = &blocks.ref_mut(cpu);
            auto const va = VirtAddr{reinterpret_cast<usize>(ptr)};
            EXPECT_TRUE((reinterpret_cast<usize>(ptr) % PAGE_SIZE) == 0,
                        "allocated per-CPU block honors requested alignment");
            EXPECT_TRUE(va >= ARCH_CPU_LOCAL_VIRT_BASE &&
                            va < ARCH_CPU_LOCAL_VIRT_BASE + ARCH_CPU_LOCAL_SIZE,
                        "grown chunk resolves inside the reserved virtual window");
            for (auto i = usize{0}; i < BLOCKS; ++i) {
                ptr[i].tag = (u64{cpu} << 32) | u64{i + 1};
            }
        }

        for (auto cpu = CpuNum{0}; cpu < MAX_CPU; ++cpu) {
            auto const *const ptr = &blocks.ref_mut(cpu);
            for (auto i = usize{0}; i < BLOCKS; ++i) {
                auto const expected = (u64{cpu} << 32) | u64{i + 1};
                EXPECT_EQ(ptr[i].tag, expected);
            }
        }

        // Verify Pinned with both single saver and ordered two-member pair.
        {
            mm::CpuLocal::Pinned<PageBlock, IrqSave> pinned{blocks};
            auto const expected = (u64{pinned.cpu()} << 32) | u64{1};
            EXPECT_EQ(pinned->tag, expected);
        }
        {
            mm::CpuLocal::Pinned<PageBlock, IrqSaveAndPreemptDisable> pinned{blocks};
            auto const expected = (u64{pinned.cpu()} << 32) | u64{1};
            EXPECT_EQ(pinned->tag, expected);
        }

        blocks.reset();
        EXPECT_FALSE(static_cast<bool>(blocks), "reset clears PerCpu handle");
    }
} // namespace
} // namespace ours
