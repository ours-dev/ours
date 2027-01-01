/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// VmaPhys.MapsEachPageToItsOwnFrame: a mapping of a physical object puts each
// page on its own frame, and a change of one page's protection leaves the frame
// and the protection of the others alone.
//
// Why an in-kernel test: no program can reach it. There is no vma_protect
// system call, and none that reads a page-table entry back.
//
// It builds an address space of its own and maps two contiguous frames as a
// physical object, first Lazy, which leaves the page tables empty and a fault
// refused, and then in full. It makes the second page read-only -- two
// protection regions -- and reads each page-table entry back.
//
// It also checks that the page table's OverwriteIfExisting reaches the CPU:
// a page read through its entry, so that this CPU caches the translation,
// then written over with another frame, reads the new frame next time.
#include <ours/arch/aspace_layout.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>

#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr u64 P = PAGE_SIZE;

    /// What the page table holds for |va|: its frame and permissions, or
    /// nothing.
    struct Entry {
        bool present = false;
        PhysAddr pa{};
        mm::MmuFlags flags{};
    };

    auto entry_at(mm::VmAspace &aspace, VirtAddr const va) -> Entry {
        Entry entry;
        entry.present = aspace.arch_aspace().query(va, &entry.pa, &entry.flags) == Status::Ok;
        return entry;
    }

    auto check_two_regions(mm::VmAspace &aspace) -> void {
        PhysAddr phys{};
        auto *const frames = mm::alloc_frames(mm::ALLOC_KERNEL, 1).value_or(nullptr);
        if (frames) {
            phys = mm::frame_to_phys(frames);
        }
        if (!frames) {
            EXPECT_TRUE(false, "two contiguous frames are allocated");
            return;
        }

        auto root = aspace.root_vma();
        constexpr auto RW = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto lazy = root->map_phys(phys, VirtAddr::Anywhere, 2 * P, RW, mm::CachePolicy::Cached,
                                   mm::MapOptions::Lazy, "vmaphys.test lazy");
        EXPECT_TRUE(lazy.is_ok(), "the two frames are mapped as a physical object, lazily");
        if (lazy) {
            auto const base = lazy.unwrap()->base();
            EXPECT_TRUE(!entry_at(aspace, base).present && !entry_at(aspace, base + P).present,
                        "a physical object mapped Lazy has nothing in the page tables");
            EXPECT_TRUE(aspace.soft_fault(base, mm::VmFault::Cause::Absent) ==
                                Status::NotSupported &&
                            !entry_at(aspace, base).present,
                        "a physical mapping cannot install a frame on demand");
            EXPECT_TRUE(root->unmap(base, 2 * P) == Status::Ok, "and it can be unmapped");
        }

        auto mapping = root->map_phys(phys, VirtAddr::Anywhere, 2 * P, RW, mm::CachePolicy::Cached,
                                      mm::MapOptions::Resident, "vmaphys.test");
        if (mapping.is_err()) {
            EXPECT_TRUE(false, "the two frames are mapped as a physical object");
            mm::free_frames(frames);
            return;
        }
        auto const base = mapping.unwrap()->base();
        constexpr auto RO = mm::MmuFlags::Readable | mm::MmuFlags::User;
        EXPECT_TRUE(root->protect(base + P, P, RO) == Status::Ok,
                    "its second page is made read-only: two protection regions");

        auto const first = entry_at(aspace, base);
        auto const second = entry_at(aspace, base + P);
        log::info("vmaphys.test:   frames at {:#x}; page 0 -> {:#x}, page 1 -> {:#x}", phys,
                  first.pa, second.pa);
        EXPECT_TRUE(first.present && first.pa == phys && !!(first.flags & mm::MmuFlags::Writable),
                    "the first region's page is on the first frame, writable");
        EXPECT_TRUE(second.present && second.pa == phys + P &&
                        !(second.flags & mm::MmuFlags::Writable),
                    "the second region's page is on the second frame, read-only");
        EXPECT_TRUE(root->protect(base + P, P, mm::MmuFlags{}) == Status::InvArgs &&
                        entry_at(aspace, base + P).flags == second.flags,
                    "protect rejects empty permissions and leaves the physical PTE unchanged");

        auto _ = root->unmap(base, 2 * P);
        mm::free_frames(frames);
    }

    /// Puts the calling thread on |next| and loads its page tables, and hands
    /// back what it was on before. Preemption is off across the two steps, as
    /// in usercopy.test's attach(): the scheduler loads the page tables of
    /// thread->aspace() on every switch, and the two must agree.
    auto attach(mm::VmAspace *const next) -> mm::VmAspace * {
        task::AutoPreemptDisabler no_preemption;
        auto *const thread = task::Thread::Current::get();
        auto *const previous = thread->aspace();
        thread->set_aspace(next);
        mm::VmAspace::switch_aspace(previous, next);
        return previous;
    }

    /// A page is read through its entry, so that this CPU caches the
    /// translation; written over with another frame (OverwriteIfExisting);
    /// and read again. Without the invalidation the overwrite owes, the
    /// second read would still reach the first frame. Preemption is off from
    /// the first read to the second, so that both are made on the CPU that
    /// cached it. The reads are the capturing copies, which may run so.
    auto check_overwrite(mm::VmAspace &aspace) -> void {
        constexpr u64 FIRST = 0x0f1e'2d3c'4b5a'6978;
        constexpr u64 SECOND = 0x8796'a5b4'c3d2'e1f0;
        constexpr auto RW = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;

        PhysAddr first_pa{};
        PhysAddr second_pa{};
        auto *const first = mm::alloc_frames(mm::ALLOC_KERNEL).value_or(nullptr);
        auto *const second = mm::alloc_frames(mm::ALLOC_KERNEL).value_or(nullptr);
        if (first) {
            first_pa = mm::frame_to_phys(first);
        }
        if (second) {
            second_pa = mm::frame_to_phys(second);
        }
        if (!first || !second) {
            EXPECT_TRUE(false, "two frames are allocated for the overwrite");
            if (first) {
                mm::free_frames(first);
            }
            if (second) {
                mm::free_frames(second);
            }
            return;
        }
        *reinterpret_cast<u64 *>(mm::PhysMap::phys_to_virt(first_pa)) = FIRST;
        *reinterpret_cast<u64 *>(mm::PhysMap::phys_to_virt(second_pa)) = SECOND;

        auto root = aspace.root_vma();
        auto mapping = root->map_phys(first_pa, VirtAddr::Anywhere, P, RW, mm::CachePolicy::Cached,
                                      mm::MapOptions::Resident, "vmaphys.test overwrite");
        if (mapping.is_err()) {
            EXPECT_TRUE(false, "the first frame is mapped, populated");
            mm::free_frames(first);
            mm::free_frames(second);
            return;
        }
        auto const va = mapping.unwrap()->base();
        auto &arch_aspace = aspace.arch_aspace();

        auto *const previous = attach(&aspace);
        u64 before = 0;
        u64 after = 0;
        auto read_first = Status::InternalError;
        auto overwritten = Status::InternalError;
        auto read_second = Status::InternalError;
        {
            task::AutoPreemptDisabler stay_on_this_cpu;
            read_first =
                user_copy::copy_from_user_capture_faults(&before, va, sizeof(before)).status;
            overwritten = arch_aspace.map(va, second_pa, 1, RW,
                                          mm::ArchMapOptions::OverwriteIfExisting |
                                              mm::ArchMapOptions::UndoOnFailure,
                                          nullptr);
            read_second =
                user_copy::copy_from_user_capture_faults(&after, va, sizeof(after)).status;
        }
        // After the reads: a failed map with Undo invalidates as well, and
        // would hide a missing invalidation if it came between them.
        auto const refused = arch_aspace.map(
            va, first_pa, 1, RW,
            mm::ArchMapOptions::ErrorIfExisting | mm::ArchMapOptions::UndoOnFailure, nullptr);
        auto const still = entry_at(aspace, va);
        attach(previous);

        log::info("vmaphys.test:   overwrite: read {:#x}, then {:#x}", before, after);
        EXPECT_TRUE(read_first == Status::Ok && overwritten == Status::Ok &&
                        read_second == Status::Ok && before == FIRST && after == SECOND,
                    "a page written over with another frame reads the new frame on the CPU that "
                    "had cached the old one");
        EXPECT_TRUE(refused == Status::AlreadyExists && still.present && still.pa == second_pa,
                    "ErrorIfExisting over the page is AlreadyExists, and leaves it as it was");

        auto _ = root->unmap(va, P);
        mm::free_frames(first);
        mm::free_frames(second);
    }

    KTEST(VmaPhys, MapsEachPageToItsOwnFrame) {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmaphys.test", &aspace);
            status != Status::Ok) {
            FAIL("vmaphys.test: could not create an address space: {}", to_string(status));
        }

        check_two_regions(*aspace);
        check_overwrite(*aspace);
        EXPECT_TRUE(aspace->destroy() == Status::Ok, "the address space is destroyed");
    }
} // namespace
} // namespace ours
