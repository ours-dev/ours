/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Counter.VmoShowsEveryCpuSlot: the counters stay where they are, in each
// CPU's unit, and one VMO over those pages shows a program every CPU's count. A
// count added to CPU c reads back through the VMO's frame at c * stride + slot
// offset, for every CPU, the VMO is cached (the kernel maps the same frames
// cached), and it has nothing in it but counters: its stride is whole pages.
// What a handle to it may do is userboot's to say, and is checked from user space.
#include <ours/arch/aspace_layout.hpp>
#include <ours/counters.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vmm.hpp>
#include <ours/object/vma_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/vma.hpp>

#include <atomic>
#include <string_view>

#include <cstring>

#include <counter_export/counter_export.hpp>
#include <gktl/counter.hpp>
#include <ktest/ktest.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    GKTL_COUNTER(PROBE, "ktest.counter_vmo.probe");

    KTEST(Counter, VmoShowsEveryCpuSlot) {
        auto const stride = gktl::Counter::storage_bytes();
        EXPECT_TRUE(stride != 0 && stride % PAGE_SIZE == 0,
                    "a CPU's counters fill whole pages, so no other per-CPU word shares one");

        auto made = counter_export::make_counts();
        ASSERT_TRUE(made.is_ok(), "the counter VMO is made");
        auto vmo = made.unwrap();
        EXPECT_TRUE(vmo->cache_policy() == mm::CachePolicy::Cached,
                    "the VMO is cached, as the kernel maps these frames");
        EXPECT_EQ(vmo->size(), Cpu::num_possible_cpus() * stride);

        for (auto cpu = CpuNum(0); cpu < Cpu::num_possible_cpus(); ++cpu) {
            auto const count = isize(1000) + isize(cpu);
            PROBE.add(cpu, count);

            auto at = PhysAddr{};
            ASSERT_OK(
                vmo->lookup_contiguous(usize(cpu) * stride + PROBE.offset(), sizeof(isize), &at),
                "the counter's slot is in the VMO");
            auto *const word = mm::PhysMap::phys_to_virt<isize>(at);
            ASSERT_TRUE(word != nullptr, "the frame is in the physmap");
            EXPECT_EQ(std::atomic_ref{*word}.load(std::memory_order_relaxed), count);

            auto start = PhysAddr{};
            ASSERT_OK(vmo->lookup_contiguous(usize(cpu) * stride, sizeof(isize), &start),
                      "the CPU's first counter is in the VMO");
            EXPECT_TRUE(start == mm::virt_to_phys(gktl::Counter::storage_base(cpu)),
                        "a CPU's part of the VMO is the start of its own unit");
        }
    }

    KTEST(Counter, VmoMapsReadOnlyCachedOnTheUnitsFrames) {
        auto made = counter_export::make_counts();
        ASSERT_TRUE(made.is_ok(), "the counter VMO is made");
        // The dispatcher a program's handle would have, from the VmObject alone.
        object::KernelHandle<object::VmoDispatcher> counters;
        auto rights = Rights::None;
        ASSERT_OK(object::VmoDispatcher::create(made.unwrap(), counters, rights),
                  "the VMO is wrapped");

        ustl::Arc<mm::VmAspace> aspace;
        ASSERT_OK(mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                       mm::VmasKind::User, mm::VmasFlags::None, "counter.test",
                                       &aspace),
                  "an address space is made");
        object::KernelHandle<object::VmaDispatcher> region;
        auto region_rights = Rights::None;
        ASSERT_OK(object::VmaDispatcher::create(aspace->root_vma(), region, region_rights),
                  "a region is made");

        auto const stride = gktl::Counter::storage_bytes();
        auto const mapping = region.dispatcher()->map(
            VmOptions::PermRead | VmOptions::CanMapRead, 0, *counters.dispatcher(), 0,
            Cpu::num_possible_cpus() * stride, "counter.test");
        ASSERT_TRUE(mapping.is_ok(), "the whole VMO maps read-only");

        for (auto cpu = CpuNum(0); cpu < Cpu::num_possible_cpus(); ++cpu) {
            for (auto offset = usize{0}; offset < stride; offset += PAGE_SIZE) {
                auto pa = PhysAddr{};
                auto flags = mm::MmuFlags{};
                auto const at = mapping->base() + (usize(cpu) * stride + offset);
                ASSERT_TRUE(aspace->arch_aspace().query(at, &pa, &flags) == Status::Ok,
                            "every page of the VMO is mapped");
                EXPECT_TRUE(pa == mm::virt_to_phys(gktl::Counter::storage_base(cpu) + offset),
                            "the page is the CPU's own counter page");
                EXPECT_TRUE(!!(flags & mm::MmuFlags::Readable) && !!(flags & mm::MmuFlags::User),
                            "a program can read it");
                EXPECT_TRUE(!(flags & mm::MmuFlags::Writable), "and cannot write it");
                EXPECT_TRUE(!(flags & mm::MmuFlags::Discache), "and it is cached");
            }
        }

        EXPECT_TRUE(aspace->destroy() == Status::Ok, "the address space is destroyed");
    }

    KTEST(Counter, NamesVmoDescribesTheCounts) {
        auto made = counter_export::make_names();
        ASSERT_TRUE(made.is_ok(), "the descriptor VMO is made");
        auto names = made.unwrap();

        CounterTable table;
        ASSERT_OK(names->read(&table, 0, sizeof(table)), "the header is read");
        EXPECT_EQ(table.magic, COUNTER_TABLE_MAGIC);
        EXPECT_EQ(table.version, COUNTER_TABLE_VERSION);
        EXPECT_EQ(table.cpu_count, u32(Cpu::num_possible_cpus()));
        EXPECT_EQ(table.stride_bytes, u32(gktl::Counter::storage_bytes()));
        EXPECT_EQ(table.counter_count, u32(gktl::Counter::count()));
        EXPECT_EQ(table.descriptors_offset, u32(sizeof(CounterTable)));

        // Every descriptor is the kernel's own, in the kernel's order: the order is what ties a
        // name to the slot at index * 8 in a CPU's part of the counter VMO.
        auto probe = u32(table.counter_count);
        auto const kernel_side = gktl::Counter::descriptors();
        for (auto index = u32(0); index < table.counter_count; ++index) {
            CounterDescriptor descriptor;
            ASSERT_OK(names->read(&descriptor,
                                  table.descriptors_offset + index * sizeof(descriptor),
                                  sizeof(descriptor)),
                      "a descriptor is read");
            EXPECT_TRUE(std::memcmp(descriptor.name, kernel_side[index].name,
                                    sizeof(descriptor.name)) == 0 &&
                            std::to_underlying(descriptor.type) ==
                                std::to_underlying(kernel_side[index].type),
                        "the descriptor is the kernel's, at the same index");
            if (std::string_view{descriptor.name} == "ktest.counter_vmo.probe") {
                probe = index;
            }
        }
        ASSERT_TRUE(probe < table.counter_count, "the probe counter is among the descriptors");
        EXPECT_EQ(usize(probe) * sizeof(isize), PROBE.offset());
    }
} // namespace
} // namespace ours
