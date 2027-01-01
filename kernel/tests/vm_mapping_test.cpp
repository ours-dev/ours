/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// VmMapping: what a mapping holds and what it puts into the page tables.
//
//   - The cache attribute is the object's: a change of protection and the fault
//     that widens an entry after it leave it as it was. A reservation has no
//     object, and its entry keeps the attribute it has.
//   - Unmapping part of a mapping gives its addresses back: a new mapping goes
//     there at once, the rest keeps its pages and its protection, and a change
//     of protection over the whole does not bring the unmapped pages back.
//
// Why an in-kernel test: no program can read a page table entry back or change
// a protection.
#include <ours/arch/aspace_layout.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/object/vma_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/platform/mmio.hpp>

#include <algorithm>

#include <ktest/ktest.hpp>
#include <ustl/mem/align.hpp>

namespace ours {
namespace {
    constexpr auto P = usize{PAGE_SIZE};
    constexpr auto READ = mm::MmuFlags::Readable | mm::MmuFlags::User;
    constexpr auto WRITE = READ | mm::MmuFlags::Writable;
    constexpr auto BASE = USER_ASPACE_BASE + 16_mb;

    struct Entry {
        bool present = false;
        PhysAddr pa{};
        mm::MmuFlags flags{};
    };

    /// An address space of the test's own, destroyed with it.
    class Space final {
      public:
        Space() {
            auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmmapping.test", &m_aspace);
            EXPECT_OK(status, "an address space is made");
        }

        Space(Space const &) = delete;
        auto operator=(Space const &) -> Space & = delete;

        ~Space() {
            EXPECT_OK(m_aspace->destroy(), "the address space is destroyed");
        }

        auto operator->() -> mm::VmAspace * {
            return m_aspace.as_ptr_mut();
        }

        auto entry(VirtAddr const va) -> Entry {
            Entry found;
            found.present =
                m_aspace->arch_aspace().query(va, &found.pa, &found.flags) == Status::Ok;
            return found;
        }

        auto map(VirtAddr const where, usize const pages, usize const first_page,
                 ustl::Arc<mm::VmObjectPaged> vmo) -> Status {
            auto const mapped = m_aspace->root_vma()->map_vmo(
                where, pages * P, first_page * P, READ, mm::VmaFlags::PermMask, ustl::move(vmo),
                mm::MapOptions::Resident, "vmmapping.test");
            return mapped.is_ok() ? Status::Ok : mapped.unwrap_err();
        }

      private:
        ustl::Arc<mm::VmAspace> m_aspace;
    };

    /// The first word of page |page| of an object made by make_marked().
    constexpr auto mark(u64 const tag, usize const page) -> u64 {
        return (tag << 32) | page;
    }

    auto make_marked(u64 const tag, usize const pages) -> ustl::Arc<mm::VmObjectPaged> {
        ustl::Arc<mm::VmObjectPaged> vmo;
        EXPECT_OK(mm::VmObjectPaged::create(mm::ALLOC_USER, pages * P, mm::VmoFlags::Lazy, &vmo),
                  "a VMO is made");
        for (usize page = 0; page < pages; ++page) {
            auto const word = mark(tag, page);
            EXPECT_OK(vmo->write(&word, page * P, sizeof(word)), "a page is marked");
        }
        return vmo;
    }

    /// The word the page table shows at |va|, or nothing when it has no entry.
    auto word_at(Space &space, VirtAddr const va) -> u64 {
        auto const entry = space.entry(va);
        return entry.present ? *mm::PhysMap::phys_to_virt<u64>(entry.pa) : 0;
    }

    /// The first page above all memory and every device the kernel drives.
    auto page_above_ram() -> PhysAddr {
        auto top = PhysAddr{0};
        for (auto const &range: platform::kernel_ram()) {
            top = std::max<PhysAddr>(top, range.base + range.size);
        }
        for (auto const &range: platform::kernel_mmio()) {
            top = std::max<PhysAddr>(top, range.base + range.size);
        }
        return ustl::round_up(top, PAGE_SIZE);
    }

    KTEST(VmMapping, AProtectedDeviceWindowStaysUncached) {
        Space space;
        object::KernelHandle<object::VmaDispatcher> region;
        object::KernelHandle<object::VmoDispatcher> window;
        auto rights = Rights::None;
        auto const phys = page_above_ram();
        ASSERT_OK(object::VmaDispatcher::create(space->root_vma(), region, rights), "a region");
        ASSERT_OK(object::VmoDispatcher::create_physical(phys, 2 * P, window, rights),
                  "a device window");

        constexpr auto OPTIONS = VmOptions::PermRead | VmOptions::PermWrite |
                                 VmOptions::CanMapRead | VmOptions::CanMapWrite;
        auto const mapped =
            region.dispatcher()->map(OPTIONS, 0, *window.dispatcher(), 0, 2 * P, "vmmapping.test");
        ASSERT_TRUE(mapped.is_ok(), "the window is mapped");
        auto const va = mapped->base();

        EXPECT_OK(space->root_vma()->protect(va, 2 * P, READ), "the window is made read-only");
        EXPECT_TRUE(!!(space.entry(va).flags & mm::MmuFlags::Discache), "a narrowed entry");
        EXPECT_OK(space->root_vma()->protect(va, 2 * P, WRITE), "and writable again");
        EXPECT_OK(space->soft_fault(va, mm::VmFault::Cause::Write), "a write fault widens it");

        auto const entry = space.entry(va);
        EXPECT_TRUE(entry.present && entry.pa == phys && !!(entry.flags & mm::MmuFlags::Writable),
                    "the widened entry is on its frame, writable");
        EXPECT_TRUE(!!(entry.flags & mm::MmuFlags::Discache), "the widened entry is uncached");
    }

    KTEST(VmMapping, AReservedEntryIsWidenedAsItWasCached) {
        Space space;
        auto const phys = page_above_ram();
        constexpr auto DEVICE = WRITE | mm::MmuFlags::Discache;
        ASSERT_OK(space->arch_aspace().map(BASE, phys, 1, DEVICE,
                                           mm::ArchMapOptions::ErrorIfExisting |
                                               mm::ArchMapOptions::UndoOnFailure,
                                           nullptr),
                  "an entry is there ahead of its mapping, as at boot");
        auto root = space->root_vma();
        ASSERT_OK(root->reserve(BASE, P, READ, "vmmapping.test reserved"), "its range is reserved");
        EXPECT_OK(root->protect(BASE, P, WRITE), "the reservation allows a write");
        EXPECT_OK(space->soft_fault(BASE, mm::VmFault::Cause::Write), "a write fault widens it");

        auto const entry = space.entry(BASE);
        EXPECT_TRUE(entry.present && entry.pa == phys && (entry.flags & DEVICE) == DEVICE,
                    "the entry is writable, on its frame and uncached");
    }

    KTEST(VmMapping, AnUnmappedEndCanBeMappedAgain) {
        Space space;
        auto const old_pages = make_marked(1, 4);
        auto const new_pages = make_marked(2, 1);
        ASSERT_OK(space.map(BASE, 4, 0, old_pages), "four pages are mapped");

        EXPECT_OK(space->root_vma()->unmap(BASE, P), "the first is unmapped");
        EXPECT_OK(space->root_vma()->unmap(BASE + 3 * P, P), "and the last");
        EXPECT_OK(space.map(BASE, 1, 0, new_pages), "a new page goes where the first was");
        EXPECT_OK(space.map(BASE + 3 * P, 1, 0, new_pages), "and where the last was");

        EXPECT_EQ(word_at(space, BASE), mark(2, 0), "the new first page");
        EXPECT_EQ(word_at(space, BASE + P), mark(1, 1), "the old second page");
        EXPECT_EQ(word_at(space, BASE + 2 * P), mark(1, 2), "the old third page");
        EXPECT_EQ(word_at(space, BASE + 3 * P), mark(2, 0), "the new last page");
    }

    KTEST(VmMapping, AHoleSplitsTheMapping) {
        Space space;
        auto old_pages = make_marked(1, 8);
        auto const new_pages = make_marked(2, 2);
        ASSERT_OK(space.map(BASE, 8, 0, old_pages), "eight pages are mapped");
        EXPECT_OK(space->root_vma()->protect(BASE + 6 * P, P, WRITE), "the seventh is writable");

        EXPECT_OK(space->root_vma()->unmap(BASE + 3 * P, 2 * P), "two in the middle are unmapped");
        ustl::Arc<mm::VmMapping> left;
        ustl::Arc<mm::VmMapping> right;
        EXPECT_EQ(space->find_mapping(BASE + 3 * P, &left), Status::NotFound, "nothing is there");
        ASSERT_OK(space->find_mapping(BASE, &left), "the part before the hole");
        ASSERT_OK(space->find_mapping(BASE + 7 * P, &right), "the part behind it");
        EXPECT_TRUE(left->base() == BASE && left->size() == 3 * P, "the first part's range");
        EXPECT_TRUE(right->base() == BASE + 5 * P && right->size() == 3 * P,
                    "the second part's range");
        EXPECT_EQ(space->soft_fault(BASE + 3 * P, mm::VmFault::Cause::Absent), Status::NotFound,
                  "a fault in the hole finds nothing");

        EXPECT_EQ(space->soft_fault(BASE + 5 * P, mm::VmFault::Cause::Write), Status::AccessDenied,
                  "the sixth page is read-only still");
        EXPECT_OK(space->soft_fault(BASE + 6 * P, mm::VmFault::Cause::Write),
                  "the seventh keeps its own protection");
        EXPECT_EQ(word_at(space, BASE + 7 * P), mark(1, 7), "the eighth shows its own page");

        // The object reaches both parts: pages that leave it leave the tables.
        EXPECT_OK(old_pages->decommit(0, 8 * P), "the pages are given back");
        EXPECT_TRUE(!space.entry(BASE).present && !space.entry(BASE + 7 * P).present,
                    "neither part has an entry for a page that is gone");

        EXPECT_OK(space.map(BASE + 3 * P, 2, 0, new_pages), "the hole takes a new mapping");
        EXPECT_EQ(word_at(space, BASE + 4 * P), mark(2, 1), "its second page");
        EXPECT_OK(space->root_vma()->unmap(BASE, 8 * P), "all three go at once");
        EXPECT_OK(space.map(BASE, 8, 0, old_pages), "and the whole range is free");
    }

    KTEST(VmMapping, ProtectDoesNotBringUnmappedPagesBack) {
        Space space;
        auto const pages = make_marked(1, 6);
        ASSERT_OK(space.map(BASE, 6, 0, pages), "six pages are mapped");
        EXPECT_OK(space->root_vma()->unmap(BASE, P), "the first is unmapped");
        EXPECT_OK(space->root_vma()->unmap(BASE + 2 * P, P), "the third");
        EXPECT_OK(space->root_vma()->unmap(BASE + 5 * P, P), "and the last");

        EXPECT_OK(space->root_vma()->protect(BASE, 6 * P, WRITE), "the whole range is writable");
        for (auto const page: {0, 2, 5}) {
            auto const va = BASE + page * P;
            EXPECT_EQ(space->soft_fault(va, mm::VmFault::Cause::Absent), Status::NotFound,
                      "an unmapped page stays away");
            EXPECT_FALSE(space.entry(va).present, "and has no entry");
        }
        for (auto const page: {1, 3, 4}) {
            EXPECT_OK(space->soft_fault(BASE + page * P, mm::VmFault::Cause::Write),
                      "a page that is left takes the new protection");
        }
    }
} // namespace
} // namespace ours
