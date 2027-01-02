/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// CpuLocal.GrowsIntoVirtualWindowAndRollsBackOnOom: verifies that dynamic
// per-CPU allocations grow cleanly from an embedded chunk 0 into the reserved
// virtual window, isolate every CPU's copy, validate degenerate sizes, pin
// cleanly under IrqSave and IrqSaveAndPreemptDisable, and roll back partial
// chunk growth on frame OOM without wedging the slot.
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/ipi_service.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/priv/alloc_failure.hpp>
#include <ours/task/auto_preempt_disabler.hpp>

#include <array>

#include <cstdint>

#include <arch/x86/apic/id.hpp>
#include <cpu_topology/cpu_topology.hpp>
#include <ktest/ktest.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours {
namespace {
    struct Node: ustl::collections::intrusive::ListBaseHook<> {};

    /// Good only where it was constructed, since an empty list points at itself, and only for the
    /// CPU it was constructed for.
    struct PinnedToItsCpu {
        PinnedToItsCpu(CpuNum const cpu, u32 const seed) : self(this), cpu(cpu), seed(seed) {}
        USTL_NO_MOVEABLE_AND_COPYABLE(PinnedToItsCpu);

        PinnedToItsCpu *self;
        ustl::collections::intrusive::List<Node> nodes;
        CpuNum cpu;
        u32 seed;
    };

    template <typename T>
    concept IsReadAsARawVariable = requires(T &object) { mm::CpuLocal::access(object); };
    template <typename T>
    concept HasAVariableOfItsOwn = requires { typename mm::CpuLocal::Current<T>; };

    static_assert(IsReadAsARawVariable<u64> && HasAVariableOfItsOwn<u64 *>);
    static_assert(!IsReadAsARawVariable<PinnedToItsCpu> && !HasAVariableOfItsOwn<PinnedToItsCpu>,
                  "a type that bytes cannot copy is a CPU_LOCAL_OBJECT");

    constexpr auto SEED = u32{0x5eed};
    CPU_LOCAL_OBJECT(PinnedToItsCpu, PINNED_OBJECTS, cpu, SEED);

    KTEST(CpuLocal, AnObjectIsConstructedInPlaceForEveryPossibleCpu) {
        auto previous = static_cast<PinnedToItsCpu *>(nullptr);
        for (auto cpu = CpuNum{0}; cpu < Cpu::num_possible_cpus(); ++cpu) {
            auto &object = PINNED_OBJECTS.get(cpu);
            EXPECT_TRUE(object.self == &object, "it was not moved after its constructor ran");
            auto node = Node{};
            object.nodes.push_back(node);
            EXPECT_TRUE(&object.nodes.front().value() == &node, "its empty list is a list");
            object.nodes.pop_front();
            EXPECT_TRUE(&object != previous, "every CPU has its own");
            EXPECT_EQ(object.cpu, cpu);
            EXPECT_EQ(object.seed, SEED);
            previous = &object;
        }
    }

    KTEST(CpuLocal, ObjectReadReadsCallingCpusField) {
        struct Observed {
            std::array<CpuNum, MAX_CPU> cpus{};
            std::array<u32, MAX_CPU> seeds{};
        } observed{};

        IpiService::sync_exec(
            Cpu::online_mask(),
            [](void *const context) {
                auto &out = *static_cast<Observed *>(context);
                auto const id = Cpu::id();
                out.cpus[id] = PINNED_OBJECTS.read<&PinnedToItsCpu::cpu>();
                out.seeds[id] = PINNED_OBJECTS.read<&PinnedToItsCpu::seed>();
            },
            &observed);

        Cpu::online_mask().for_each([&observed](CpuNum const cpu) {
            EXPECT_EQ(observed.cpus[cpu], cpu, "read<Field>() reads the calling CPU's cpu field");
            EXPECT_EQ(observed.seeds[cpu], SEED,
                      "read<Field>() reads the calling CPU's seed field");
        });
    }

    KTEST(CpuLocal, OnlyThePossibleCpusHaveAUnit) {
        auto num_units = usize{0};
        mm::CpuLocal::for_each_unit([&num_units](CpuNum const cpu) {
            EXPECT_TRUE(Cpu::possible_mask().test(cpu), "a unit belongs to a possible CPU");
            ++num_units;
        });
        EXPECT_EQ(num_units, Cpu::num_possible_cpus());
    }

    KTEST(CpuTopology, EveryOnlineCpuIsTheOneItsNumberNames) {
        auto agreed = std::array<bool, MAX_CPU>{};
        IpiService::sync_exec(
            Cpu::online_mask(),
            [](void *const context) {
                auto const &topology = CpuTopology::of_machine();
                auto const id = arch::current_apic_id();
                auto const named = topology.cpu_for_arch_id(id);
                auto *const answers = static_cast<bool *>(context);
                answers[Cpu::id()] =
                    named.is_some() && *named == Cpu::id() && topology.arch_id_of(Cpu::id()) == id;
            },
            agreed.data());
        Cpu::online_mask().for_each([&agreed](CpuNum const cpu) {
            EXPECT_TRUE(agreed[cpu], "a CPU reads its own hardware id from CPUID");
        });
        EXPECT_EQ(CpuTopology::of_machine().count(), Cpu::num_possible_cpus());
    }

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
            // skip = 0 fails the DynChunk metadata page; skip = 1 fails unit 0; a skip of the
            // number of CPUs fails later, for a unit is one block of frames at the least: that
            // one goes through unmap_chunk() and gives the slot back.
            for (auto const skip: {usize{0}, usize{1}, Cpu::num_possible_cpus()}) {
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
        for (auto cpu = CpuNum{0}; cpu < Cpu::num_possible_cpus(); ++cpu) {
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

        for (auto cpu = CpuNum{0}; cpu < Cpu::num_possible_cpus(); ++cpu) {
            auto const *const ptr = &blocks.ref_mut(cpu);
            for (auto i = usize{0}; i < BLOCKS; ++i) {
                auto const expected = (u64{cpu} << 32) | u64{i + 1};
                EXPECT_EQ(ptr[i].tag, expected);
            }
        }

        // Verify Pinned with both single saver and ordered two-member pair.
        {
            mm::CpuLocal::Pinned pinned{blocks, IrqSave};
            auto const expected = (u64{pinned.cpu()} << 32) | u64{1};
            EXPECT_EQ(pinned->tag, expected);
        }
        {
            mm::CpuLocal::Pinned pinned{blocks, IrqSaveAndPreemptDisable};
            auto const expected = (u64{pinned.cpu()} << 32) | u64{1};
            EXPECT_EQ(pinned->tag, expected);
        }

        blocks.reset();
        EXPECT_FALSE(static_cast<bool>(blocks), "reset clears PerCpu handle");
    }
} // namespace
} // namespace ours
