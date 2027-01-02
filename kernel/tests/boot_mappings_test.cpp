/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// What the boot leaves mapped in the kernel's address space. Nothing may be writable and
// executable at once, the `.init*` sections and the trampoline are gone before their frames are
// anyone else's, and the handoff record is read where it will still be mapped tomorrow.
//
// The page tables are read here by hand, entry by entry, and not through ArchVmAspace: the walk is
// the evidence, so it does not go through the code it judges.
#include <ours/boot/handoff.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vmm.hpp>

#include <ktest/ktest.hpp>
#include <ktl/rwonce.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    constexpr auto PRESENT = u64{1} << 0;
    constexpr auto WRITABLE = u64{1} << 1;
    constexpr auto LARGE = u64{1} << 7;
    constexpr auto NO_EXECUTE = u64{1} << 63;
    constexpr auto ADDRESS = u64{0x000f'ffff'ffff'f000};
    constexpr auto NUM_ENTRIES = usize{512};
    constexpr auto TOP_LEVEL = u32{4};

    /// One run of memory that one page table entry maps, with what the whole walk to it permits.
    struct Leaf {
        u64 va;
        u64 size;
        bool writable;
        bool executable;
    };

    /// Every present leaf under the table at |table|, which covers the addresses from |base|.
    template <typename Visit>
    auto visit_leaves(u64 const table, u32 const level, u64 const base, bool const writable,
                      bool const executable, Visit const &visit) -> void {
        auto const *const entries = mm::PhysMap::phys_to_virt<u64 const>(PhysAddr{table});
        auto const span = u64{1} << (PAGE_SHIFT + 9 * (level - 1));
        for (auto i = usize{0}; i < NUM_ENTRIES; ++i) {
            auto const entry = ktl::read_once(entries[i]);
            if ((entry & PRESENT) == 0) {
                continue;
            }
            auto const can_write = writable && (entry & WRITABLE) != 0;
            auto const can_execute = executable && (entry & NO_EXECUTE) == 0;
            auto const va = base + i * span;
            if (level > 1 && (entry & LARGE) == 0) {
                visit_leaves(entry & ADDRESS, level - 1, va, can_write, can_execute, visit);
                continue;
            }
            visit(Leaf{.va = va, .size = span, .writable = can_write, .executable = can_execute});
        }
    }

    /// Every leaf of the kernel's address space. The upper half's addresses come without their
    /// sign extension, which no comparison below needs once canonical() has put it back.
    template <typename Visit>
    auto visit_kernel_leaves(Visit const &visit) -> void {
        auto const root = mm::VmAspace::kernel_aspace()->arch_aspace().pgd_phys();
        visit_leaves(std::to_underlying(root), TOP_LEVEL, 0, true, true, visit);
    }

    constexpr auto canonical(u64 const va) -> u64 {
        constexpr auto SIGN = u64{1} << 47;
        if ((va & SIGN) == 0) {
            return va;
        }
        return va | ~(SIGN - 1);
    }

    KTEST(BootMappings, NothingIsWritableAndExecutable) {
        auto num_leaves = usize{0};
        auto num_bad = usize{0};
        visit_kernel_leaves([&num_leaves, &num_bad](Leaf const &leaf) {
            ++num_leaves;
            if (leaf.writable && leaf.executable) {
                ++num_bad;
                log::error("writable and executable: [{:#x}, +{:#x})", canonical(leaf.va),
                           leaf.size);
            }
        });
        EXPECT_TRUE(num_leaves > 0, "the walk reads the kernel's page tables");
        EXPECT_EQ(num_bad, usize{0});
    }

    KTEST(BootMappings, TheInitSectionsAreNotMapped) {
        auto const first = reinterpret_cast<usize>(mm::KERNEL_INIT_START);
        auto const last = reinterpret_cast<usize>(mm::KERNEL_INIT_END);
        ASSERT_TRUE(first < last, "the kernel has init sections");

        auto num_mapped = usize{0};
        visit_kernel_leaves([first, last, &num_mapped](Leaf const &leaf) {
            auto const va = canonical(leaf.va);
            if (va < last && va + leaf.size > first) {
                ++num_mapped;
            }
        });
        EXPECT_EQ(num_mapped, usize{0});
    }

    KTEST(BootMappings, TheLowerHalfHoldsNoWritableTrampolineCode) {
        constexpr auto REAL_MODE_LIMIT = u64{1} << 20;
#ifdef CONFIG_CPU_HOTPLUG
        // One page of code and one of data, kept for a CPU that comes back.
        constexpr auto MAX_MAPPED = 2 * PAGE_SIZE;
#else
        constexpr auto MAX_MAPPED = usize{0};
#endif
        auto mapped = usize{0};
        auto num_outside = usize{0};
        auto num_writable_code = usize{0};
        visit_kernel_leaves([&](Leaf const &leaf) {
            if (canonical(leaf.va) != leaf.va) {
                return;
            }
            mapped += leaf.size;
            num_outside += static_cast<usize>(leaf.va + leaf.size > REAL_MODE_LIMIT);
            num_writable_code += static_cast<usize>(leaf.writable && leaf.executable);
        });
        EXPECT_TRUE(mapped <= MAX_MAPPED, "the lower half holds the trampoline and nothing else");
        EXPECT_EQ(num_outside, usize{0});
        EXPECT_EQ(num_writable_code, usize{0});
    }

    KTEST(BootMappings, TheHandoffIsReadThroughThePhysmap) {
        auto const &memory = boot::handoff().mem;
        ASSERT_TRUE(!memory.ranges.empty(), "the handoff has a memory map");
        ASSERT_TRUE(!memory.mappings.empty(), "the handoff has the kernel's mappings");
        ASSERT_TRUE(mm::PhysMap::is_valid_virt_addr(memory.ranges.data()),
                    "the memory map is named by its physmap address");
        ASSERT_TRUE(mm::PhysMap::is_valid_virt_addr(memory.mappings.data()),
                    "the mappings are named by their physmap address");

        auto covers_init = false;
        for (auto const &mapping: memory.mappings) {
            covers_init |= mapping.base == VirtAddr{reinterpret_cast<usize>(mm::KERNEL_INIT_START)};
        }
        EXPECT_TRUE(covers_init, "the entries can still be read, and are the kernel image's");
    }
} // namespace
} // namespace ours
