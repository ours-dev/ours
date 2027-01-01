/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The kernel heap: `new` and kmalloc answer from the physmap at every size they serve, without a
// sleeping lock; vmalloc, asked for by name, gives buffers that end at an unmapped page.
#include <ours/arch/aspace_layout.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/node_table.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/task/auto_preempt_disabler.hpp>

#include <algorithm>
#include <array>
#include <span>
#include <string_view>
#include <utility>

#include <cstring>

#include <arch/auto_interrupt_disabler.hpp>
#include <gktl/counter.hpp>
#include <heap/kmalloc.hpp>
#include <heap/new.hpp>
#include <heap/vmalloc.hpp>
#include <ktest/ktest.hpp>
#include <ktl/vec.hpp>

namespace ours {
namespace {
    /// The largest block the page allocator hands out.
    constexpr auto LARGEST = usize{PAGE_SIZE} << MAX_FRAME_ORDER;

    [[nodiscard]]
    auto counter(std::string_view const name) -> gktl::Counter {
        auto const all = gktl::Counter::descriptors();
        auto const found = std::ranges::find_if(
            all, [name](auto const &each) { return std::string_view{each.name} == name; });
        ASSERT(found != all.end(), "no such counter");
        return gktl::Counter{&*found};
    }

    [[nodiscard]]
    auto address_of(void const *const pointer) -> usize {
        return reinterpret_cast<usize>(pointer);
    }

    /// Whether |pointer| is the physmap's view of memory the page allocator gave out.
    [[nodiscard]]
    auto is_physmap(void const *const pointer) -> bool {
        auto const phys = mm::PhysMap::virt_to_phys(pointer);
        return phys != PhysAddr{0} &&
               mm::PhysMap::phys_to_virt(phys) == VirtAddr{address_of(pointer)};
    }

    KTEST(Heap, APlainAllocationIsServedByTheCpuCache) {
        constexpr auto SIZE = usize{256};

        // Interrupts off, so that the objects warmed here are this CPU's and stay its.
        arch::AutoInterruptDisabler const irq;
        auto *const warm = heap::kmalloc(SIZE, mm::ALLOC_KERNEL);
        ASSERT_NE(warm, nullptr);
        auto *const second = heap::kmalloc(SIZE, mm::ALLOC_KERNEL);
        heap::kfree(second);

        auto const taken = counter("mem.object_cache.allocate.fast_path");
        auto const before = taken.get();
        auto *const object = heap::kmalloc(SIZE, mm::ALLOC_KERNEL);
        auto const by_kmalloc = taken.get() - before;
        heap::kfree(object);

        auto *const made = new (mm::ALLOC_KERNEL) std::array<u8, SIZE>;
        auto const by_new = taken.get() - before - by_kmalloc;
        delete made;
        heap::kfree(warm);

        EXPECT_EQ(by_kmalloc, isize(1));
        EXPECT_EQ(by_new, isize(1));
    }

    KTEST(Heap, AnAtomicAllocationAboveAPageTakesNoSleepingLock) {
        constexpr auto SIZE = usize{8192};

        u8 *buffer = nullptr;
        {
            arch::AutoInterruptDisabler const irq;
            task::AutoPreemptDisabler const preempt;
            buffer = new (mm::ALLOC_ATOMIC) u8[SIZE];
        }
        ASSERT_NE(buffer, nullptr);
        EXPECT_TRUE(is_physmap(buffer));
        std::memset(buffer, 0x5A, SIZE);
        EXPECT_EQ(buffer[SIZE - 1], u8{0x5A});

        // And back again the same way.
        arch::AutoInterruptDisabler const irq;
        task::AutoPreemptDisabler const preempt;
        delete[] buffer;
    }

    template <usize Alignment>
    struct alignas(Alignment) Aligned {
        u8 bytes[Alignment];
    };

    template <typename T>
    [[nodiscard]]
    auto objects_are_aligned() -> bool {
        // More than one, since the first object of a slab is aligned to its page whatever is asked.
        std::array<T *, 4> objects{};
        auto good = true;
        for (auto *&object: objects) {
            object = new (mm::ALLOC_KERNEL) T;
            good = good && object != nullptr && address_of(object) % alignof(T) == 0;
        }
        for (auto *const object: objects) {
            delete object;
        }
        auto *const array = new (mm::ALLOC_KERNEL) T[3];
        good = good && array != nullptr && address_of(array) % alignof(T) == 0;
        delete[] array;
        return good;
    }

    KTEST(Heap, AnOverAlignedTypeGetsItsAlignment) {
        EXPECT_TRUE(objects_are_aligned<Aligned<16>>());
        EXPECT_TRUE(objects_are_aligned<Aligned<128>>());
        EXPECT_TRUE(objects_are_aligned<Aligned<1024>>());
        EXPECT_TRUE(objects_are_aligned<Aligned<4096>>());
        EXPECT_TRUE(objects_are_aligned<Aligned<16384>>());

        // Smaller than its alignment: the size alone would name a class that is not aligned enough.
        struct alignas(512) Small {
            u8 byte;
        };
        EXPECT_TRUE(objects_are_aligned<Small>());
    }

    KTEST(Heap, ABlockAboveAPageIsOneOfThePageAllocatorsAndGoesBackWhole) {
        for (auto const size: {usize{4097}, usize{3 * PAGE_SIZE}, usize{1} << 20}) {
            auto *const block = static_cast<u8 *>(heap::kmalloc(size, mm::ALLOC_KERNEL));
            ASSERT_NE(block, nullptr);
            EXPECT_TRUE(is_physmap(block));
            auto *const frame = mm::virt_to_folio(block);
            EXPECT_TRUE(frame->is_head());
            EXPECT_GE(frame->phys_size(), size);
            EXPECT_LT(frame->phys_size(), 2 * size);
            // The last byte leads back to the head, which is how kfree() finds the size.
            EXPECT_EQ(mm::virt_to_folio(block + size - 1), frame);
            block[0] = 1;
            block[size - 1] = 2;
            heap::kfree(block);
            EXPECT_FALSE(frame->is_role(mm::page::Role::Slab));
        }
    }

    KTEST(Heap, MoreThanTheLargestBlockIsRefused) {
        EXPECT_EQ(heap::kmalloc(LARGEST + 1, mm::ALLOC_KERNEL), nullptr);
        auto *const impossible = new (mm::ALLOC_KERNEL) u8[2 * LARGEST];
        EXPECT_EQ(impossible, nullptr);
    }

    KTEST(Heap, ZeroedMeansZeroedForAUsedObjectToo) {
        for (auto const size: {usize{24}, usize{256}, usize{4096}, usize{8192}}) {
            arch::AutoInterruptDisabler const irq;
            auto *const used = static_cast<u8 *>(heap::kmalloc(size, mm::ALLOC_KERNEL));
            ASSERT_NE(used, nullptr);
            std::memset(used, 0xAA, size);
            heap::kfree(used);
            auto *const zeroed =
                static_cast<u8 *>(heap::kmalloc(size, mm::ALLOC_ATOMIC | mm::Gaf::Zero));
            ASSERT_NE(zeroed, nullptr);
            auto const bytes = std::span{zeroed, size};
            EXPECT_TRUE(std::ranges::all_of(bytes, [](u8 const byte) { return byte == 0; }));
            heap::kfree(zeroed);
        }
    }

    // The object cache's slow path, by where it finds the object. One CPU throughout, so that the
    // slab filled here is the one the next allocation looks at.
    KTEST(Heap, TheSlowPathSaysWhereItFoundAnObject) {
        // A quarter of a page, so that a slab holds few enough to walk to its end.
        constexpr auto SIZE = usize{PAGE_SIZE / 4};
        ustl::Arc<mm::MemCache> cache;
        ASSERT_EQ(
            mm::MemCache::create("ktest:refills", SIZE, 0, mm::MemCache::Options::None, &cache),
            Status::Ok);
        auto const made = counter("mem.object_cache.allocate.new_slab");
        auto const partial = counter("mem.object_cache.allocate.partial_slab");

        // More than two slabs hold, so that nothing below grows it.
        ktl::Vec<void *> objects;
        ASSERT_FALSE(objects.try_reserve(128).is_err());

        arch::AutoInterruptDisabler const irq;
        auto const made_before = made.get();
        auto *const first = cache->allocate(mm::ALLOC_ATOMIC);
        ASSERT_NE(first, nullptr);
        EXPECT_EQ(made.get() - made_before, isize(1));

        // The rest of the slab, then one more, which has to come from another new one.
        auto *const host = mm::virt_to_folio(first);
        while (true) {
            auto *const object = cache->allocate(mm::ALLOC_ATOMIC);
            ASSERT_NE(object, nullptr);
            ASSERT_FALSE(objects.try_push_back(object).is_err());
            if (mm::virt_to_folio(object) != host) {
                break;
            }
        }
        EXPECT_EQ(made.get() - made_before, isize(2));

        // The first slab is full and no CPU's. One object back makes it partly used, and it is
        // taken once the second has nothing left.
        cache->free(first);
        auto const partial_before = partial.get();
        auto *again = static_cast<void *>(nullptr);
        while (again != first) {
            again = cache->allocate(mm::ALLOC_ATOMIC);
            ASSERT_NE(again, nullptr);
            ASSERT_FALSE(objects.try_push_back(again).is_err());
        }
        EXPECT_EQ(partial.get() - partial_before, isize(1));
        EXPECT_EQ(made.get() - made_before, isize(2));
        for (auto *const object: objects) {
            cache->free(object);
        }
    }

    /// Whether the kernel's page tables map |address|.
    [[nodiscard]]
    auto is_mapped(usize const address) -> bool {
        auto pa = PhysAddr{};
        auto flags = mm::MmuFlags{};
        return mm::VmAspace::kernel_aspace()->arch_aspace().query(VirtAddr{address}, &pa, &flags) ==
               Status::Ok;
    }

    KTEST(Heap, AVmallocBufferIsMappedWholeAndEndsAtAnUnmappedPage) {
        constexpr auto SIZE = 3 * PAGE_SIZE + 5;
        auto const buffer = heap::vmalloc(SIZE, mm::ALLOC_KERNEL | mm::Gaf::Zero);
        ASSERT_TRUE(buffer.is_some());

        auto const bytes = buffer->bytes();
        auto const base = address_of(bytes.data());
        ASSERT_EQ(bytes.size(), SIZE);
        EXPECT_EQ(base % PAGE_SIZE, usize{0});
        EXPECT_FALSE(is_physmap(bytes.data()));
        for (usize page = 0; page < 4; ++page) {
            EXPECT_TRUE(is_mapped(base + page * PAGE_SIZE));
        }
        EXPECT_FALSE(is_mapped(base + 4 * PAGE_SIZE));
        EXPECT_TRUE(
            std::ranges::all_of(bytes, [](auto const byte) { return byte == std::byte{}; }));
        std::ranges::fill(bytes, std::byte{0x5A});
        EXPECT_EQ(bytes[SIZE - 1], std::byte{0x5A});
    }

    KTEST(Heap, MoreThan256VmallocBuffersLiveAtOnce) {
        constexpr auto COUNT = usize{300};
        ktl::Vec<heap::VmBuffer> buffers;
        ASSERT_FALSE(buffers.try_reserve(COUNT).is_err());
        for (usize i = 0; i < COUNT; ++i) {
            auto buffer = heap::vmalloc(PAGE_SIZE, mm::ALLOC_KERNEL);
            ASSERT_TRUE(buffer.is_some());
            std::ranges::fill(buffer->bytes(), static_cast<std::byte>(i));
            ASSERT_FALSE(buffers.try_push_back(ustl::move(*buffer)).is_err());
        }

        // Each holds what was written to it, and each is followed by a page nothing maps.
        auto kept = usize{0};
        auto guarded = usize{0};
        for (usize i = 0; i < COUNT; ++i) {
            auto const bytes = buffers[i].bytes();
            kept += std::ranges::all_of(
                bytes, [i](auto const byte) { return byte == static_cast<std::byte>(i); });
            guarded += !is_mapped(address_of(bytes.data()) + PAGE_SIZE);
        }
        EXPECT_EQ(kept, COUNT);
        EXPECT_EQ(guarded, COUNT);
    }

    KTEST(Heap, AVmallocBufferGoesBackOnceWithItsLastOwner) {
        auto base = usize{0};
        {
            auto made = heap::vmalloc(PAGE_SIZE, mm::ALLOC_KERNEL);
            ASSERT_TRUE(made.is_some());
            base = address_of(made->bytes().data());

            auto owner = heap::VmBuffer{ustl::move(*made)};
            EXPECT_EQ(address_of(owner.bytes().data()), base);
            EXPECT_TRUE(made->bytes().empty());
            EXPECT_TRUE(is_mapped(base));

            // Assigned over, the first goes back and the second moves in.
            auto other = heap::vmalloc(PAGE_SIZE, mm::ALLOC_KERNEL);
            ASSERT_TRUE(other.is_some());
            auto const other_base = address_of(other->bytes().data());
            owner = ustl::move(*other);
            EXPECT_FALSE(is_mapped(base));
            EXPECT_TRUE(is_mapped(other_base));
            base = other_base;
        }
        EXPECT_FALSE(is_mapped(base));
    }

    KTEST(Heap, AVmallocThatCannotBeServedSaysSo) {
        EXPECT_TRUE(heap::vmalloc(0, mm::ALLOC_KERNEL).is_none());
        EXPECT_TRUE(heap::vmalloc(~usize{0}, mm::ALLOC_KERNEL).is_none());
        EXPECT_TRUE(heap::vmalloc(ARCH_VMALLOC_SIZE, mm::ALLOC_KERNEL).is_none());
    }

    KTEST_DEATH(Heap, WritingPastAVmallocBufferFaults) {
        auto const buffer = heap::vmalloc(PAGE_SIZE, mm::ALLOC_KERNEL);
        ASSERT(buffer.is_some(), "no memory for the buffer to run off");
        auto *const end = buffer->bytes().data() + buffer->bytes().size();
        *static_cast<std::byte volatile *>(end) = std::byte{1};
    }
} // namespace
} // namespace ours
