/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// VmoSnapshot.WhatANodeUnderAnotherSees: check what a VmCowPages that hangs
// under another one sees, by building small trees by hand and asking their
// cursors for pages.
//
// What it covers, and only that:
//
//   - a read of a node with a parent answers with the nearest ancestor's page,
//     on loan and read-only, and allocates nothing in the node;
//   - what an ancestor does not have, and what lies past a node's limit,
//     reads as the shared zero page -- which is checked to be all zeros, so
//     this is also the one test of ZERO_PAGE;
//   - the parent offset and the limit compose down a chain of nodes, each
//     with its own;
//   - a hidden node hands its pages out read-only and refuses a writer;
//   - every node of a tree answers the same lock, and a node that has lost its
//     handle to its parent still has it;
//   - a node with no relatives still answers a read of a hole as it always
//     did, with a page of its own;
//   - a zero marker reads as the zero page, hides an ancestor's page, gives
//     way to a zeroed page on a write, and survives a clone and a merge.
//   - a change to a range of a node's pages reaches every mapping of every
//     object over it, a slice's included, each at its own offset: Write taken
//     away, or the pages unmapped.
//   - take_pages() from a clone makes what it sees through the hidden node
//     its own first, leaves it reading zero, and leaves its sibling alone.
//
// What it cannot cover yet: a node's own page winning over its ancestors'
// (a node with a parent has no way to get a page of its own until a write
// copies one), a write, a clone, a destruction that merges. Each of those is a
// later step of .agents/tasks/vmo-snapshot-child and adds its checks here.
//
// Why an in-kernel test: these are kernel objects that no host test can build.
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/memmap.hpp>
#include <ours/mm/page_request.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/priv/alloc_failure.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_cow_pages.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vm_page_splice_list.hpp>
#include <ours/mm/vmm.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/vma.hpp>

#include <array>
#include <atomic>

#include <cstring>

#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <ktl/result.hpp>
#include <logz4/log.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    using mm::VmCowPages;
    using mm::VmPage;
    using Node = ustl::Arc<VmCowPages>;
    using Found = VmCowPages::Cursor::PageLookup;

    // The analysis cannot tie `node->lock()` to the `m_lock` that lookup_cursor_locked()
    // requires: it sees two expressions through two calls of Arc::operator->().
    // The lock is taken on the line above and held to the end of the function.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto lookup(Node &node, bool const will_write, usize const page_index) -> ktl::Result<Found> {
        Guard guard{node->lock(), node->lock_order()};
        auto cursor = node->lookup_cursor_locked(page_index * PAGE_SIZE, PAGE_SIZE);
        mm::MultiPageRequest request;
        return cursor.require_page(will_write, 1, &request);
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto nr_pages(Node &node) -> usize {
        Guard guard{node->lock(), node->lock_order()};
        return node->nr_pages_locked();
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto is_dead(Node &node) -> bool {
        Guard guard{node->lock(), node->lock_order()};
        return node->life_cycle_locked() == VmCowPages::LifeCycle::Dead;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto nr_children(Node &node) -> usize {
        Guard guard{node->lock(), node->lock_order()};
        return node->nr_children_locked();
    }

    // The clone helpers hold the tree's lock through `tree`, any node in it, and
    // look at another node of the same tree through a plain pointer: the
    // analysis cannot tell that the two are under one mutex.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto parent_of(Node &node) -> VmCowPages const * {
        Guard guard{node->lock(), node->lock_order()};
        return node->parent_locked();
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto parent_of_node(Node &tree, VmCowPages const *const node) -> VmCowPages const * {
        auto *const held = const_cast<VmCowPages *>(node);
        Guard guard{held->lock(), held->lock_order()};
        return node->parent_locked();
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto pages_in(Node &tree, VmCowPages const *const node) -> usize {
        auto *const held = const_cast<VmCowPages *>(node);
        Guard guard{held->lock(), held->lock_order()};
        return node->nr_pages_locked();
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto children_in(Node &tree, VmCowPages const *const node) -> usize {
        auto *const held = const_cast<VmCowPages *>(node);
        Guard guard{held->lock(), held->lock_order()};
        return node->nr_children_locked();
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto clone_raw(Node &source, u64 const offset, usize const size, Node &out) -> Status {
        Guard guard{source->lock(), source->lock_order()};
        return source->create_clone_locked(offset, size, ~u64{0}, &out);
    }

    auto clone_of(Node &source, usize const offset_pages, usize const pages, Node &out) -> Status {
        return clone_raw(source, offset_pages * PAGE_SIZE, pages * PAGE_SIZE, out);
    }

    auto bytes_of(VmPage *const page) -> u8 * {
        return mm::PhysMap::phys_to_virt<u8>(mm::frame_to_phys(page));
    }

    /// Writes |marker| over a whole page of |node| through the cursor, the way
    /// a write would, and answers the page.
    auto fill(Node &node, usize const page_index, u8 const marker) -> VmPage * {
        auto found = lookup(node, true, page_index);
        if (!found) {
            return nullptr;
        }
        std::memset(bytes_of(found->page), marker, PAGE_SIZE);
        return found->page;
    }

    auto holds_only(VmPage *const page, u8 const marker) -> bool {
        auto const *const bytes = bytes_of(page);
        for (usize i = 0; i < PAGE_SIZE; ++i) {
            if (bytes[i] != marker) {
                return false;
            }
        }
        return true;
    }

    /// The page |node| answers a read of |page_index| with, read-only and on
    /// loan from |lender|; and nothing was allocated for it in |node|.
    auto reads_lenders_page(Node &node, usize const page_index, VmPage *const lender) -> bool {
        auto const before = nr_pages(node);
        auto found = lookup(node, false, page_index);
        return found && found->page == lender && !found->writable && nr_pages(node) == before;
    }

    auto reads_zero_page(Node &node, usize const page_index) -> bool {
        auto const before = nr_pages(node);
        auto found = lookup(node, false, page_index);
        return found && found->page == mm::get_zero_page() && !found->writable &&
               nr_pages(node) == before;
    }

    auto make(Node &out, usize const pages) -> bool {
        return VmCowPages::create(mm::ALLOC_USER, pages * PAGE_SIZE, &out) == Status::Ok;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto add_marker(Node &node, usize const page_index) -> Status {
        Guard guard{node->lock(), node->lock_order()};
        return node->add_zero_marker_locked(page_index);
    }

    /// A write of |page_index| of |node| answers a page of the node's own,
    /// writable and all zeros, and the node holds one page more than before.
    auto writes_zeroed_page(Node &node, usize const page_index) -> bool {
        auto const before = nr_pages(node);
        auto found = lookup(node, true, page_index);
        return found && found->writable && found->page != mm::get_zero_page() &&
               holds_only(found->page, 0) && nr_pages(node) == before + 1;
    }

    auto make_child(Node const &parent, usize const parent_page, usize const limit_pages,
                    usize const pages, bool const hidden, Node &out) -> bool {
        auto flags = VmCowPages::Flags::None;
        if (hidden) {
            flags = VmCowPages::Flags::Hidden;
        }
        return VmCowPages::create_child(parent, parent_page * PAGE_SIZE, limit_pages * PAGE_SIZE,
                                        pages * PAGE_SIZE, flags, &out) == Status::Ok;
    }

    /// No Lazy: every page committed when the object is made. A Populate mapping
    /// maps the pages an object has and leaves the rest to fault, so an object
    /// made for one to have entries to look at is made this way.
    constexpr auto COMMITTED = mm::VmoFlags{};

    // Whether the page at |va| is mapped, and with what.
    auto pte_flags(ustl::Arc<mm::VmAspace> &aspace, VirtAddr const va)
        -> ustl::Option<mm::MmuFlags> {
        PhysAddr pa{};
        mm::MmuFlags flags{};
        if (aspace->arch_aspace().query(va, &pa, &flags) != Status::Ok) {
            return ustl::NONE;
        }
        return ustl::some(flags);
    }

    auto is_writable(ustl::Arc<mm::VmAspace> &aspace, VirtAddr const va) -> bool {
        auto const flags = pte_flags(aspace, va);
        return flags.is_some() && !!(*flags & mm::MmuFlags::Writable);
    }

    auto is_executable(ustl::Arc<mm::VmAspace> &aspace, VirtAddr const va) -> bool {
        auto const flags = pte_flags(aspace, va);
        return flags.is_some() && !!(*flags & mm::MmuFlags::Executable);
    }

    auto is_readable(ustl::Arc<mm::VmAspace> &aspace, VirtAddr const va) -> bool {
        auto const flags = pte_flags(aspace, va);
        return flags.is_some() && !!(*flags & mm::MmuFlags::Readable);
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto remove_write(ustl::Arc<mm::VmObjectPaged> &vmo, usize const offset, usize const len)
        -> void {
        Guard guard{vmo->lock(), vmo->lock_order()};
        vmo->range_change_locked(offset, len, mm::RangeOp::RemoveWrite);
    }

    // Removing Write from the page tables of the mappings of an object, from the
    // object's side: which pages it reaches, what it leaves, and what it does
    // not touch.
    auto check_remove_write() -> void {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmosnapshot.test", &aspace);
            status != Status::Ok) {
            FAIL("allocate an address space for the remove-write checks");
        }
        auto root = aspace->root_vma();
        constexpr auto PERMS = mm::VmaFlags::PermMask;
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        constexpr auto RW_AT = USER_ASPACE_BASE + 16_mb;
        constexpr auto RO_AT = RW_AT + 8 * PAGE_SIZE;
        constexpr auto LAZY_AT = RO_AT + 8 * PAGE_SIZE;

        ustl::Arc<mm::VmObjectPaged> vmo;
        ustl::Arc<mm::VmObjectPaged> ro_vmo;
        ustl::Arc<mm::VmObjectPaged> lazy_vmo;
        auto const made = mm::VmObjectPaged::create(mm::ALLOC_USER, 3 * PAGE_SIZE, COMMITTED,
                                                    &vmo) == Status::Ok &&
                          mm::VmObjectPaged::create(mm::ALLOC_USER, 2 * PAGE_SIZE, COMMITTED,
                                                    &ro_vmo) == Status::Ok &&
                          mm::VmObjectPaged::create(mm::ALLOC_USER, 2 * PAGE_SIZE,
                                                    mm::VmoFlags::Lazy, &lazy_vmo) == Status::Ok;
        EXPECT_TRUE(made, "three VMOs for the remove-write checks are made");
        if (!made) {
            return;
        }

        // Committed, so the page tables hold entries to change.
        auto writable = root->map_vmo(RW_AT, 3 * PAGE_SIZE, 0, rw, PERMS, vmo,
                                      mm::MapOptions::Resident, "remove-write rw");
        auto read_only = root->map_vmo(RO_AT, 2 * PAGE_SIZE, 0, ro, PERMS, ro_vmo,
                                       mm::MapOptions::Resident, "remove-write ro");
        // Mapped, not committed: no entries yet.
        auto lazy = root->map_vmo(LAZY_AT, 2 * PAGE_SIZE, 0, rw, PERMS, lazy_vmo,
                                  mm::MapOptions::Lazy, "remove-write lazy");
        EXPECT_TRUE(writable.is_ok() && read_only.is_ok() && lazy.is_ok(), "the mappings are made");
        if (!(writable.is_ok() && read_only.is_ok() && lazy.is_ok())) {
            return;
        }
        EXPECT_TRUE(is_writable(aspace, RW_AT) && is_writable(aspace, RW_AT + PAGE_SIZE) &&
                        is_writable(aspace, RW_AT + 2 * PAGE_SIZE) && !is_writable(aspace, RO_AT) &&
                        is_readable(aspace, RO_AT),
                    "the committed mappings have entries: writable in the writable one, not in the "
                    "other");

        // One page of three. What is left is exactly what the entry had, less
        // Write: nothing else changes, and above all nothing is added, which is
        // what makes this different from protect().
        auto const before = pte_flags(aspace, RW_AT + PAGE_SIZE);
        remove_write(vmo, PAGE_SIZE, PAGE_SIZE);
        EXPECT_TRUE(is_writable(aspace, RW_AT) && !is_writable(aspace, RW_AT + PAGE_SIZE) &&
                        is_readable(aspace, RW_AT + PAGE_SIZE) &&
                        is_writable(aspace, RW_AT + 2 * PAGE_SIZE),
                    "removing Write from one page takes it from that page only, and leaves it "
                    "readable");
        auto const after = pte_flags(aspace, RW_AT + PAGE_SIZE);
        EXPECT_TRUE(before.is_some() && after.is_some() &&
                        *after == (*before & ~mm::MmuFlags::Writable),
                    "and leaves the entry exactly as it was, less Write");

        // Idempotent, and a range that names nothing the mapping shows changes nothing.
        // Doing it again is a restriction of an entry that already lacks what is taken,
        // which must leave it as it is, not set it to what is kept.
        remove_write(vmo, PAGE_SIZE, PAGE_SIZE);
        remove_write(vmo, 3 * PAGE_SIZE, 4 * PAGE_SIZE);
        auto const again = pte_flags(aspace, RW_AT + PAGE_SIZE);
        EXPECT_TRUE(is_writable(aspace, RW_AT) && is_writable(aspace, RW_AT + 2 * PAGE_SIZE) &&
                        again.is_some() && *again == *after,
                    "doing it again, or for a range past the object, changes nothing at all");

        // The other objects' mappings are not touched by this one's.
        remove_write(ro_vmo, 0, 2 * PAGE_SIZE);
        EXPECT_TRUE(is_writable(aspace, RW_AT) && !is_writable(aspace, RO_AT) &&
                        is_readable(aspace, RO_AT),
                    "a read-only mapping keeps what it has, and another object's is not reached");

        // A mapping with no entries yet: nothing to change, and nothing goes wrong.
        remove_write(lazy_vmo, 0, 2 * PAGE_SIZE);
        EXPECT_TRUE(!pte_flags(aspace, LAZY_AT).is_some(),
                    "a mapping with no entries is left with none");

        // The whole object, with a length that reaches the end of the address space.
        remove_write(vmo, 0, ~usize{0});
        EXPECT_TRUE(
            !is_writable(aspace, RW_AT) && !is_writable(aspace, RW_AT + PAGE_SIZE) &&
                !is_writable(aspace, RW_AT + 2 * PAGE_SIZE) && is_readable(aspace, RW_AT) &&
                is_readable(aspace, RW_AT + 2 * PAGE_SIZE),
            "the whole object, with a length that does not fit, takes Write from every page");

        // Two mappings of one object that show different parts of it: the whole,
        // and two pages from its page 1. A range is in the object's bytes, so it
        // lands on each mapping at that mapping's own offset.
        ustl::Arc<mm::VmObjectPaged> shared_vmo;
        constexpr auto FULL_AT = LAZY_AT + 8 * PAGE_SIZE;
        constexpr auto WIN_AT = FULL_AT + 8 * PAGE_SIZE;
        auto const shared_made = mm::VmObjectPaged::create(mm::ALLOC_USER, 3 * PAGE_SIZE, COMMITTED,
                                                           &shared_vmo) == Status::Ok;
        EXPECT_TRUE(shared_made, "an object to map twice is made");
        if (shared_made) {
            auto full = root->map_vmo(FULL_AT, 3 * PAGE_SIZE, 0, rw, PERMS, shared_vmo,
                                      mm::MapOptions::Resident, "remove-write full");
            auto window = root->map_vmo(WIN_AT, 2 * PAGE_SIZE, PAGE_SIZE, rw, PERMS, shared_vmo,
                                        mm::MapOptions::Resident, "remove-write window");
            EXPECT_TRUE(full.is_ok() && window.is_ok(), "the whole and the window are mapped");
            if (full.is_ok() && window.is_ok()) {
                remove_write(shared_vmo, 2 * PAGE_SIZE, PAGE_SIZE);
                EXPECT_TRUE(
                    is_writable(aspace, FULL_AT) && is_writable(aspace, FULL_AT + PAGE_SIZE) &&
                        !is_writable(aspace, FULL_AT + 2 * PAGE_SIZE) &&
                        is_writable(aspace, WIN_AT) && !is_writable(aspace, WIN_AT + PAGE_SIZE),
                    "the object's page 2 loses Write in both mappings, at the address each "
                    "shows it at");
            }
        }

        EXPECT_TRUE(aspace->destroy() == Status::Ok, "the address space is destroyed");
    }

    // Puts the calling thread on |next| and loads its page tables, as usercopy.test
    // does, so that soft_fault() resolves a fault against the test's address
    // space. Preemption is off across the two steps: the scheduler loads the
    // page tables from the thread's address space on every switch.
    auto attach(mm::VmAspace *const next) -> mm::VmAspace * {
        task::AutoPreemptDisabler no_preemption;
        auto *const thread = task::Thread::Current::get();
        auto *const previous = thread->aspace();
        thread->set_aspace(next);
        mm::VmAspace::switch_aspace(previous, next);
        return previous;
    }

    auto entry_pa(ustl::Arc<mm::VmAspace> &aspace, VirtAddr const va) -> PhysAddr {
        PhysAddr pa{};
        mm::MmuFlags flags{};
        if (aspace->arch_aspace().query(va, &pa, &flags) != Status::Ok) {
            return PhysAddr{0};
        }
        return pa;
    }

    // Protection only narrows the page table entries, and a permission a mapping
    // is given is added by the first access that needs it, in the fault path:
    // which is what keeps a page that was made read-only for a reason from being
    // made writable by anyone asking for the permissions the mapping has.
    auto check_narrowing_protect() -> void {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmosnapshot.test protect", &aspace);
            status != Status::Ok) {
            FAIL("allocate an address space for the protect checks");
        }
        auto *const previous = attach(aspace.as_ptr_mut());

        auto root = aspace->root_vma();
        constexpr auto PERMS = mm::VmaFlags::PermMask;
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        constexpr auto AT = USER_ASPACE_BASE + 16_mb;
        constexpr auto WRITE = mm::VmFault::Cause::Write;

        ustl::Arc<mm::VmObjectPaged> vmo;
        auto const made =
            mm::VmObjectPaged::create(mm::ALLOC_USER, 2 * PAGE_SIZE, COMMITTED, &vmo) == Status::Ok;
        EXPECT_TRUE(made, "an object for the protect checks is made");
        if (made) {
            static constexpr u8 PATTERN[4] = {0xde, 0xad, 0xbe, 0xef};
            auto mapped = root->map_vmo(AT, 2 * PAGE_SIZE, 0, rw, PERMS, vmo,
                                        mm::MapOptions::Resident, "protect checks");
            EXPECT_TRUE(mapped.is_ok() && vmo->write(PATTERN, 0, sizeof(PATTERN)) == Status::Ok,
                        "it is mapped writable and holds a pattern");
            if (mapped.is_ok()) {
                auto mapping = mapped.unwrap();
                auto const pa0 = entry_pa(aspace, AT);

                // A page made read-only for a reason stays read-only through a protect()
                // that asks for what the mapping already allows.
                remove_write(vmo, 0, PAGE_SIZE);
                EXPECT_TRUE(mapping->protect(AT, 2 * PAGE_SIZE, rw) == Status::Ok,
                            "protect() to the permissions the mapping has is accepted");
                EXPECT_TRUE(!is_writable(aspace, AT) && is_writable(aspace, AT + PAGE_SIZE),
                            "and does not give Write back to the page that lost it");

                // The permission is added by the access that needs it: same frame, same bytes.
                EXPECT_TRUE(task::Thread::Current::soft_fault(AT, WRITE) == Status::Ok,
                            "a write to the read-only page is resolved by the fault path");
                u8 back[4] = {};
                EXPECT_TRUE(is_writable(aspace, AT) && entry_pa(aspace, AT) == pa0 &&
                                vmo->read(back, 0, sizeof(back)) == Status::Ok &&
                                std::memcmp(back, PATTERN, sizeof(back)) == 0,
                            "which leaves it writable, on the same frame, with the bytes it had");

                // Narrowing takes effect at once, on every entry.
                EXPECT_TRUE(mapping->protect(AT, 2 * PAGE_SIZE, ro) == Status::Ok,
                            "protect() to read-only is accepted");
                EXPECT_TRUE(!is_writable(aspace, AT) && !is_writable(aspace, AT + PAGE_SIZE) &&
                                is_readable(aspace, AT) && is_readable(aspace, AT + PAGE_SIZE),
                            "and takes Write from every entry at once");
                EXPECT_TRUE(
                    task::Thread::Current::soft_fault(AT + PAGE_SIZE, WRITE) != Status::Ok &&
                        !is_writable(aspace, AT + PAGE_SIZE),
                    "a write to a mapping that no longer allows it is refused, and the entry "
                    "stays");

                // Widening again does not touch the entries; the write does.
                EXPECT_TRUE(mapping->protect(AT, 2 * PAGE_SIZE, rw) == Status::Ok &&
                                !is_writable(aspace, AT + PAGE_SIZE),
                            "protect() back to read-write leaves the entries read-only");
                EXPECT_TRUE(task::Thread::Current::soft_fault(AT + PAGE_SIZE, WRITE) ==
                                    Status::Ok &&
                                is_writable(aspace, AT + PAGE_SIZE) && !is_writable(aspace, AT),
                            "and the first write to a page adds Write to that page only");
            }
        }

        // Execute is added the same way: an instruction fetch from a page whose entry
        // lost it is what puts it back, after the mapping has been given it again.
        ustl::Arc<mm::VmObjectPaged> code;
        constexpr auto CODE_AT = AT + 8 * PAGE_SIZE;
        auto const rx = mm::MmuFlags::Readable | mm::MmuFlags::Executable | mm::MmuFlags::User;
        auto const code_made =
            mm::VmObjectPaged::create(mm::ALLOC_USER, PAGE_SIZE, COMMITTED, &code) == Status::Ok;
        if (code_made) {
            auto code_mapped = root->map_vmo(CODE_AT, PAGE_SIZE, 0, rx, PERMS, code,
                                             mm::MapOptions::Resident, "code");
            EXPECT_TRUE(code_mapped.is_ok() && is_executable(aspace, CODE_AT),
                        "an executable mapping has an executable entry");
            if (code_mapped.is_ok()) {
                auto code_mapping = code_mapped.unwrap();
                EXPECT_TRUE(code_mapping->protect(CODE_AT, PAGE_SIZE, ro) == Status::Ok &&
                                !is_executable(aspace, CODE_AT) &&
                                code_mapping->protect(CODE_AT, PAGE_SIZE, rx) == Status::Ok &&
                                !is_executable(aspace, CODE_AT),
                            "protect() to read-only takes Execute from the entry and back to "
                            "executable does not give it back");
                EXPECT_TRUE(task::Thread::Current::soft_fault(
                                CODE_AT, mm::VmFault::Cause::Instruction) == Status::Ok &&
                                is_executable(aspace, CODE_AT) && !is_writable(aspace, CODE_AT),
                            "an instruction fetch adds Execute to the entry, and no Write");
            }
        }

        attach(previous);
        EXPECT_TRUE(aspace->destroy() == Status::Ok,
                    "the address space of the protect checks is destroyed");
    }

    /// A fault taken on another thread, in |aspace|: what soft_fault() answered.
    struct Fault {
        VirtAddr va;
        mm::VmFault::Cause cause;
        Status status = Status::InternalError;
    };

    auto fault_routine(void *const arg) -> i32 {
        auto &fault = *static_cast<Fault *>(arg);
        fault.status = task::Thread::Current::soft_fault(fault.va, fault.cause);
        return 0;
    }

    /// Waits until |thread| parks, for a few seconds at most: false then.
    auto parks(task::Thread *const thread) -> bool {
        auto const give_up = time::SteadyClock::now() + Seconds(5);
        while (!(thread->state() & task::Thread::State::Parked)) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = task::Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }
        return true;
    }

    // A fault that finds its entry present reads the entry before it takes the
    // object's lock, and widening it maps a frame again. The frame can leave the
    // object in between, under that lock, as take_pages() will take pages out of
    // a mapped VMO. Here the test holds the lock while another thread's
    // instruction fetch waits for it with the entry it read, and unmaps the
    // entry meanwhile, as take_pages() does first: the fetch must not map the
    // frame it read back.
    auto check_widen_reads_entry_again() -> void {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmosnapshot.test widen", &aspace);
            status != Status::Ok) {
            FAIL("allocate an address space for the widen check");
        }
        auto *const previous = attach(aspace.as_ptr_mut());

        constexpr auto CODE_AT = USER_ASPACE_BASE + 32_mb;
        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        auto const rx = mm::MmuFlags::Readable | mm::MmuFlags::Executable | mm::MmuFlags::User;
        ustl::Arc<mm::VmObjectPaged> code;
        auto const made =
            mm::VmObjectPaged::create(mm::ALLOC_USER, PAGE_SIZE, COMMITTED, &code) == Status::Ok;
        auto mapped = aspace->root_vma()->map_vmo(CODE_AT, PAGE_SIZE, 0, rx, mm::VmaFlags::PermMask,
                                                  code, mm::MapOptions::Resident, "widen check");
        // Execute off the entry, and the mapping allowing it again: a fetch
        // widens the entry.
        auto const ready = made && mapped.is_ok() &&
                           mapped.unwrap()->protect(CODE_AT, PAGE_SIZE, ro) == Status::Ok &&
                           mapped.unwrap()->protect(CODE_AT, PAGE_SIZE, rx) == Status::Ok &&
                           pte_flags(aspace, CODE_AT).is_some() && !is_executable(aspace, CODE_AT);
        EXPECT_TRUE(ready, "a mapped page whose entry lacks the Execute its mapping allows");
        if (ready) {
            Fault fault{.va = CODE_AT, .cause = mm::VmFault::Cause::Instruction};
            auto parked = false;
            auto unmapped = false;
            task::Thread *thread = task::Thread::spawn("vmosnapshot-widen", fault_routine, &fault,
                                                       task::DEFAULT_PRIORITY);
            if (thread != nullptr) {
                thread->set_aspace(aspace.as_ptr_mut());
                Guard guard{code->lock(), code->lock_order()};
                auto _ = thread->resume();
                // The only lock it can wait for is this one, past its look at
                // the entry: nothing else holds the address space's.
                parked = parks(thread);
                unmapped = aspace->arch_aspace().unmap(CODE_AT, 1, mm::UnmapOptions::None,
                                                       nullptr) == Status::Ok;
            }
            if (thread != nullptr) {
                i32 retcode = 0;
                auto _ = thread->join(&retcode, time::Deadline::infinite());
            }
            EXPECT_TRUE(parked && unmapped,
                        "a fetch waits for the object's lock with the entry it read, which is "
                        "unmapped meanwhile");
            EXPECT_TRUE(fault.status == Status::Ok && !pte_flags(aspace, CODE_AT).is_some(),
                        "the fetch leaves the entry unmapped instead of mapping its frame back");
            EXPECT_TRUE(task::Thread::Current::soft_fault(
                            CODE_AT, mm::VmFault::Cause::Instruction) == Status::Ok &&
                            is_executable(aspace, CODE_AT),
                        "and the fetch retried maps the object's page, executable");
        }

        attach(previous);
        EXPECT_TRUE(aspace->destroy() == Status::Ok,
                    "the address space of the widen check is destroyed");
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto operate_cow_range(ustl::Arc<mm::VmCowPages> const &cow, usize const offset,
                           usize const len, mm::RangeOp const op) -> void {
        Guard guard{const_cast<ustl::Arc<mm::VmCowPages> &>(cow)->lock(), cow->lock_order()};
        const_cast<ustl::Arc<mm::VmCowPages> &>(cow)->range_change_locked(offset, len, op);
    }

    // Objects over the same pages: a slice shares its parent's pages and has its own
    // mappings, and an operation on the pages reaches all of them.
    auto check_shared_views() -> void {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmosnapshot.test views", &aspace);
            status != Status::Ok) {
            FAIL("allocate an address space for the shared view checks");
        }
        auto root = aspace->root_vma();
        constexpr auto PERMS = mm::VmaFlags::PermMask;
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        constexpr auto WHOLE_AT = USER_ASPACE_BASE + 16_mb;
        constexpr auto SLICE_AT = WHOLE_AT + 8 * PAGE_SIZE;
        constexpr auto FIRST_AT = SLICE_AT + 8 * PAGE_SIZE;

        ustl::Arc<mm::VmObjectPaged> whole;
        ustl::Arc<mm::VmObjectPaged> slice;
        ustl::Arc<mm::VmObjectPaged> gone;
        auto const made = mm::VmObjectPaged::create(mm::ALLOC_USER, 3 * PAGE_SIZE, COMMITTED,
                                                    &whole) == Status::Ok &&
                          whole->create_slice(PAGE_SIZE, 2 * PAGE_SIZE, &slice) == Status::Ok &&
                          slice->create_slice(0, PAGE_SIZE, &gone) == Status::Ok;
        EXPECT_TRUE(made, "an object, a slice and a nested slice are made");
        if (!made) {
            return;
        }
        auto const cow = whole->cow_pages();
        EXPECT_TRUE(slice->cow_pages() == cow && gone->cow_pages() == cow,
                    "nested slices share the original COW node");
        gone = nullptr;

        auto whole_map = root->map_vmo(WHOLE_AT, 3 * PAGE_SIZE, 0, rw, PERMS, whole,
                                       mm::MapOptions::Resident, "whole view");
        auto slice_map = root->map_vmo(SLICE_AT, 2 * PAGE_SIZE, 0, rw, PERMS, slice,
                                       mm::MapOptions::Resident, "last two pages");
        // A slice of the first page, mapped too: it is over the pages but shows none the
        // first operation is about.
        ustl::Arc<mm::VmObjectPaged> first;
        auto const first_made = whole->create_slice(0, PAGE_SIZE, &first) == Status::Ok;
        EXPECT_TRUE(first_made, "a slice of the first page is made");
        if (!first_made) {
            return;
        }
        auto first_map = root->map_vmo(FIRST_AT, PAGE_SIZE, 0, rw, PERMS, first,
                                       mm::MapOptions::Resident, "first page");
        EXPECT_TRUE(whole_map.is_ok() && slice_map.is_ok() && first_map.is_ok(),
                    "the object and both slices are mapped");
        if (!(whole_map.is_ok() && slice_map.is_ok() && first_map.is_ok())) {
            return;
        }

        // The pages' second page: the object's page 1, the slice's page 0.
        operate_cow_range(cow, PAGE_SIZE, PAGE_SIZE, mm::RangeOp::RemoveWrite);
        EXPECT_TRUE(is_writable(aspace, WHOLE_AT) && !is_writable(aspace, WHOLE_AT + PAGE_SIZE) &&
                        is_writable(aspace, WHOLE_AT + 2 * PAGE_SIZE) &&
                        !is_writable(aspace, SLICE_AT) && is_writable(aspace, SLICE_AT + PAGE_SIZE),
                    "an operation on the pages takes Write from the page in the object's mapping "
                    "and in the slice's, each at its own offset, and from no other");
        EXPECT_TRUE(is_writable(aspace, FIRST_AT),
                    "and not from a slice that does not show that page");

        operate_cow_range(cow, 0, ~usize{0}, mm::RangeOp::RemoveWrite);
        EXPECT_TRUE(
            !is_writable(aspace, WHOLE_AT) && !is_writable(aspace, WHOLE_AT + 2 * PAGE_SIZE) &&
                !is_writable(aspace, SLICE_AT + PAGE_SIZE) && !is_writable(aspace, FIRST_AT),
            "the whole range takes it from every mapping of every object over the pages");

        // The same walk unmapping, what take_pages() does to the pages it takes:
        // the pages' third page, the object's page 2 and the slice's page 1.
        auto const present = [&aspace](VirtAddr const va) {
            return pte_flags(aspace, va).is_some();
        };
        operate_cow_range(cow, 2 * PAGE_SIZE, PAGE_SIZE, mm::RangeOp::Unmap);
        EXPECT_TRUE(!present(WHOLE_AT + 2 * PAGE_SIZE) && !present(SLICE_AT + PAGE_SIZE) &&
                        present(WHOLE_AT) && present(WHOLE_AT + PAGE_SIZE) && present(SLICE_AT) &&
                        present(FIRST_AT),
                    "an unmap of the pages takes the page out of the object's mapping and the "
                    "slice's, each at its own offset, and nothing else");
        EXPECT_TRUE(aspace->soft_fault(WHOLE_AT + 2 * PAGE_SIZE, mm::VmFault::Cause::Absent) ==
                            Status::Ok &&
                        present(WHOLE_AT + 2 * PAGE_SIZE),
                    "the mapping still allows the page: a read maps it again");
        operate_cow_range(cow, 0, ~usize{0}, mm::RangeOp::Unmap);
        EXPECT_TRUE(!present(WHOLE_AT) && !present(WHOLE_AT + PAGE_SIZE) &&
                        !present(WHOLE_AT + 2 * PAGE_SIZE) && !present(SLICE_AT) &&
                        !present(FIRST_AT),
                    "the whole range unmaps every mapping of every object over the pages");

        auto const removed_whole = root->unmap(WHOLE_AT, 3 * PAGE_SIZE);
        EXPECT_TRUE(removed_whole == Status::Ok, "the original view is unmapped");
        if (removed_whole == Status::Ok) {
            whole = nullptr;

            // The first slice takes over the list, but its window starts at
            // page 1. It must still notify the other slice about page 0.
            auto const refaulted =
                aspace->soft_fault(SLICE_AT, mm::VmFault::Cause::Absent) == Status::Ok &&
                aspace->soft_fault(FIRST_AT, mm::VmFault::Cause::Absent) == Status::Ok &&
                present(SLICE_AT) && present(FIRST_AT);
            operate_cow_range(cow, 0, PAGE_SIZE, mm::RangeOp::Unmap);
            EXPECT_TRUE(refaulted && present(SLICE_AT) && !present(FIRST_AT),
                        "the successor forwards notifications outside its own window");

            auto const removed_slice = root->unmap(SLICE_AT, 2 * PAGE_SIZE);
            EXPECT_TRUE(removed_slice == Status::Ok, "the successor is unmapped");
            if (removed_slice == Status::Ok) {
                slice = nullptr;
                auto const refaulted_first =
                    aspace->soft_fault(FIRST_AT, mm::VmFault::Cause::Absent) == Status::Ok &&
                    present(FIRST_AT);
                operate_cow_range(cow, 0, PAGE_SIZE, mm::RangeOp::Unmap);
                EXPECT_TRUE(refaulted_first && !present(FIRST_AT),
                            "the last view receives notifications after a second handoff");
            }
        }

        EXPECT_TRUE(aspace->destroy() == Status::Ok,
                    "the address space of the shared view checks is destroyed");
    }

    auto holds_bytes(Node &node, u8 const (&bytes)[4]) -> bool {
        auto found = lookup(node, false, 0);
        return found && std::memcmp(mm::PhysMap::phys_to_virt<u8>(mm::frame_to_phys(found->page)),
                                    bytes, sizeof(bytes)) == 0;
    }

    // The clone of the pages of a mapped object, end to end: Write comes off the
    // object's mappings when the pages become shared, and the first write through
    // the mapping gets a page of its own, while the clone keeps the old one.
    auto check_clone_of_mapped_object() -> void {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmosnapshot.test clone", &aspace);
            status != Status::Ok) {
            FAIL("allocate an address space for the clone checks");
        }
        auto *const previous = attach(aspace.as_ptr_mut());

        auto root = aspace->root_vma();
        constexpr auto PERMS = mm::VmaFlags::PermMask;
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        constexpr auto AT = USER_ASPACE_BASE + 16_mb;

        ustl::Arc<mm::VmObjectPaged> vmo;
        auto const made =
            mm::VmObjectPaged::create(mm::ALLOC_USER, 3 * PAGE_SIZE, COMMITTED, &vmo) == Status::Ok;
        EXPECT_TRUE(made, "an object to clone is made");
        if (made) {
            static constexpr u8 BEFORE[4] = {0x11, 0x22, 0x33, 0x44};
            static constexpr u8 AFTER[4] = {0xaa, 0xbb, 0xcc, 0xdd};
            auto mapped = root->map_vmo(AT, 3 * PAGE_SIZE, 0, rw, PERMS, vmo,
                                        mm::MapOptions::Resident, "clone checks");
            EXPECT_TRUE(mapped.is_ok() && vmo->write(BEFORE, 0, sizeof(BEFORE)) == Status::Ok,
                        "it is mapped writable and holds a pattern");
            if (mapped.is_ok()) {
                auto const old_pa = entry_pa(aspace, AT);
                Node pages = vmo->cow_pages();
                Node clone;
                EXPECT_TRUE(clone_of(pages, 0, 3, clone) == Status::Ok,
                            "the pages of the object are cloned");
                EXPECT_TRUE(
                    !is_writable(aspace, AT) && !is_writable(aspace, AT + PAGE_SIZE) &&
                        !is_writable(aspace, AT + 2 * PAGE_SIZE) && is_readable(aspace, AT) &&
                        entry_pa(aspace, AT) == old_pa,
                    "Write is off every entry of the object's mapping, on the frames it had");

                // The mapping still allows the write; the fault path resolves it with a page
                // of the object's own.
                EXPECT_TRUE(task::Thread::Current::soft_fault(AT, mm::VmFault::Cause::Write) ==
                                Status::Ok,
                            "a write through the mapping is resolved");
                EXPECT_TRUE(
                    is_writable(aspace, AT) && entry_pa(aspace, AT) != old_pa &&
                        !is_writable(aspace, AT + PAGE_SIZE),
                    "the entry is writable on a frame of its own, and the other pages are not");
                u8 seen[4] = {};
                EXPECT_TRUE(vmo->read(seen, 0, sizeof(seen)) == Status::Ok &&
                                std::memcmp(seen, BEFORE, sizeof(seen)) == 0,
                            "the object's page holds the bytes it had, copied");

                // Writes to the object's page do not reach the clone's.
                EXPECT_TRUE(vmo->write(AFTER, 0, sizeof(AFTER)) == Status::Ok,
                            "the object writes its page");
                auto const mine = lookup(pages, false, 0);
                auto const theirs = lookup(clone, false, 0);
                EXPECT_TRUE(mine && theirs && mine->page != theirs->page && mine->writable &&
                                !theirs->writable && holds_bytes(pages, AFTER) &&
                                holds_bytes(clone, BEFORE),
                            "and the clone still sees the bytes from before the clone, in the page "
                            "the object gave up");
            }
        }

        attach(previous);
        EXPECT_TRUE(aspace->destroy() == Status::Ok,
                    "the address space of the clone checks is destroyed");
    }

    // Four bytes at the start of a page of an object, as a number: what the
    // clone checks write and read.
    auto peek(ustl::Arc<mm::VmObjectPaged> &vmo, usize const page_index) -> u32 {
        u32 word = 0xffff'ffff;
        if (vmo->read(&word, page_index * PAGE_SIZE, sizeof(word)) != Status::Ok) {
            return 0xdead'0001;
        }
        return word;
    }

    auto poke(ustl::Arc<mm::VmObjectPaged> &vmo, usize const page_index, u32 const word) -> bool {
        return vmo->write(&word, page_index * PAGE_SIZE, sizeof(word)) == Status::Ok;
    }

    auto check_slice_bounds() -> void {
        constexpr auto TAIL = PAGE_SIZE - sizeof(u64);
        constexpr u64 OLD = 0x1122'3344'5566'7788;
        ustl::Arc<mm::VmObjectPaged> parent;
        ustl::Arc<mm::VmObjectPaged> slice;
        auto const made = mm::VmObjectPaged::create(mm::ALLOC_USER, 2 * PAGE_SIZE,
                                                    mm::VmoFlags::Lazy, &parent) == Status::Ok &&
                          parent->store_u64(TAIL, OLD) == Status::Ok &&
                          parent->create_slice(0, PAGE_SIZE, &slice) == Status::Ok;
        EXPECT_TRUE(made, "a one-page view sits over a larger VMO");
        if (!made) {
            return;
        }
        std::array<u64, 2> buffer{1, 2};
        u64 tail = 0;
        EXPECT_TRUE(slice->write(buffer.data(), TAIL, sizeof(buffer)) == Status::OutOfRange &&
                        slice->read(buffer.data(), TAIL, sizeof(buffer)) == Status::OutOfRange &&
                        buffer[0] == 1 && buffer[1] == 2 &&
                        parent->read(&tail, TAIL, sizeof(tail)) == Status::Ok && tail == OLD,
                    "a copy beyond the slice leaves both the buffer and the backing intact");
        EXPECT_TRUE(slice->commit_range(0, 2 * PAGE_SIZE) == Status::OutOfRange &&
                        parent->committed_pages(PAGE_SIZE, PAGE_SIZE) == 0 &&
                        slice->committed_pages(PAGE_SIZE, PAGE_SIZE) == 0,
                    "commit and committed-page queries stay inside the slice");
        PhysAddr pa{};
        EXPECT_TRUE(slice->lookup_contiguous(1, PAGE_SIZE, &pa) == Status::InvArgs &&
                        slice->lookup_contiguous(0, 2 * PAGE_SIZE, &pa) == Status::OutOfRange &&
                        parent->lookup_contiguous(0, 2 * PAGE_SIZE, &pa) == Status::BadState,
                    "physical lookup distinguishes alignment, bounds and missing backing");
        EXPECT_TRUE(slice->unpin_range(0, 0) == Status::InvArgs &&
                        slice->unpin_range(PAGE_SIZE, PAGE_SIZE) == Status::OutOfRange &&
                        slice->store_u64(TAIL + 1, OLD) == Status::InvArgs,
                    "invalid unpin and atomic store requests are rejected");
    }

#if MM_TEST_ALLOC_FAILURE
    auto check_merge_allocation_failure() -> void {
        using mm::test::AllocationFailure;
        using mm::test::AllocationSite;
        enum class Slot { Page, Marker };
        for (auto const slot: {Slot::Page, Slot::Marker}) {
            Node survivor;
            Node retiring;
            if (!make(survivor, 1)) {
                FAIL("allocate a node for merge failure");
            }
            VmPage *original = nullptr;
            auto const prepared = slot == Slot::Marker
                                      ? add_marker(survivor, 0) == Status::Ok
                                      : (original = fill(survivor, 0, 0x75)) != nullptr;
            if (!prepared || clone_of(survivor, 0, 1, retiring) != Status::Ok) {
                FAIL("make both leaves share a populated hidden node");
            }
            auto const *const parent = parent_of(survivor);
            bool triggered;
            {
                AllocationFailure failure(AllocationSite::Collection);
                retiring.reset();
                triggered = failure.triggered();
            }
            auto const preserved = slot == Slot::Marker ? reads_zero_page(survivor, 0)
                                                        : reads_lenders_page(survivor, 0, original);
            EXPECT_TRUE(triggered && parent && parent_of(survivor) == parent && preserved,
                        "a failed merge keeps the original slot visible through the hidden node");
            auto writable = lookup(survivor, true, 0);
            EXPECT_TRUE(writable && writable->writable &&
                            holds_only(writable->page, slot == Slot::Marker ? 0 : 0x75),
                        "a survivor of a failed merge can materialize a writable page");
        }
    }

    auto check_eager_creation_failure() -> void {
        using mm::test::AllocationFailure;
        using mm::test::AllocationSite;
        ustl::Arc<mm::VmObjectPaged> vmo;
        bool failed;
        {
            // The second page fails after the first has been committed.
            AllocationFailure failure(AllocationSite::Frame, 1);
            auto const status = mm::VmObjectPaged::create(mm::ALLOC_USER, 2 * PAGE_SIZE,
                                                          mm::VmoFlags::Pinned, &vmo);
            failed = status == Status::OutOfMem && failure.triggered();
        }
        EXPECT_TRUE(failed && !vmo, "partial eager commit publishes no VMO");
        EXPECT_TRUE(mm::VmObjectPaged::create(mm::ALLOC_USER, 2 * PAGE_SIZE, mm::VmoFlags::Pinned,
                                              &vmo) == Status::Ok &&
                        vmo->committed_pages(0, 2 * PAGE_SIZE) == 2,
                    "eager creation succeeds after allocation recovers");
    }

    auto check_clone_allocation_failures() -> void {
        using mm::test::AllocationFailure;
        using mm::test::AllocationSite;
        constexpr u32 ORIGINAL = 0xA0B0'C0D0;
        ustl::Arc<mm::VmObjectPaged> source;
        auto const made = mm::VmObjectPaged::create(mm::ALLOC_USER, PAGE_SIZE, mm::VmoFlags::Lazy,
                                                    &source) == Status::Ok &&
                          poke(source, 0, ORIGINAL);
        EXPECT_TRUE(made, "a populated VMO for allocation failure during clone");
        if (!made) {
            return;
        }
        Node pages = source->cow_pages();
        for (usize skip = 0; skip < 3; ++skip) {
            ustl::Arc<mm::VmObjectPaged> clone;
            bool failed = false;
            {
                AllocationFailure failure(AllocationSite::Object, skip);
                auto const status = source->create_clone(0, PAGE_SIZE, &clone);
                failed = status == Status::OutOfMem && !clone && failure.triggered();
            }
            EXPECT_TRUE(
                failed && peek(source, 0) == ORIGINAL && parent_of(pages) == nullptr,
                "a failed clone preserves the source frame and removes any transient parent");
        }
        ustl::Arc<mm::VmObjectPaged> clone;
        EXPECT_TRUE(source->create_clone(0, PAGE_SIZE, &clone) == Status::Ok && clone &&
                        peek(clone, 0) == ORIGINAL,
                    "clone succeeds after allocation recovers");
    }
#endif

    // Zero markers: slots that say their page is zero and hold none, put by hand
    // with add_zero_marker_locked(). A marker reads as the zero page and is no
    // page; a write puts a zeroed page in its place; it hides the page of an
    // ancestor from a read and a write; and a clone, and the merge after the
    // cloned node dies, carry it to the nodes that see it.
    auto check_zero_markers() -> void {
        Node lone;
        if (!make(lone, 2)) {
            FAIL("allocate a node for the marker checks");
        }
        EXPECT_TRUE(add_marker(lone, 0) == Status::Ok && reads_zero_page(lone, 0),
                    "a marker in a node with no relatives reads as the zero page, and is no page");
        EXPECT_TRUE(writes_zeroed_page(lone, 0),
                    "a write of it gets a zeroed page of the node's own in its place");
        EXPECT_TRUE(add_marker(lone, 0) == Status::AlreadyExists &&
                        add_marker(lone, 1) == Status::Ok &&
                        add_marker(lone, 1) == Status::AlreadyExists,
                    "a marker is refused over a page and over another marker");

        // A marker in a child hides its parent's page.
        Node parent;
        Node child;
        auto const made = make(parent, 1) && make_child(parent, 0, 1, 1, false, child);
        auto *const above = fill(parent, 0, 0xA1);
        EXPECT_TRUE(made && above != nullptr && add_marker(child, 0) == Status::Ok,
                    "a parent with a page, and a child with a marker over it");
        if (made && above != nullptr) {
            EXPECT_TRUE(reads_zero_page(child, 0), "the child reads zero, not the parent's page");
            EXPECT_TRUE(
                writes_zeroed_page(child, 0) && holds_only(above, 0xA1),
                "a write gets zeros, not a copy of the parent's page, which stays as it was");
        }

        // A marker in a parent is zero for its child.
        Node marked;
        Node under;
        auto const made_under = make(marked, 1) && make_child(marked, 0, 1, 1, false, under) &&
                                add_marker(marked, 0) == Status::Ok;
        EXPECT_TRUE(made_under && reads_zero_page(under, 0),
                    "a child reads its parent's marker as the zero page");
        EXPECT_TRUE(made_under && writes_zeroed_page(under, 0) && reads_zero_page(marked, 0),
                    "a write gets a zeroed page in the child, and the parent keeps its marker");

        // A clone of a node with a marker: the marker moves into the hidden node
        // with the rest of the node's store, and hides the page above from both.
        // When the cloned node dies the hidden node merges into the clone, and
        // the marker moves on into it: the clone then hangs under the page.
        Node top;
        Node node;
        Node clone;
        auto const made_tree = make(top, 2) && make_child(top, 0, 2, 2, false, node);
        auto *const hidden = fill(top, 0, 0xB1);
        auto *const seen = fill(top, 1, 0xB2);
        EXPECT_TRUE(made_tree && hidden != nullptr && seen != nullptr &&
                        add_marker(node, 0) == Status::Ok &&
                        clone_of(node, 0, 2, clone) == Status::Ok,
                    "a node with a marker over a page of its parent's is cloned");
        if (clone) {
            EXPECT_TRUE(reads_zero_page(clone, 0) && reads_zero_page(node, 0) &&
                            reads_lenders_page(clone, 1, seen),
                        "both read zero under the marker, and the page beside it");
            node = nullptr;
            EXPECT_TRUE(
                parent_of(clone) == top.as_ptr() && reads_zero_page(clone, 0) &&
                    reads_lenders_page(clone, 1, seen),
                "after the merge the clone still reads zero there, under the parent's page");
        }

        // A marker put on a clone over the hidden node's page: the clone stops
        // viewing the page, so the page's count drops with it. When the clone
        // dies and the hidden node merges into the other viewer, the page has
        // no viewer left but that one, and becomes its own.
        Node viewed;
        Node marked_clone;
        auto const made_view = make(viewed, 1);
        auto *const shared = fill(viewed, 0, 0xC1);
        auto const cloned =
            made_view && shared != nullptr && clone_of(viewed, 0, 1, marked_clone) == Status::Ok;
        EXPECT_TRUE(cloned && shared->as<mm::page::VmmBody>().share_count == 1,
                    "a node and its clone both see one page of the hidden node: a count of one");
        if (cloned) {
            auto const before = shared->as<mm::page::VmmBody>().share_count;
            auto const added = add_marker(marked_clone, 0) == Status::Ok;
            log::info("vmosnapshot:   the page's count: {} before the marker, {} after", before,
                      shared->as<mm::page::VmmBody>().share_count);
            EXPECT_TRUE(
                added && reads_zero_page(marked_clone, 0) &&
                    shared->as<mm::page::VmmBody>().share_count == 0 &&
                    reads_lenders_page(viewed, 0, shared),
                "a marker on the clone over that page stops the clone viewing it: the count "
                "drops to zero, and the node still reads the page");
            marked_clone = nullptr;
            auto const after = lookup(viewed, false, 0);
            EXPECT_TRUE(parent_of(viewed) == nullptr && after && after->page == shared &&
                            after->writable && holds_only(shared, 0xC1),
                        "when the clone goes, the hidden node merges into the node, and the page "
                        "becomes the node's own");
        }

        // A marker is the node's own content when a clone decides where to hang:
        // a node under a hidden node, holding nothing but a marker, is not passed
        // over for the hidden node, whose view would show the page the marker
        // hides.
        Node base;
        Node leaf;
        Node first;
        Node second;
        auto const made_leaf = make(base, 1) && make_child(base, 0, 1, 1, false, leaf);
        auto *const base_page = fill(base, 0, 0xC1);
        EXPECT_TRUE(
            made_leaf && base_page != nullptr && clone_of(leaf, 0, 1, first) == Status::Ok &&
                add_marker(leaf, 0) == Status::Ok && clone_of(leaf, 0, 1, second) == Status::Ok,
            "a node is cloned, given a marker, and cloned again");
        if (first && second) {
            EXPECT_TRUE(reads_zero_page(second, 0) && reads_lenders_page(first, 0, base_page) &&
                            parent_of(second) != parent_of(first),
                        "the second clone sees the marker, the first still sees the page");
        }
    }

    // The clone of an object, through the object's own interface: what it reads, what
    // is not shared after a write on either side, what it may not see, and what is
    // refused.
    auto check_create_clone() -> void {
        ustl::Arc<mm::VmObjectPaged> parent;
        auto const made = mm::VmObjectPaged::create(mm::ALLOC_USER, 3 * PAGE_SIZE,
                                                    mm::VmoFlags::Lazy, &parent) == Status::Ok;
        EXPECT_TRUE(made, "an object to clone is made");
        if (!made) {
            return;
        }
        EXPECT_TRUE(poke(parent, 0, 0x1100'0001) && poke(parent, 1, 0x1200'0002),
                    "it holds two pages and a hole");

        ustl::Arc<mm::VmObjectPaged> child;
        EXPECT_TRUE(parent->create_clone(0, 3 * PAGE_SIZE, &child) == Status::Ok, "it is cloned");
        EXPECT_TRUE(peek(child, 0) == 0x1100'0001 && peek(child, 1) == 0x1200'0002 &&
                        peek(child, 2) == 0,
                    "the clone reads what the object held: its pages, and zero for the hole");

        // Neither sees the other's writes after the clone.
        EXPECT_TRUE(poke(child, 0, 0xc000'0001) && poke(parent, 1, 0x9900'0002),
                    "the clone writes its page 0 and the object its page 1");
        EXPECT_TRUE(peek(child, 0) == 0xc000'0001 && peek(parent, 0) == 0x1100'0001 &&
                        peek(parent, 1) == 0x9900'0002 && peek(child, 1) == 0x1200'0002,
                    "each reads its own write and the other's page as it was at the clone");

        // A later clone sees the object as it is then; a second clone of the same object.
        ustl::Arc<mm::VmObjectPaged> second;
        EXPECT_TRUE(parent->create_clone(PAGE_SIZE, 2 * PAGE_SIZE, &second) == Status::Ok,
                    "the object is cloned again, from its page 1");
        EXPECT_TRUE(peek(second, 0) == 0x9900'0002 && peek(second, 1) == 0 &&
                        peek(child, 1) == 0x1200'0002,
                    "the second clone reads the object as it is now, and the first is unchanged");

        // A clone longer than the object reads zero past its end.
        ustl::Arc<mm::VmObjectPaged> longer;
        EXPECT_TRUE(parent->create_clone(0, 5 * PAGE_SIZE, &longer) == Status::Ok,
                    "a clone longer than the object is made");
        EXPECT_TRUE(peek(longer, 0) == 0x1100'0001 && peek(longer, 3) == 0 &&
                        peek(longer, 4) == 0 && poke(longer, 4, 0x4400'0004) &&
                        peek(longer, 4) == 0x4400'0004 && peek(parent, 2) == 0,
                    "it reads zero past the object's end, and a write there is its own");

        // A clone of a clone.
        ustl::Arc<mm::VmObjectPaged> grand;
        EXPECT_TRUE(child->create_clone(0, 3 * PAGE_SIZE, &grand) == Status::Ok &&
                        peek(grand, 0) == 0xc000'0001 && peek(grand, 1) == 0x1200'0002,
                    "a clone of a clone reads what the clone held");

        // Refusals.
        ustl::Arc<mm::VmObjectPaged> none;
        EXPECT_TRUE(parent->create_clone(1, PAGE_SIZE, &none) == Status::InvArgs &&
                        parent->create_clone(0, 1, &none) == Status::InvArgs &&
                        parent->create_clone(4 * PAGE_SIZE, PAGE_SIZE, &none) == Status::InvArgs,
                    "an offset or size that is not page aligned, and an offset past the end, are "
                    "refused");
        ustl::Arc<mm::VmObjectPaged> pinned;
        EXPECT_TRUE(mm::VmObjectPaged::create(mm::ALLOC_KERNEL, PAGE_SIZE, mm::VmoFlags::Pinned,
                                              &pinned) == Status::Ok &&
                        pinned->create_clone(0, PAGE_SIZE, &none) == Status::BadState,
                    "an object with pinned pages is refused: BadState");

        // A slice: the clone of a window does not see the pages past it.
        ustl::Arc<mm::VmObjectPaged> whole;
        ustl::Arc<mm::VmObjectPaged> slice;
        ustl::Arc<mm::VmObjectPaged> of_slice;
        EXPECT_TRUE(mm::VmObjectPaged::create(mm::ALLOC_USER, 4 * PAGE_SIZE, mm::VmoFlags::Lazy,
                                              &whole) == Status::Ok &&
                        poke(whole, 0, 0x2100'0000) && poke(whole, 1, 0x2200'0000) &&
                        poke(whole, 2, 0x2300'0000) && poke(whole, 3, 0x2400'0000) &&
                        whole->create_slice(PAGE_SIZE, 2 * PAGE_SIZE, &slice) == Status::Ok,
                    "an object and a slice of its pages 1 and 2 are made");
        EXPECT_TRUE(slice->create_clone(0, 3 * PAGE_SIZE, &of_slice) == Status::Ok,
                    "the slice is cloned, to more than it shows");
        EXPECT_TRUE(peek(of_slice, 0) == 0x2200'0000 && peek(of_slice, 1) == 0x2300'0000 &&
                        peek(of_slice, 2) == 0,
                    "the clone reads the slice's pages, and zero past the slice, not the object's "
                    "page after it");
        EXPECT_TRUE(
            poke(whole, 1, 0x7700'0000) && poke(slice, 1, 0x7800'0000) &&
                peek(of_slice, 0) == 0x2200'0000 && peek(of_slice, 1) == 0x2300'0000,
            "a write through the object or the slice does not reach the clone of the slice");
    }

    // The clone behind a mapping: a read maps the shared page read-only, on the frame
    // the object holds; a write to it, or to a page not yet mapped, gets a page of its own.
    auto check_mapped_clone() -> void {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmosnapshot.test mapped clone", &aspace);
            status != Status::Ok) {
            FAIL("allocate an address space for the mapped clone checks");
        }
        auto *const previous = attach(aspace.as_ptr_mut());

        auto root = aspace->root_vma();
        constexpr auto PERMS = mm::VmaFlags::PermMask;
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        constexpr auto AT = USER_ASPACE_BASE + 16_mb;

        ustl::Arc<mm::VmObjectPaged> parent;
        ustl::Arc<mm::VmObjectPaged> child;
        auto const made = mm::VmObjectPaged::create(mm::ALLOC_USER, 5 * PAGE_SIZE,
                                                    mm::VmoFlags::Lazy, &parent) == Status::Ok &&
                          poke(parent, 0, 0x3100'0000) && poke(parent, 1, 0x3200'0000) &&
                          poke(parent, 2, 0x3300'0000) &&
                          parent->create_clone(0, 5 * PAGE_SIZE, &child) == Status::Ok;
        EXPECT_TRUE(made, "a sparse object and its clone are made");
        if (made) {
            // Not committed: nothing is mapped until it is touched.
            auto mapped = root->map_vmo(AT, 5 * PAGE_SIZE, 0, rw, PERMS, child,
                                        mm::MapOptions::Lazy, "mapped clone");
            EXPECT_TRUE(mapped.is_ok(), "the clone is mapped read-write, and nothing is in "
                                        "the page tables yet");
            if (mapped.is_ok()) {
                constexpr auto ALIAS = AT + 8 * PAGE_SIZE;
                auto alias = root->map_vmo(ALIAS, 5 * PAGE_SIZE, 0, rw, PERMS, child,
                                           mm::MapOptions::Lazy, "clone alias");
                EXPECT_TRUE(alias.is_ok(), "a second mapping covers the same clone");
                Node parent_pages = parent->cow_pages();
                auto const shared = lookup(parent_pages, false, 0);
                EXPECT_TRUE(task::Thread::Current::soft_fault(AT, mm::VmFault::Cause::Absent) ==
                                Status::Ok,
                            "a read of the clone's page 0 is resolved");
                EXPECT_TRUE(shared && entry_pa(aspace, AT) == mm::frame_to_phys(shared->page) &&
                                !is_writable(aspace, AT) && is_readable(aspace, AT),
                            "it maps the page the object holds, read-only, in a mapping that "
                            "allows Write");
                EXPECT_TRUE(alias.is_ok() &&
                                aspace->soft_fault(ALIAS, mm::VmFault::Cause::Absent) ==
                                    Status::Ok &&
                                entry_pa(aspace, ALIAS) == entry_pa(aspace, AT),
                            "both mappings initially point to the inherited frame");

#if MM_TEST_ALLOC_FAILURE
                using mm::test::AllocationSite;
                for (auto const site: {AllocationSite::Frame, AllocationSite::Collection}) {
                    bool failed = false;
                    {
                        mm::test::AllocationFailure failure(site);
                        auto const status = aspace->soft_fault(AT, mm::VmFault::Cause::Write);
                        failed = status == Status::OutOfMem && failure.triggered();
                    }
                    EXPECT_TRUE(failed && shared &&
                                    entry_pa(aspace, AT) == mm::frame_to_phys(shared->page) &&
                                    entry_pa(aspace, ALIAS) == entry_pa(aspace, AT) &&
                                    !is_writable(aspace, AT),
                                "a failed fork preserves both inherited mappings and permissions");
                }
#endif

                // A write to that entry gets the clone a page of its own.
                EXPECT_TRUE(task::Thread::Current::soft_fault(AT, mm::VmFault::Cause::Write) ==
                                Status::Ok,
                            "a write to it is resolved");
                EXPECT_TRUE(is_writable(aspace, AT) && shared &&
                                entry_pa(aspace, AT) != mm::frame_to_phys(shared->page) &&
                                peek(child, 0) == 0x3100'0000 && peek(parent, 0) == 0x3100'0000,
                            "the entry is writable on another frame, holding the bytes copied, and "
                            "the object's page is as it was");
                EXPECT_TRUE(!is_readable(aspace, ALIAS) &&
                                aspace->soft_fault(ALIAS, mm::VmFault::Cause::Absent) ==
                                    Status::Ok &&
                                entry_pa(aspace, ALIAS) == entry_pa(aspace, AT),
                            "the alias faults back in on the writer's new frame");

                // A write to a page that was never mapped goes straight to a page of its own.
                EXPECT_TRUE(task::Thread::Current::soft_fault(
                                AT + PAGE_SIZE, mm::VmFault::Cause::Write |
                                                    mm::VmFault::Cause::Absent) == Status::Ok &&
                                is_writable(aspace, AT + PAGE_SIZE) &&
                                peek(child, 1) == 0x3200'0000,
                            "a write to an unmapped page is mapped writable, on a copy");

                auto const check_direct_write = [&](usize const index, char const *description) {
                    auto const address = AT + index * PAGE_SIZE;
                    auto const alias_address = ALIAS + index * PAGE_SIZE;
                    auto const prefaulted =
                        aspace->soft_fault(address, mm::VmFault::Cause::Absent) == Status::Ok &&
                        aspace->soft_fault(alias_address, mm::VmFault::Cause::Absent) == Status::Ok;
                    EXPECT_TRUE(prefaulted && poke(child, index, 0xA0) &&
                                    !is_readable(aspace, address) &&
                                    !is_readable(aspace, alias_address) &&
                                    aspace->soft_fault(alias_address, mm::VmFault::Cause::Absent) ==
                                        Status::Ok &&
                                    peek(child, index) == 0xA0,
                                "{}", description);
                };
                check_direct_write(2, "a direct VMO write invalidates both inherited entries");
                EXPECT_TRUE(peek(parent, 2) == 0x3300'0000,
                            "the other snapshot keeps the original content");
                Node child_pages = child->cow_pages();
                EXPECT_TRUE(add_marker(child_pages, 3) == Status::Ok,
                            "the clone has a local zero marker");
                check_direct_write(3, "materializing a local marker invalidates both zero entries");
                check_direct_write(4,
                                   "materializing an inherited hole invalidates both zero entries");
            }
        }

        attach(previous);
        EXPECT_TRUE(aspace->destroy() == Status::Ok,
                    "the address space of the mapped clone checks is destroyed");
    }

    // A clone whose page tables are filled in at once (VmMapping::map()): what they
    // hold is the pages the clone has -- its own writable, the shared ones
    // read-only -- without a page copied, and a hole is left to fault.
    auto check_committed_clone_mapping() -> void {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmosnapshot.test committed clone", &aspace);
            status != Status::Ok) {
            FAIL("allocate an address space for the committed clone checks");
        }
        auto root = aspace->root_vma();
        constexpr auto PERMS = mm::VmaFlags::PermMask;
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        constexpr auto AT = USER_ASPACE_BASE + 16_mb;

        ustl::Arc<mm::VmObjectPaged> parent;
        ustl::Arc<mm::VmObjectPaged> child;
        auto const made = mm::VmObjectPaged::create(mm::ALLOC_USER, 3 * PAGE_SIZE,
                                                    mm::VmoFlags::Lazy, &parent) == Status::Ok &&
                          poke(parent, 0, 0x5100'0000) && poke(parent, 1, 0x5200'0000) &&
                          parent->create_clone(0, 4 * PAGE_SIZE, &child) == Status::Ok &&
                          poke(child, 1, 0x5a00'0000);
        EXPECT_TRUE(made,
                    "an object of three pages, a clone of it four pages long, and a write to the "
                    "clone's page 1 are made");
        if (made) {
            Node parent_pages = parent->cow_pages();
            Node child_pages = child->cow_pages();
            auto const shared = lookup(parent_pages, false, 0);
            auto const own_before = pages_in(child_pages, child_pages.as_ptr());
            EXPECT_TRUE(shared && own_before == 1,
                        "the clone holds one page of its own, the one it wrote");

            // Populated the way a program asks for it (VmOptions::MapRange): the page
            // tables are filled in when the mapping is made, and nothing is committed.
            auto mapped = root->map_vmo(AT, 4 * PAGE_SIZE, 0, rw, PERMS, child,
                                        mm::MapOptions::Resident, "populated clone");
            EXPECT_TRUE(mapped.is_ok(),
                        "the clone is mapped read-write with Populate, and its page tables are "
                        "filled in");
            if (mapped.is_ok() && shared) {
                EXPECT_TRUE(
                    entry_pa(aspace, AT) == mm::frame_to_phys(shared->page) &&
                        !is_writable(aspace, AT) && is_readable(aspace, AT),
                    "a page the clone only sees is mapped on the object's frame, read-only");
                EXPECT_TRUE(is_writable(aspace, AT + PAGE_SIZE) &&
                                is_readable(aspace, AT + PAGE_SIZE),
                            "the page it wrote is mapped writable, in the middle of the run");
                EXPECT_TRUE(pte_flags(aspace, AT + 2 * PAGE_SIZE).is_none() &&
                                pte_flags(aspace, AT + 3 * PAGE_SIZE).is_none(),
                            "a hole of the object and a page past its end are left to fault: there "
                            "is no page to map");
                EXPECT_TRUE(pages_in(child_pages, child_pages.as_ptr()) == own_before,
                            "and mapping the clone copied nothing: it still holds the one page");
            }
        }
        EXPECT_TRUE(aspace->destroy() == Status::Ok,
                    "the address space of the committed clone checks is destroyed");
    }

    // What VmMapping::map() maps. Without MapOptions::Commit, the pages an object
    // has and nothing else: a hole is left to fault, and nothing is committed.
    // With it, every page made the object's own first: a clone's are copies.
    auto check_map_options() -> void {
        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmosnapshot.test map options", &aspace);
            status != Status::Ok) {
            FAIL("allocate an address space for the map option checks");
        }
        auto root = aspace->root_vma();
        constexpr auto PERMS = mm::VmaFlags::PermMask;
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        constexpr auto LAZY_AT = USER_ASPACE_BASE + 16_mb;
        constexpr auto CLONE_AT = LAZY_AT + 8 * PAGE_SIZE;
        auto const present = [&aspace](VirtAddr const va) {
            return pte_flags(aspace, va).is_some();
        };

        // A lazy object with only its page 1 written, populated.
        ustl::Arc<mm::VmObjectPaged> lazy;
        auto const lazy_made = mm::VmObjectPaged::create(mm::ALLOC_USER, 3 * PAGE_SIZE,
                                                         mm::VmoFlags::Lazy, &lazy) == Status::Ok &&
                               poke(lazy, 1, 0x6100'0000);
        auto const populated =
            lazy_made && root->map_vmo(LAZY_AT, 3 * PAGE_SIZE, 0, rw, PERMS, lazy,
                                       mm::MapOptions::Resident, "lazy populate")
                             .is_ok();
        EXPECT_TRUE(populated && !present(LAZY_AT) && is_writable(aspace, LAZY_AT + PAGE_SIZE) &&
                        !present(LAZY_AT + 2 * PAGE_SIZE) &&
                        lazy->committed_pages(0, 3 * PAGE_SIZE) == 1,
                    "without Commit, a populate maps the page the object has, leaves its holes to "
                    "fault, and commits nothing");

        if (lazy_made) {
            constexpr auto CHECK_AT = LAZY_AT + 4 * PAGE_SIZE;
            constexpr auto UNKNOWN = static_cast<mm::MapOptions>(7_bit);
            for (auto const mode:
                 {mm::MapOptions::Lazy, mm::MapOptions::Resident, mm::MapOptions::Commit}) {
                auto const outside = root->map_vmo(CHECK_AT, PAGE_SIZE, 3 * PAGE_SIZE, rw, PERMS,
                                                   lazy, mode, "outside VMO");
                auto const crosses = root->map_vmo(CHECK_AT, PAGE_SIZE + 1, 2 * PAGE_SIZE, rw,
                                                   PERMS, lazy, mode, "past VMO end");
                EXPECT_TRUE(outside.is_err() && outside.unwrap_err() == Status::OutOfRange &&
                                crosses.is_err() && crosses.unwrap_err() == Status::OutOfRange,
                            "every map mode rejects an invalid VMO window before registration");
            }
            auto const unaligned = root->map_vmo(CHECK_AT, PAGE_SIZE, 1, rw, PERMS, lazy,
                                                 mm::MapOptions::Lazy, "unaligned VMO");
            EXPECT_TRUE(unaligned.is_err() && unaligned.unwrap_err() == Status::InvArgs,
                        "a VMO byte offset must be page-aligned");
            auto const conflicting = root->map_vmo(
                CHECK_AT, PAGE_SIZE, PAGE_SIZE, rw, PERMS, lazy,
                mm::MapOptions::Resident | mm::MapOptions::Commit, "conflicting map modes");
            auto const unknown =
                root->map_vmo(CHECK_AT, PAGE_SIZE, PAGE_SIZE, rw, PERMS, lazy,
                              mm::MapOptions::Resident | UNKNOWN, "unknown map flag");
            EXPECT_TRUE(conflicting.is_err() && conflicting.unwrap_err() == Status::InvArgs &&
                            unknown.is_err() && unknown.unwrap_err() == Status::InvArgs,
                        "creation rejects conflicting modes and unknown bits");

            auto registered = root->map_vmo(CHECK_AT, PAGE_SIZE, PAGE_SIZE, rw, PERMS, lazy,
                                            mm::MapOptions::Lazy, "lazy map");
            EXPECT_TRUE(registered.is_ok() && !present(CHECK_AT),
                        "invalid options left the range free, and Lazy leaves the PTE absent");
            if (registered) {
                auto &mapping = **registered;
                auto const lazy_status = mapping.map(CHECK_AT, PAGE_SIZE, mm::MapOptions::Lazy);
                auto const sealed_status = mapping.map(
                    CHECK_AT, PAGE_SIZE, mm::MapOptions::Resident | mm::MapOptions::Sealed);
                EXPECT_TRUE(lazy_status == Status::InvArgs && sealed_status == Status::InvArgs &&
                                !present(CHECK_AT),
                            "explicit installation rejects Lazy and creation flags");
            }
        }

        // A clone of two committed pages, committed and mapped on creation.
        ustl::Arc<mm::VmObjectPaged> parent;
        ustl::Arc<mm::VmObjectPaged> child;
        auto const clone_made = mm::VmObjectPaged::create(mm::ALLOC_USER, 2 * PAGE_SIZE, COMMITTED,
                                                          &parent) == Status::Ok &&
                                parent->create_clone(0, 2 * PAGE_SIZE, &child) == Status::Ok;
        auto committed = false;
        auto copied = false;
        if (clone_made) {
            auto mapping =
                root->map_vmo(CLONE_AT, 2 * PAGE_SIZE, 0, rw, PERMS, child,
                              mm::MapOptions::Commit | mm::MapOptions::Sealed, "commit clone");
            committed = mapping.is_ok() && (*mapping)->is_sealed();
            Node parent_pages = parent->cow_pages();
            Node child_pages = child->cow_pages();
            auto const shared = lookup(parent_pages, false, 0);
            copied = shared && entry_pa(aspace, CLONE_AT) != mm::frame_to_phys(shared->page) &&
                     pages_in(child_pages, child_pages.as_ptr()) == 2;
        }
        EXPECT_TRUE(
            committed && copied && is_writable(aspace, CLONE_AT) &&
                is_writable(aspace, CLONE_AT + PAGE_SIZE),
            "with Commit, every page is made the object's own first: the clone's are copies, "
            "mapped writable");

        EXPECT_TRUE(aspace->destroy() == Status::Ok,
                    "the address space of the map option checks is destroyed");
    }

    /// What one slot popped from a splice list was: a page, whose first word
    /// is |word| and frame |frame| (the page is freed here), a zero marker, or
    /// a gap.
    struct Popped {
        enum class Kind { Page, ZeroMarker, Gap } kind;
        u32 word;
        PhysAddr frame;
    };

    auto pop_slot(mm::VmPageSpliceList &pages) -> Popped {
        auto slot = pages.pop();
        if (slot.is_page()) {
            auto *const page = slot.release_page();
            Popped popped{.kind = Popped::Kind::Page, .word = 0, .frame = mm::frame_to_phys(page)};
            std::memcpy(&popped.word, mm::PhysMap::phys_to_virt<u8>(popped.frame),
                        sizeof(popped.word));
            mm::free_frames(page);
            return popped;
        }
        if (slot.is_zero_marker()) {
            slot.clear_zero_marker();
            return {.kind = Popped::Kind::ZeroMarker, .word = 0, .frame = PhysAddr{0}};
        }
        return {.kind = Popped::Kind::Gap, .word = 0, .frame = PhysAddr{0}};
    }

    // take_pages() from a clone, in a copy-on-write tree. The origin has pages
    // 0 to 2 and a zero marker at 3; the clone, five pages long, wrote page 1,
    // sees pages 0 and 2 and the marker at 3 through the hidden node, and has a
    // marker of its own at 4, past the origin's end. Taking all five makes
    // pages 0 and 2 the clone's own first, copies since the origin still sees
    // them; leaves the clone reading zero, with markers where a page of the
    // hidden node would show through and none where nothing would; and leaves
    // the origin as it was. Taking again finds those markers and keeps them.
    //
    // The clone's own marker goes where nothing is above it: a marker over an
    // ancestor's page put by hand would hide the page without counting the
    // clone out of its viewers, which only take_pages() and a write do.
    auto check_take_from_clone() -> void {
        constexpr u64 P = PAGE_SIZE;
        ustl::Arc<mm::VmObjectPaged> origin;
        ustl::Arc<mm::VmObjectPaged> clone;
        auto made = mm::VmObjectPaged::create(mm::ALLOC_USER, 4 * P, mm::VmoFlags::Lazy, &origin) ==
                        Status::Ok &&
                    poke(origin, 0, 0x7100'0000) && poke(origin, 1, 0x7200'0000) &&
                    poke(origin, 2, 0x7300'0000);
        if (made) {
            Node origin_pages = origin->cow_pages();
            made = add_marker(origin_pages, 3) == Status::Ok &&
                   origin->create_clone(0, 5 * P, &clone) == Status::Ok &&
                   poke(clone, 1, 0x7b00'0000);
        }
        if (made) {
            Node clone_pages = clone->cow_pages();
            made = add_marker(clone_pages, 4) == Status::Ok;
        }
        EXPECT_TRUE(made,
                    "an origin with three pages and a marker, and a clone that wrote page 1 and "
                    "marked page 4");
        if (!made) {
            return;
        }
        Node origin_pages = origin->cow_pages();
        Node clone_pages = clone->cow_pages();
        PhysAddr shared_frame{};
        if (auto const shared = lookup(origin_pages, false, 0)) {
            shared_frame = mm::frame_to_phys(shared->page);
        }

        mm::VmPageSpliceList pages(5);
#if MM_TEST_ALLOC_FAILURE
        using mm::test::AllocationSite;
        {
            bool failed = false;
            {
                mm::test::AllocationFailure failure(AllocationSite::Frame);
                auto const status = clone->take_pages(0, 5 * P, &pages);
                failed = status == Status::OutOfMem && failure.triggered();
            }
            EXPECT_TRUE(failed && pages.is_initialized() && pages.is_empty() &&
                            peek(clone, 0) == 0x7100'0000 && peek(clone, 1) == 0x7b00'0000 &&
                            peek(origin, 0) == 0x7100'0000,
                        "a failed splice leaves the transfer list empty and preserves both views");
        }
        {
            // A wide splice exceeding inline capacity allocates an overflow chunk;
            // failing that allocation must leave both source and splice untouched.
            constexpr usize WIDE = mm::VmPageSpliceList::CHUNK_CAPACITY + 2;
            ustl::Arc<mm::VmObjectPaged> wide_vmo;
            auto const made_wide =
                mm::VmObjectPaged::create(mm::ALLOC_USER, WIDE * P, mm::VmoFlags::Lazy,
                                          &wide_vmo) == Status::Ok &&
                poke(wide_vmo, 0, 0xaa00'0001) && poke(wide_vmo, WIDE - 1, 0xaa00'0002);
            mm::VmPageSpliceList wide_pages(WIDE);
            bool overflow_failed = false;
            if (made_wide) {
                mm::test::AllocationFailure failure(AllocationSite::Collection);
                auto const status = wide_vmo->take_pages(0, WIDE * P, &wide_pages);
                overflow_failed = status == Status::OutOfMem && failure.triggered();
            }
            EXPECT_TRUE(made_wide && overflow_failed && wide_pages.is_initialized() &&
                            wide_pages.is_empty() && peek(wide_vmo, 0) == 0xaa00'0001 &&
                            peek(wide_vmo, WIDE - 1) == 0xaa00'0002,
                        "overflow chunk OOM leaves wide splice empty and source pages intact");
        }
#endif
        EXPECT_TRUE(clone->take_pages(0, 5 * P, &pages) == Status::Ok,
                    "take_pages() of the whole clone succeeds");
        Popped popped[5] = {};
        for (auto &slot: popped) {
            slot = pop_slot(pages);
        }
        log::info("vmosnapshot:   taken: {} {:#x}, {} {:#x}, {} {:#x}, {}, {}",
                  static_cast<int>(popped[0].kind), popped[0].word,
                  static_cast<int>(popped[1].kind), popped[1].word,
                  static_cast<int>(popped[2].kind), popped[2].word,
                  static_cast<int>(popped[3].kind), static_cast<int>(popped[4].kind));
        EXPECT_TRUE(popped[0].kind == Popped::Kind::Page && popped[0].word == 0x7100'0000 &&
                        popped[0].frame != shared_frame && popped[2].kind == Popped::Kind::Page &&
                        popped[2].word == 0x7300'0000,
                    "pages 0 and 2, seen through the hidden node, come out as copies of its own");
        EXPECT_TRUE(popped[1].kind == Popped::Kind::Page && popped[1].word == 0x7b00'0000,
                    "the page it wrote comes out as it was");
        EXPECT_TRUE(popped[3].kind == Popped::Kind::Gap &&
                        popped[4].kind == Popped::Kind::ZeroMarker,
                    "the marker further up is a gap, and its own marker comes out as a marker");

        EXPECT_TRUE(peek(clone, 0) == 0 && peek(clone, 1) == 0 && peek(clone, 2) == 0 &&
                        peek(clone, 3) == 0 && peek(clone, 4) == 0 &&
                        pages_in(clone_pages, clone_pages.as_ptr()) == 0,
                    "the clone reads zero everywhere and holds no page: markers hide the hidden "
                    "node's pages");
        EXPECT_TRUE(peek(origin, 0) == 0x7100'0000 && peek(origin, 1) == 0x7200'0000 &&
                        peek(origin, 2) == 0x7300'0000 && peek(origin, 3) == 0,
                    "the origin still sees what it saw");

        mm::VmPageSpliceList again(3);
        auto const taken_again = clone->take_pages(0, 3 * P, &again) == Status::Ok;
        Popped markers[3] = {};
        for (auto &slot: markers) {
            slot = pop_slot(again);
        }
        EXPECT_TRUE(taken_again && markers[0].kind == Popped::Kind::ZeroMarker &&
                        markers[1].kind == Popped::Kind::ZeroMarker &&
                        markers[2].kind == Popped::Kind::ZeroMarker && peek(clone, 0) == 0 &&
                        peek(clone, 2) == 0,
                    "taken again, the markers come out and stay, still hiding the hidden node's "
                    "pages");

        auto taken_by_write = false;
        if (poke(origin, 0, 0x7c00'0000)) {
            auto const own = lookup(origin_pages, false, 0);
            taken_by_write = own && mm::frame_to_phys(own->page) == shared_frame && own->writable;
        }
        EXPECT_TRUE(taken_by_write,
                    "and the origin, the last to see page 0 now, takes it on a write instead of "
                    "copying it");
    }

    // A TLB shootdown, run on two CPUs at once. The writer, pinned to one CPU,
    // writes a page through a writable mapping, which leaves that CPU's TLB
    // holding a writable translation of it; the cloner, pinned to another,
    // then clones the object behind the mapping, which takes Write off the
    // entry; the writer writes again. Unless the clone also shot down the
    // writer's translation, that second write goes through the stale one,
    // into the page the clone now shares.
    //
    // The writer holds preemption off from its first write to its second. A
    // thread switched away from this CPU would load another root, which
    // flushes the translation by itself, and the check would pass whether or
    // not anything was shot down. Both writes capture their faults, which may
    // be done with preemption off, so the second one is a status to read
    // rather than a fault to resolve.
    struct ShootdownRun {
        mm::VmAspace *aspace = nullptr;
        ustl::Arc<mm::VmObjectPaged> object;
        ustl::Arc<mm::VmObjectPaged> clone;
        VirtAddr at{};
        std::atomic<bool> warm{false};
        std::atomic<bool> cloned{false};
        std::atomic<usize> finished{0};
        bool first_write = false;
        bool second_refused = false;
        bool waited_out = false;
        Status clone_status = Status::Ok;
    };

    constexpr u32 BEFORE_CLONE = 0x6100'0000;
    constexpr u32 AFTER_CLONE = 0x6200'0000;
    constexpr auto SHOOTDOWN_WAIT = Seconds(5);

    auto shootdown_writer(void *const arg) -> i32 {
        auto &run = *static_cast<ShootdownRun *>(arg);
        auto *const previous = attach(run.aspace);
        {
            task::AutoPreemptDisabler stay;
            auto const first =
                user_copy::copy_to_user_capture_faults(run.at, &BEFORE_CLONE, sizeof(u32));
            run.first_write = first.status == Status::Ok && !first.fault;
            run.warm.store(true, std::memory_order_release);

            auto const give_up = time::SteadyClock::now() + SHOOTDOWN_WAIT;
            while (!run.cloned.load(std::memory_order_acquire)) {
                if (time::SteadyClock::now() > give_up) {
                    run.waited_out = true;
                    break;
                }
                arch::spin_hint();
            }
            if (!run.waited_out) {
                auto const second =
                    user_copy::copy_to_user_capture_faults(run.at, &AFTER_CLONE, sizeof(u32));
                run.second_refused = static_cast<bool>(second.fault);
            }
        }
        attach(previous);
        run.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto shootdown_cloner(void *const arg) -> i32 {
        auto &run = *static_cast<ShootdownRun *>(arg);
        auto const give_up = time::SteadyClock::now() + SHOOTDOWN_WAIT;
        while (!run.warm.load(std::memory_order_acquire) && time::SteadyClock::now() < give_up) {
            arch::spin_hint();
        }
        run.clone_status = run.object->create_clone(0, PAGE_SIZE, &run.clone);
        // Set whatever the clone answered, so that the writer is never left waiting.
        run.cloned.store(true, std::memory_order_release);
        run.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto spawn_on(char const *const name, task::Thread::StartRoutine const routine, void *const arg,
                  CpuNum const cpu) -> bool {
        auto *const thread = task::Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            return false;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        auto _ = thread->detach();
        auto _ = thread->resume();
        return true;
    }

    auto check_shootdown() -> void {
        auto const cpus = Cpu::num_online_cpus();
        if (cpus < 2) {
            log::info("vmosnapshot: the shootdown checks need two CPUs, have {}", cpus);
            return;
        }

        ustl::Arc<mm::VmAspace> aspace;
        if (auto const status = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                     mm::VmasKind::User, mm::VmasFlags::None,
                                                     "vmosnapshot.test shootdown", &aspace);
            status != Status::Ok) {
            FAIL("allocate an address space for the shootdown checks");
        }
        constexpr auto PERMS = mm::VmaFlags::PermMask;
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        constexpr auto AT = USER_ASPACE_BASE + 16_mb;

        // Heap, not the stack: if a thread never finishes it still points here, and
        // this has to be leaked rather than popped.
        auto *const run = new (mm::ALLOC_KERNEL) ShootdownRun{};
        auto const made = run != nullptr &&
                          mm::VmObjectPaged::create(mm::ALLOC_USER, PAGE_SIZE, mm::VmoFlags::Lazy,
                                                    &run->object) == Status::Ok &&
                          poke(run->object, 0, 0x6000'0000) &&
                          aspace->root_vma()
                              ->map_vmo(AT, PAGE_SIZE, 0, rw, PERMS, run->object,
                                        mm::MapOptions::Resident, "shootdown")
                              .is_ok() &&
                          is_writable(aspace, AT);
        EXPECT_TRUE(made, "an object of one page is mapped writable, its entry filled in");
        if (!made) {
            delete run;
            EXPECT_TRUE(aspace->destroy() == Status::Ok,
                        "the address space of the shootdown checks is destroyed");
            return;
        }
        run->aspace = aspace.as_ptr_mut();
        run->at = AT;

        // Two different CPUs, the writer's not this thread's own. The writer spins
        // with preemption off, so a thread on its CPU does not run until it is
        // done: had this thread been there, it could not have spawned the
        // cloner, and the writer would wait it out. The cloner is spawned first
        // for the same reason. Online CPUs are taken to be numbered from 0.
        CpuNum here = 0;
        {
            task::AutoPreemptDisabler stay;
            here = Cpu::id();
        }
        auto const writer_cpu = static_cast<CpuNum>((here + 1) % cpus);
        auto const cloner_cpu = static_cast<CpuNum>(cpus > 2 ? (here + 2) % cpus : here);
        auto const spawned = spawn_on("shootdown-cloner", shootdown_cloner, run, cloner_cpu) &&
                             spawn_on("shootdown-writer", shootdown_writer, run, writer_cpu);
        auto const started = time::SteadyClock::now();
        auto const expected = spawned ? usize{2} : usize{0};
        while (spawned && run->finished.load(std::memory_order_acquire) < expected &&
               time::SteadyClock::now() < started + 2 * SHOOTDOWN_WAIT) {
            auto _ = task::Thread::Current::sleep_for(Milliseconds(10), task::Interruptible::No);
        }
        auto const finished = spawned && run->finished.load(std::memory_order_acquire) == 2;
        EXPECT_TRUE(finished, "the writer and the cloner both ran, on two CPUs, and finished");
        if (!finished) {
            // Leaked, with the address space: a thread may still be using both.
            auto _ = aspace.into_raw();
            return;
        }

        EXPECT_TRUE(run->first_write && !run->waited_out && run->clone_status == Status::Ok,
                    "the writer's first write goes through, and the clone is made while it waits");
        EXPECT_TRUE(run->second_refused,
                    "its next write, with no switch in between, faults: the clone on the other CPU "
                    "shot down the writable translation it held");
        EXPECT_TRUE(run->clone && peek(run->clone, 0) == BEFORE_CLONE,
                    "the clone holds what the page held when it was made, not a write after it");

        delete run;
        EXPECT_TRUE(aspace->destroy() == Status::Ok,
                    "the address space of the shootdown checks is destroyed");
    }

    // The same for the kernel's own address space, whose translations every CPU
    // keeps whatever it is running: they are Global, so loading another root does
    // not drop them, and the kernel's half is shared by every address space. The
    // reader, pinned to one CPU with preemption off, reads a kernel page; the
    // remapper, on another, unmaps it and maps a different object at the same
    // address; the reader reads the address again. Unless the unmap reached the
    // reader's CPU, the second read goes through the old translation, to the old
    // object's frame. That frame stays alive (the run holds its object), so a
    // missing shootdown shows as the old word rather than as corruption.
    struct KernelRemapRun {
        ustl::Arc<mm::VmObjectPaged> before;
        ustl::Arc<mm::VmObjectPaged> after;
        VirtAddr at{};
        std::atomic<bool> warm{false};
        std::atomic<bool> remapped{false};
        std::atomic<usize> finished{0};
        u32 first = 0;
        u32 second = 0;
        bool waited_out = false;
        bool remap_made = false;
    };

    constexpr u32 OLD_KERNEL_WORD = 0x7100'0000;
    constexpr u32 NEW_KERNEL_WORD = 0x7200'0000;

    auto kernel_mapping_flags() -> mm::MmuFlags {
        return mm::MmuFlags::Readable | mm::MmuFlags::Writable;
    }

    auto kernel_reader(void *const arg) -> i32 {
        auto &run = *static_cast<KernelRemapRun *>(arg);
        {
            // Held from the first read to the second, for the reason the writer above
            // holds it: a switch to another thread here could reload CR3, which on
            // QEMU drops everything, and the check would pass by accident.
            task::AutoPreemptDisabler stay;
            auto const *const word = reinterpret_cast<u32 const volatile *>(run.at);
            run.first = *word;
            run.warm.store(true, std::memory_order_release);

            auto const give_up = time::SteadyClock::now() + SHOOTDOWN_WAIT;
            while (!run.remapped.load(std::memory_order_acquire)) {
                if (time::SteadyClock::now() > give_up) {
                    run.waited_out = true;
                    break;
                }
                arch::spin_hint();
            }
            // Only once the new mapping is in: before it, the address maps nothing,
            // and a kernel read there would be a fault the kernel dies of.
            if (!run.waited_out && run.remap_made) {
                run.second = *word;
            }
        }
        run.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto kernel_remapper(void *const arg) -> i32 {
        auto &run = *static_cast<KernelRemapRun *>(arg);
        auto const give_up = time::SteadyClock::now() + SHOOTDOWN_WAIT;
        while (!run.warm.load(std::memory_order_acquire) && time::SteadyClock::now() < give_up) {
            arch::spin_hint();
        }
        auto root = mm::VmAspace::kernel_aspace()->root_vma();
        run.remap_made =
            root->unmap(run.at, PAGE_SIZE) == Status::Ok &&
            root->map_vmo(run.at, PAGE_SIZE, 0, kernel_mapping_flags(), mm::VmaFlags::PermMask,
                          run.after, mm::MapOptions::Resident, "vmosnapshot.test after")
                .is_ok();
        // Set whatever happened, so that the reader is never left waiting.
        run.remapped.store(true, std::memory_order_release);
        run.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto check_kernel_shootdown() -> void {
        auto const cpus = Cpu::num_online_cpus();
        if (cpus < 2) {
            log::info("vmosnapshot: the kernel shootdown checks need two CPUs, have {}", cpus);
            return;
        }

        // Heap, not the stack, for the reason ShootdownRun is.
        auto *const run = new (mm::ALLOC_KERNEL) KernelRemapRun{};
        auto root = mm::VmAspace::kernel_aspace()->root_vma();
        auto const made =
            run != nullptr &&
            mm::VmObjectPaged::create(mm::ALLOC_KERNEL, PAGE_SIZE, mm::VmoFlags::Pinned,
                                      &run->before) == Status::Ok &&
            mm::VmObjectPaged::create(mm::ALLOC_KERNEL, PAGE_SIZE, mm::VmoFlags::Pinned,
                                      &run->after) == Status::Ok &&
            poke(run->before, 0, OLD_KERNEL_WORD) && poke(run->after, 0, NEW_KERNEL_WORD);
        ustl::Arc<mm::VmMapping> mapping;
        if (made) {
            auto mapped = root->map_vmo(VirtAddr::Anywhere, PAGE_SIZE, 0, kernel_mapping_flags(),
                                        mm::VmaFlags::PermMask, run->before,
                                        mm::MapOptions::Resident, "vmosnapshot.test before");
            if (mapped.is_ok()) {
                mapping = mapped.unwrap();
            }
        }
        EXPECT_TRUE(
            made && mapping,
            "two kernel objects of one page are made, and the first is mapped in the kernel");
        if (!made || !mapping) {
            delete run;
            return;
        }
        run->at = mapping->base();
        mapping = nullptr;

        CpuNum here = 0;
        {
            task::AutoPreemptDisabler stay;
            here = Cpu::id();
        }
        auto const reader_cpu = static_cast<CpuNum>((here + 1) % cpus);
        auto const remapper_cpu = static_cast<CpuNum>(cpus > 2 ? (here + 2) % cpus : here);
        auto const spawned = spawn_on("kernel-remapper", kernel_remapper, run, remapper_cpu) &&
                             spawn_on("kernel-reader", kernel_reader, run, reader_cpu);
        auto const started = time::SteadyClock::now();
        auto const expected = spawned ? usize{2} : usize{0};
        while (spawned && run->finished.load(std::memory_order_acquire) < expected &&
               time::SteadyClock::now() < started + 2 * SHOOTDOWN_WAIT) {
            auto _ = task::Thread::Current::sleep_for(Milliseconds(10), task::Interruptible::No);
        }
        auto const finished = spawned && run->finished.load(std::memory_order_acquire) == 2;
        EXPECT_TRUE(finished, "the reader and the remapper both ran, on two CPUs, and finished");
        if (!finished) {
            // Leaked: a thread may still be using it.
            return;
        }

        EXPECT_TRUE(run->first == OLD_KERNEL_WORD && !run->waited_out && run->remap_made,
                    "the reader reads the first object, and the remap is made while it waits");
        EXPECT_TRUE(run->second == NEW_KERNEL_WORD,
                    "its next read, with no switch in between, finds the second object: the unmap "
                    "on the other CPU shot down the translation it held");

        EXPECT_TRUE(root->unmap(run->at, PAGE_SIZE) == Status::Ok,
                    "the kernel mapping of the shootdown checks is taken down");
        delete run;
    }

    KTEST(VmoSnapshot, WhatANodeUnderAnotherSees) {
        // A parent of three pages: 0 and 1 hold something, 2 is a hole.
        Node parent;
        if (!make(parent, 3)) {
            log::error("vmosnapshot: could not make the parent");
            FAIL("make the parent");
        }
        auto *const p0 = fill(parent, 0, 0xA0);
        auto *const p1 = fill(parent, 1, 0xA1);
        ASSERT_TRUE(p0 && p1 && p0 != p1 && nr_pages(parent) == 2,
                    "the parent holds two pages and a hole");

        // The zero page, on its own: every later "reads as zero" is a claim
        // about this one page.
        EXPECT_TRUE(mm::get_zero_page() != nullptr && holds_only(mm::get_zero_page(), 0),
                    "ZERO_PAGE exists and is all zeros");

        // A child larger than its parent: sees all three of the parent's pages,
        // and has two more that the parent cannot reach.
        Node child;
        EXPECT_TRUE(make_child(parent, 0, 3, 5, false, child), "a child of the parent is made");
        EXPECT_TRUE(&child->lock() != &parent->lock(),
                    "the child takes the parent's lock, not one of its own");
        EXPECT_TRUE(reads_lenders_page(child, 0, p0) && holds_only(p0, 0xA0),
                    "the child reads the parent's page 0, read-only, and allocates nothing");
        EXPECT_TRUE(reads_lenders_page(child, 1, p1), "and page 1");
        EXPECT_TRUE(reads_zero_page(child, 2),
                    "a page the parent has a hole for reads as the zero page");
        EXPECT_TRUE(reads_zero_page(child, 3) && reads_zero_page(child, 4),
                    "and so does everything past the parent's end");
        EXPECT_EQ(nr_pages(child), usize{0}, "and the child still holds no page of its own");

        // The parent offset: the child's page 0 is the parent's page 1, and its
        // limit cuts it off after two pages.
        Node shifted;
        EXPECT_TRUE(make_child(parent, 1, 2, 3, false, shifted), "a child at a parent offset");
        EXPECT_TRUE(reads_lenders_page(shifted, 0, p1), "its page 0 is the parent's page 1");
        EXPECT_TRUE(reads_zero_page(shifted, 1), "its page 1 is the parent's hole, so zero");
        EXPECT_TRUE(reads_zero_page(shifted, 2), "and its page 2 is past its limit");

        // A limit the caller did not check: longer than the child and than what
        // the parent has from that offset. It is clamped, not refused.
        Node clamped;
        EXPECT_TRUE(make_child(parent, 1, 100, 8, false, clamped),
                    "a child with a limit longer than either side is made");
        EXPECT_TRUE(reads_lenders_page(clamped, 0, p1) && reads_zero_page(clamped, 7),
                    "and reads as if the limit had been clamped");

        // A misaligned argument is refused.
        Node refused;
        EXPECT_TRUE(VmCowPages::create_child(parent, 1, PAGE_SIZE, PAGE_SIZE,
                                             VmCowPages::Flags::None, &refused) == Status::InvArgs,
                    "an offset that is not page aligned is refused");

        // A chain: the grandchild's offset and limit compose with its parent's.
        Node grandchild;
        EXPECT_TRUE(make_child(child, 0, 5, 5, false, grandchild), "a child of the child is made");
        EXPECT_TRUE(&grandchild->lock() != &parent->lock(),
                    "and it is in the same tree, with the same lock");
        EXPECT_TRUE(reads_lenders_page(grandchild, 0, p0) && reads_lenders_page(grandchild, 1, p1),
                    "it reads the pages two hops up");
        EXPECT_TRUE(reads_zero_page(grandchild, 3),
                    "the middle node's limit stops the walk: page 3 is past the child's limit");
        Node offset_chain;
        EXPECT_TRUE(make_child(shifted, 0, 2, 2, false, offset_chain),
                    "a child of the shifted child is made");
        EXPECT_TRUE(reads_lenders_page(offset_chain, 0, p1),
                    "its page 0 is the shifted child's page 0, which is the parent's page 1");

        // Two children of one parent see the same page.
        Node sibling;
        EXPECT_TRUE(make_child(parent, 0, 3, 3, false, sibling), "a second child is made");
        EXPECT_TRUE(reads_lenders_page(sibling, 0, p0) && reads_lenders_page(child, 0, p0),
                    "two children of one parent read the same page");

        // A hidden node.
        Node hidden;
        EXPECT_TRUE(make_child(parent, 0, 3, 3, true, hidden) && hidden->is_hidden(),
                    "a hidden child is made");
        EXPECT_TRUE(!child->is_hidden(), "and an ordinary one is not hidden");
        EXPECT_TRUE(lookup(hidden, true, 0).is_err() &&
                        lookup(hidden, true, 0).unwrap_err() == Status::BadState,
                    "a writer is refused by a hidden node, even where it has a page to show");
        EXPECT_TRUE(reads_lenders_page(hidden, 0, p0) && reads_zero_page(hidden, 2),
                    "a hidden node reads through to its parent like any other");
        Node below_hidden;
        EXPECT_TRUE(make_child(hidden, 0, 3, 3, false, below_hidden) &&
                        reads_lenders_page(below_hidden, 1, p1),
                    "and a node below it reads through both");

        // A standalone anonymous node answers a read of a hole with the shared
        // zero page, read-only, committing a real page only when written.
        Node alone;
        EXPECT_TRUE(make(alone, 2), "a node with no relatives is made");
        EXPECT_TRUE(&alone->lock() != &parent->lock(), "and it has a lock of its own");
        auto const hole_read = lookup(alone, false, 1);
        EXPECT_TRUE(hole_read && !hole_read->writable && hole_read->page == mm::get_zero_page() &&
                        nr_pages(alone) == 0,
                    "a read of its hole returns the shared zero page, read-only, allocating none");
        auto const first = lookup(alone, true, 1);
        EXPECT_TRUE(first && first->writable && first->page != mm::get_zero_page() &&
                        nr_pages(alone) == 1 && holds_only(first->page, 0),
                    "a write of its hole commits a zeroed page of its own, writable");
        auto const again = lookup(alone, false, 1);
        EXPECT_TRUE(again && again->page == first->page && again->writable && nr_pages(alone) == 1,
                    "and the next read finds that page");

        // The list of children: each node made under a parent is on its list,
        // and leaves it when it dies.
        Node family;
        Node kid_a;
        Node kid_b;
        Node kid_c;
        EXPECT_TRUE(make(family, 2) && make_child(family, 0, 2, 2, false, kid_a) &&
                        make_child(family, 0, 2, 2, false, kid_b) &&
                        make_child(family, 1, 1, 1, true, kid_c),
                    "a parent and three children are made");
        EXPECT_EQ(nr_children(family), usize{3}, "the parent lists all three");
        EXPECT_EQ(nr_children(kid_a), usize{0}, "and a child with none of its own lists none");
        kid_b = nullptr;
        EXPECT_EQ(nr_children(family), usize{2}, "a child that dies leaves the list");
        Node kid_a_child;
        EXPECT_TRUE(make_child(kid_a, 0, 2, 2, false, kid_a_child), "a child of a child is made");
        EXPECT_TRUE(nr_children(kid_a) == 1 && nr_children(family) == 2,
                    "it is on its own parent's list, not on its grandparent's");
        kid_a = nullptr;
        EXPECT_TRUE(
            nr_children(family) == 2 && reads_zero_page(kid_a_child, 0),
            "a child whose parent handle is dropped stays on the grandparent's list, alive");
        kid_a_child = nullptr;
        EXPECT_EQ(nr_children(family), usize{1},
                  "and leaves it when it dies, taking its parent with it");
        kid_c = nullptr;
        EXPECT_EQ(nr_children(family), usize{0}, "the parent ends up with none");

        // The clone. A node that holds pages is cloned: its pages move into a
        // new hidden node above it, and it and the clone hang under that.
        Node origin;
        EXPECT_TRUE(make(origin, 3), "a node to clone is made");
        auto *const o0 = fill(origin, 0, 0xC0);
        auto *const o1 = fill(origin, 1, 0xC1);
        EXPECT_TRUE(o0 && o1 && pages_in(origin, origin.as_ptr()) == 2,
                    "it holds two pages and a hole");
        Node clone1;
        EXPECT_TRUE(clone_of(origin, 0, 3, clone1) == Status::Ok, "it is cloned");
        auto const *const shared = parent_of(origin);
        EXPECT_TRUE(shared != nullptr && shared->is_hidden() && parent_of(clone1) == shared,
                    "the node and its clone hang under one hidden node");
        EXPECT_TRUE(&clone1->lock() != &origin->lock(), "in one tree, each under its own lock");
        EXPECT_TRUE(pages_in(origin, origin.as_ptr()) == 0 && pages_in(origin, shared) == 2,
                    "the pages moved up into the hidden node, and the node holds none");
        EXPECT_EQ(children_in(origin, shared), usize{2}, "which lists the node and the clone");
        EXPECT_TRUE(o0->as<mm::page::VmmBody>().share_count == 1 &&
                        o1->as<mm::page::VmmBody>().share_count == 1,
                    "each page both of them see has one more viewer");
        EXPECT_TRUE(reads_lenders_page(origin, 0, o0) && reads_lenders_page(clone1, 0, o0) &&
                        reads_lenders_page(clone1, 1, o1) && reads_zero_page(clone1, 2),
                    "both read the same pages, and the hole as zero");
        EXPECT_TRUE(holds_only(o0, 0xC0) && holds_only(o1, 0xC1),
                    "and the bytes are what was written before the clone");

        // A second clone of the same node finds it holds nothing and hangs
        // under the same hidden node: no new one, and no chain.
        Node clone2;
        EXPECT_TRUE(clone_of(origin, 0, 3, clone2) == Status::Ok, "it is cloned again");
        EXPECT_TRUE(parent_of(clone2) == shared && parent_of(origin) == shared &&
                        children_in(origin, shared) == 3 && pages_in(origin, shared) == 2,
                    "the second clone hangs under the same hidden node");
        EXPECT_TRUE(o0->as<mm::page::VmmBody>().share_count == 2 &&
                        o1->as<mm::page::VmmBody>().share_count == 2,
                    "and the pages have one more viewer again");

        // A window: only the page it can see gains a viewer.
        Node window;
        EXPECT_TRUE(clone_of(origin, 1, 1, window) == Status::Ok, "a one-page window is cloned");
        EXPECT_TRUE(reads_lenders_page(window, 0, o1) &&
                        o0->as<mm::page::VmmBody>().share_count == 2 &&
                        o1->as<mm::page::VmmBody>().share_count == 3,
                    "its page 0 is the node's page 1, and only that page gained a viewer");

        // A window longer than the node: the rest reads as zero.
        Node longer;
        EXPECT_TRUE(clone_of(origin, 0, 5, longer) == Status::Ok, "a clone longer than the node");
        EXPECT_TRUE(reads_lenders_page(longer, 1, o1) && reads_zero_page(longer, 2) &&
                        reads_zero_page(longer, 4) &&
                        o0->as<mm::page::VmmBody>().share_count == 3 &&
                        o1->as<mm::page::VmmBody>().share_count == 4,
                    "reads the node, then zero past its end");

        // A clone of a clone: the clone holds nothing, so this one hangs there too.
        Node of_clone;
        EXPECT_TRUE(clone_of(clone1, 0, 3, of_clone) == Status::Ok, "a clone of a clone");
        EXPECT_TRUE(parent_of(of_clone) == shared && children_in(origin, shared) == 6 &&
                        reads_lenders_page(of_clone, 0, o0),
                    "hangs under the same hidden node, six nodes under it now");

        // Refused.
        Node refused_clone;
        EXPECT_TRUE(clone_of(origin, 0, 1, refused_clone) == Status::Ok && refused_clone,
                    "a clone is made for the refusals");
        Node refused_hidden;
        Node hidden_source;
        EXPECT_TRUE(make(hidden_source, 1) &&
                        make_child(hidden_source, 0, 1, 1, true, refused_hidden),
                    "a hidden node is made");
        EXPECT_TRUE(clone_of(refused_hidden, 0, 1, refused_clone) == Status::BadState,
                    "a hidden node cannot be cloned");
        {
            Node misaligned;
            EXPECT_TRUE(clone_raw(origin, 1, PAGE_SIZE, misaligned) == Status::InvArgs,
                        "an offset that is not page aligned is refused");
            EXPECT_TRUE(clone_raw(origin, 0, 1, misaligned) == Status::InvArgs,
                        "and so is a size that is not");
        }

        // A clone of a node with nothing at all still gets a hidden node above,
        // because what the node writes later must not reach the clone.
        Node blank;
        Node blank_clone;
        EXPECT_TRUE(make(blank, 2) && clone_of(blank, 0, 2, blank_clone) == Status::Ok,
                    "a node with no pages is cloned");
        auto const *const blank_hidden = parent_of(blank);
        EXPECT_TRUE(blank_hidden != nullptr && blank_hidden->is_hidden() &&
                        parent_of(blank_clone) == blank_hidden &&
                        pages_in(blank, blank_hidden) == 0 &&
                        children_in(blank, blank_hidden) == 2 && reads_zero_page(blank, 0) &&
                        reads_zero_page(blank_clone, 1),
                    "it gets one, empty, and both read zero");

        // The write. A node that writes a page it sees only through the hidden
        // node above it gets a page of its own: a copy while someone else still
        // sees the page, the page itself when it is the last.
        Node w_origin;
        EXPECT_TRUE(make(w_origin, 3), "a node to write through is made");
        auto *const w0 = fill(w_origin, 0, 0xD0);
        auto *const w1 = fill(w_origin, 1, 0xD1);
        Node w_a;
        Node w_b;
        EXPECT_TRUE(w0 && w1 && clone_of(w_origin, 0, 3, w_a) == Status::Ok &&
                        clone_of(w_origin, 0, 3, w_b) == Status::Ok,
                    "it holds two pages and has two clones");
        auto const *const w_hidden = parent_of(w_origin);
        EXPECT_TRUE(w_hidden != nullptr && pages_in(w_origin, w_hidden) == 2 &&
                        w0->as<mm::page::VmmBody>().share_count == 2 &&
                        w1->as<mm::page::VmmBody>().share_count == 2,
                    "three nodes see each page, so each has a count of two");

        // The first writer of a page others still see gets a copy.
        auto const wrote_a = lookup(w_a, true, 0);
        EXPECT_TRUE(wrote_a && wrote_a->writable && wrote_a->page != w0 &&
                        holds_only(wrote_a->page, 0xD0) && nr_pages(w_a) == 1 &&
                        w0->as<mm::page::VmmBody>().share_count == 1 &&
                        pages_in(w_origin, w_hidden) == 2,
                    "the first writer of a shared page gets a copy of it, and the page stays");
        std::memset(bytes_of(wrote_a->page), 0xEE, PAGE_SIZE);
        EXPECT_TRUE(holds_only(w0, 0xD0) && reads_lenders_page(w_b, 0, w0) &&
                        reads_lenders_page(w_origin, 0, w0),
                    "what it writes does not reach the page the others read");
        auto const again_a = lookup(w_a, false, 0);
        EXPECT_TRUE(again_a && again_a->page == wrote_a->page && again_a->writable &&
                        holds_only(again_a->page, 0xEE),
                    "and it reads its own page afterwards, writable");

        // The second writer forks as well: one other viewer is still there.
        auto const wrote_b = lookup(w_b, true, 0);
        EXPECT_TRUE(wrote_b && wrote_b->page != w0 && wrote_b->page != wrote_a->page &&
                        holds_only(wrote_b->page, 0xD0) &&
                        w0->as<mm::page::VmmBody>().share_count == 0 &&
                        pages_in(w_origin, w_hidden) == 2,
                    "the second writer forks too, and the count is now zero");

        // The last node that sees the page takes it: nothing is copied.
        auto const wrote_o = lookup(w_origin, true, 0);
        EXPECT_TRUE(wrote_o && wrote_o->page == w0 && wrote_o->writable &&
                        pages_in(w_origin, w_hidden) == 1 && nr_pages(w_origin) == 1 &&
                        holds_only(w0, 0xD0),
                    "the last node that sees a page takes the page itself, and the hidden node "
                    "lets go of it");

        // The other order, on page 1: two forks and then the take.
        auto const o1w = lookup(w_origin, true, 1);
        auto const a1w = lookup(w_a, true, 1);
        auto const b1w = lookup(w_b, true, 1);
        EXPECT_TRUE(o1w && a1w && b1w && o1w->page != w1 && a1w->page != w1 && b1w->page == w1 &&
                        w1->as<mm::page::VmmBody>().share_count == 0 &&
                        pages_in(w_origin, w_hidden) == 0 && holds_only(o1w->page, 0xD1) &&
                        holds_only(a1w->page, 0xD1) && holds_only(w1, 0xD1),
                    "whoever writes last takes the page, whichever node that is");

        // A hole, and the zero tail, are allocated, not copied.
        auto const hole = lookup(w_a, true, 2);
        EXPECT_TRUE(hole && hole->writable && hole->page != mm::get_zero_page() &&
                        holds_only(hole->page, 0) && nr_pages(w_a) == 3,
                    "a write to a hole gets a zeroed page of its own");
        auto const tail = lookup(longer, true, 4);
        EXPECT_TRUE(tail && tail->writable && tail->page != mm::get_zero_page() &&
                        holds_only(tail->page, 0) && nr_pages(longer) == 1,
                    "and so does a write past the end of what the clone can see");

        // A page a node that is not hidden holds is only ever copied.
        auto const before_pages = nr_pages(parent);
        auto const under_plain = lookup(child, true, 0);
        EXPECT_TRUE(
            under_plain && under_plain->page != p0 && holds_only(under_plain->page, 0xA0) &&
                nr_pages(parent) == before_pages && p0->as<mm::page::VmmBody>().share_count == 0 &&
                nr_pages(child) == 1,
            "a page held by a node that is not hidden is copied, never taken, and its count "
            "is left alone");

        // Two windows of one node that do not overlap: two programs' segments of
        // one boot image. They hang under one hidden node and share nothing but
        // the lock; what each reads, writes and counts is its own.
        Node image;
        EXPECT_TRUE(make(image, 6), "a six-page image is made");
        VmPage *img[6] = {};
        for (usize i = 0; i < 6; ++i) {
            img[i] = fill(image, i, static_cast<u8>(0x30 + i));
        }
        Node seg_x;
        Node seg_y;
        EXPECT_TRUE(img[5] != nullptr && clone_of(image, 1, 2, seg_x) == Status::Ok &&
                        clone_of(image, 4, 2, seg_y) == Status::Ok,
                    "two windows of it, pages 1-2 and 4-5, are cloned");
        auto const *const image_hidden = parent_of(image);
        EXPECT_TRUE(image_hidden != nullptr && parent_of(seg_x) == image_hidden &&
                        parent_of(seg_y) == image_hidden && children_in(image, image_hidden) == 3 &&
                        pages_in(image, image_hidden) == 6,
                    "both hang under the one hidden node, which holds all six pages");
        EXPECT_TRUE(img[0]->as<mm::page::VmmBody>().share_count == 0 &&
                        img[1]->as<mm::page::VmmBody>().share_count == 1 &&
                        img[2]->as<mm::page::VmmBody>().share_count == 1 &&
                        img[3]->as<mm::page::VmmBody>().share_count == 0 &&
                        img[4]->as<mm::page::VmmBody>().share_count == 1 &&
                        img[5]->as<mm::page::VmmBody>().share_count == 1,
                    "each window's pages have one more viewer, and the pages in neither have none");
        EXPECT_TRUE(reads_lenders_page(seg_x, 0, img[1]) && reads_lenders_page(seg_x, 1, img[2]) &&
                        reads_lenders_page(seg_y, 0, img[4]) &&
                        reads_lenders_page(seg_y, 1, img[5]),
                    "each window reads its own pages of the image");

        // A write in one window does not touch the other's pages or counts.
        auto const x_wrote = lookup(seg_x, true, 0);
        EXPECT_TRUE(x_wrote && x_wrote->page != img[1] && holds_only(x_wrote->page, 0x31) &&
                        img[1]->as<mm::page::VmmBody>().share_count == 0 &&
                        img[4]->as<mm::page::VmmBody>().share_count == 1 &&
                        img[5]->as<mm::page::VmmBody>().share_count == 1 &&
                        reads_lenders_page(seg_y, 0, img[4]),
                    "a write in the first window forks its page and leaves the second's alone");
        auto const y_wrote = lookup(seg_y, true, 1);
        EXPECT_TRUE(y_wrote && y_wrote->page != img[5] && holds_only(y_wrote->page, 0x35) &&
                        img[5]->as<mm::page::VmmBody>().share_count == 0 &&
                        img[2]->as<mm::page::VmmBody>().share_count == 1 &&
                        reads_lenders_page(seg_x, 1, img[2]),
                    "and a write in the second forks its page and leaves the first's alone");

        // The image itself sees every page, so once a window has left a page
        // the image is the last to see it, and takes it; the pages no window
        // saw, it takes at once.
        auto const image_1 = lookup(image, true, 1);
        auto const image_0 = lookup(image, true, 0);
        auto const image_3 = lookup(image, true, 3);
        EXPECT_TRUE(image_1 && image_0 && image_3 && image_1->page == img[1] &&
                        image_0->page == img[0] && image_3->page == img[3] &&
                        pages_in(image, image_hidden) == 3 &&
                        img[2]->as<mm::page::VmmBody>().share_count == 1 &&
                        img[4]->as<mm::page::VmmBody>().share_count == 1,
                    "the image takes the pages nobody else still sees, and the rest stay shared");
        EXPECT_TRUE(holds_only(img[0], 0x30) && holds_only(img[1], 0x31) &&
                        holds_only(img[3], 0x33) && reads_lenders_page(seg_x, 1, img[2]) &&
                        reads_lenders_page(seg_y, 0, img[4]),
                    "and the windows still read the pages that stayed");

        // Death. A leaf that dies is one viewer fewer of what it sees: a page it
        // was the last to see is freed, and the count of any other drops. A hidden
        // node left with one child is merged into it.
        Node dsrc;
        EXPECT_TRUE(make(dsrc, 3), "a node for the death checks is made");
        auto *const d0 = fill(dsrc, 0, 0x50);
        auto *const d1 = fill(dsrc, 1, 0x51);
        Node da;
        Node db;
        EXPECT_TRUE(d0 && d1 && clone_of(dsrc, 0, 3, da) == Status::Ok &&
                        clone_of(dsrc, 0, 3, db) == Status::Ok,
                    "it has two pages and two clones");
        auto const *const d_hidden = parent_of(dsrc);
        EXPECT_TRUE(d_hidden != nullptr && d0->as<mm::page::VmmBody>().share_count == 2 &&
                        d1->as<mm::page::VmmBody>().share_count == 2 &&
                        children_in(dsrc, d_hidden) == 3,
                    "three nodes see each page");
        da = nullptr;
        EXPECT_TRUE(d0->as<mm::page::VmmBody>().share_count == 1 &&
                        d1->as<mm::page::VmmBody>().share_count == 1 &&
                        children_in(dsrc, d_hidden) == 2 && pages_in(dsrc, d_hidden) == 2 &&
                        parent_of(dsrc) == d_hidden,
                    "one clone dies: each page has one viewer fewer, and the hidden node, with two "
                    "children left, stays");
        db = nullptr;
        EXPECT_TRUE(parent_of(dsrc) == nullptr && nr_pages(dsrc) == 2 &&
                        d0->as<mm::page::VmmBody>().share_count == 0 &&
                        d1->as<mm::page::VmmBody>().share_count == 0,
                    "the other dies: the hidden node is merged away and the node that is left has "
                    "no parent");
        auto const d_own = lookup(dsrc, false, 0);
        EXPECT_TRUE(d_own && d_own->page == d0 && d_own->writable && holds_only(d0, 0x50) &&
                        holds_only(d1, 0x51),
                    "and it holds the very pages, writable, not copies");

        // The last viewer of a page frees it, and the hidden node stays while others remain.
        Node ea;
        Node eb;
        Node esrc;
        EXPECT_TRUE(make(esrc, 2), "a node for the last-viewer checks is made");
        auto *const e0 = fill(esrc, 0, 0x54);
        EXPECT_TRUE(e0 && clone_of(esrc, 0, 2, ea) == Status::Ok &&
                        clone_of(esrc, 0, 2, eb) == Status::Ok,
                    "it has a page and two clones");
        auto const *const e_hidden = parent_of(esrc);
        auto const e_src_wrote = lookup(esrc, true, 0);
        auto const e_a_wrote = lookup(ea, true, 0);
        EXPECT_TRUE(e_src_wrote && e_a_wrote && e_src_wrote->page != e0 && e_a_wrote->page != e0 &&
                        e0->as<mm::page::VmmBody>().share_count == 0 &&
                        pages_in(esrc, e_hidden) == 1,
                    "the other two write it, and only the last clone still sees the page in the "
                    "hidden node");
        eb = nullptr;
        EXPECT_TRUE(pages_in(esrc, e_hidden) == 0 && children_in(esrc, e_hidden) == 2 &&
                        parent_of(esrc) == e_hidden,
                    "the last viewer dies: the page is freed, and the hidden node stays for the "
                    "two that are left");

        // The source dies first, and the window it was cloned for is all that is kept.
        Node fsrc;
        Node fwin;
        EXPECT_TRUE(make(fsrc, 4), "a node for the source-dies checks is made");
        VmPage *f[4] = {};
        for (usize i = 0; i < 4; ++i) {
            f[i] = fill(fsrc, i, static_cast<u8>(0x70 + i));
        }
        EXPECT_TRUE(f[3] != nullptr && clone_of(fsrc, 1, 1, fwin) == Status::Ok,
                    "a one-page window of it is cloned");
        fsrc = nullptr;
        auto const f_own = lookup(fwin, false, 0);
        EXPECT_TRUE(
            parent_of(fwin) == nullptr && nr_pages(fwin) == 1 && f_own && f_own->page == f[1] &&
                f_own->writable && holds_only(f[1], 0x71),
            "the source dies: the window is left with its page, moved and not copied, and no "
            "parent");

        // A merge composes the offsets and limits, and leaves the counts as they were.
        Node rsrc;
        EXPECT_TRUE(make(rsrc, 4), "a node for the merge checks is made");
        VmPage *r[4] = {};
        for (usize i = 0; i < 4; ++i) {
            r[i] = fill(rsrc, i, static_cast<u8>(0x60 + i));
        }
        Node rc1;
        EXPECT_TRUE(r[3] != nullptr && clone_of(rsrc, 1, 2, rc1) == Status::Ok,
                    "a two-page window of it, at page 1, is cloned");
        auto const *const r_top = parent_of(rsrc);
        auto const rc1_wrote = lookup(rc1, true, 0);
        Node rc2;
        EXPECT_TRUE(rc1_wrote && clone_of(rc1, 0, 2, rc2) == Status::Ok,
                    "the window writes its page 0 and is cloned in turn");
        auto const *const r_mid = parent_of(rc1);
        EXPECT_TRUE(r_mid != nullptr && r_mid != r_top && parent_of(rc2) == r_mid &&
                        parent_of_node(rsrc, r_mid) == r_top &&
                        rc1_wrote->page->as<mm::page::VmmBody>().share_count == 1 &&
                        r[2]->as<mm::page::VmmBody>().share_count == 2,
                    "the clone of a node that holds a page gets a hidden node of its own, below "
                    "the first, and counts the pages it sees");
        rc2 = nullptr;
        EXPECT_TRUE(parent_of(rc1) == r_top && children_in(rsrc, r_top) == 2 &&
                        rc1_wrote->page->as<mm::page::VmmBody>().share_count == 0 &&
                        r[2]->as<mm::page::VmmBody>().share_count == 1 && nr_pages(rc1) == 1,
                    "the clone dies: the hidden node between is merged away, and the window hangs "
                    "under the first again with the counts left as if it had never been");
        auto const rc1_own = lookup(rc1, false, 0);
        EXPECT_TRUE(rc1_own && rc1_own->page == rc1_wrote->page && rc1_own->writable &&
                        holds_only(rc1_own->page, 0x61) && reads_lenders_page(rc1, 1, r[2]),
                    "and the window still reads its own page, and the page above it that the "
                    "composed offset points to");

        // The new hidden node takes the node's place on its parent's list.
        Node top;
        Node under_top;
        Node under_top_clone;
        EXPECT_TRUE(make(top, 2) && make_child(top, 0, 2, 2, false, under_top) &&
                        children_in(top, top.as_ptr()) == 1,
                    "a node under a parent is made");
        EXPECT_TRUE(clone_of(under_top, 0, 2, under_top_clone) == Status::Ok, "and cloned");
        auto const *const between = parent_of(under_top);
        EXPECT_TRUE(between != nullptr && between->is_hidden() &&
                        parent_of(under_top_clone) == between &&
                        children_in(top, top.as_ptr()) == 1 && children_in(top, between) == 2,
                    "the hidden node stands between them, and the parent still lists one child");

        // The hidden node and its pages outlive every handle but one.
        origin = nullptr;
        clone1 = nullptr;
        clone2 = nullptr;
        window = nullptr;
        of_clone = nullptr;
        EXPECT_TRUE(reads_lenders_page(longer, 0, o0) && reads_lenders_page(longer, 1, o1) &&
                        holds_only(o0, 0xC0),
                    "with every other handle dropped the last clone still reads the pages");

        // The last handle to the parent goes; the children keep the tree.
        Node orphan_parent;
        Node orphan;
        auto const made =
            make(orphan_parent, 1) && make_child(orphan_parent, 0, 1, 1, false, orphan);
        EXPECT_TRUE(made, "a parent and its child are made for the last check");
        if (made) {
            auto *const kept = fill(orphan_parent, 0, 0xB0);
            auto *const lock = &orphan->lock();
            orphan_parent = nullptr;
            EXPECT_TRUE(kept != nullptr && &orphan->lock() == lock &&
                            reads_lenders_page(orphan, 0, kept) && holds_only(kept, 0xB0),
                        "a child whose parent handle is dropped still reads it, and still has its "
                        "lock");
        }

        check_remove_write();
        check_narrowing_protect();
        check_widen_reads_entry_again();
        check_shared_views();
        check_slice_bounds();
#if MM_TEST_ALLOC_FAILURE
        check_eager_creation_failure();
        check_clone_allocation_failures();
        check_merge_allocation_failure();
#endif
        check_clone_of_mapped_object();
        check_zero_markers();
        check_create_clone();
        check_mapped_clone();
        check_committed_clone_mapping();
        check_map_options();
        check_take_from_clone();
        check_shootdown();
        check_kernel_shootdown();

        // Standalone and post-clone-merge read faults map the shared zero page
        // read-only with 0 committed frames, and both direct VMO writes and
        // subsequent write faults invalidate stale ZERO_PAGE entries cleanly.
        {
            ustl::Arc<mm::VmAspace> aspace;
            ustl::Arc<mm::VmObjectPaged> vmo;
            auto const ready = mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                                    mm::VmasKind::User, mm::VmasFlags::None,
                                                    "vmosnapshot.zero", &aspace) == Status::Ok &&
                               mm::VmObjectPaged::create(mm::ALLOC_USER, 3 * PAGE_SIZE,
                                                         mm::VmoFlags::Lazy, &vmo) == Status::Ok;
            EXPECT_TRUE(ready, "zero-page read-fault test space and VMO are created");
            if (ready) {
                auto *const previous = attach(aspace.as_ptr_mut());
                auto root = aspace->root_vma();
                auto const rw =
                    mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
                auto const perms = mm::VmaFlags::PermMask | mm::VmaFlags::CanMapSpecific;
                constexpr auto MAP_A = USER_ASPACE_BASE + 0x200'0000;
                constexpr auto MAP_B = MAP_A + 8 * PAGE_SIZE;
                auto map_a = root->map_vmo(MAP_A, 3 * PAGE_SIZE, 0, rw, perms, vmo,
                                           mm::MapOptions::Lazy, "zero.a");
                auto map_b = root->map_vmo(MAP_B, 3 * PAGE_SIZE, 0, rw, perms, vmo,
                                           mm::MapOptions::Lazy, "zero.b");
                EXPECT_TRUE(map_a.is_ok() && map_b.is_ok(), "two RW mappings of the lazy VMO");
                if (map_a.is_ok() && map_b.is_ok()) {
                    auto const zero_pa = mm::frame_to_phys(mm::get_zero_page());

                    // 1. Read fault on page 0 in both mappings installs ZERO_PAGE read-only.
                    auto const rf0 =
                        aspace->soft_fault(MAP_A, mm::VmFault::Cause::Absent) == Status::Ok &&
                        aspace->soft_fault(MAP_B, mm::VmFault::Cause::Absent) == Status::Ok;
                    EXPECT_TRUE(rf0 && entry_pa(aspace, MAP_A) == zero_pa &&
                                    entry_pa(aspace, MAP_B) == zero_pa &&
                                    !is_writable(aspace, MAP_A) && !is_writable(aspace, MAP_B) &&
                                    vmo->committed_pages(0, 3 * PAGE_SIZE) == 0,
                                "read faults on a standalone hole map ZERO_PAGE read-only with 0 "
                                "committed pages");

                    // 2. Direct vmo->write() into page 0 unmaps both stale ZERO_PAGE PTEs.
                    EXPECT_TRUE(
                        poke(vmo, 0, 0x77aa'1234) && !is_readable(aspace, MAP_A) &&
                            !is_readable(aspace, MAP_B) &&
                            aspace->soft_fault(MAP_B, mm::VmFault::Cause::Absent) == Status::Ok &&
                            entry_pa(aspace, MAP_B) != zero_pa && peek(vmo, 0) == 0x77aa'1234,
                        "vmo->write() invalidates stale ZERO_PAGE entries across mappings");

                    // 3. Read fault then write fault on page 1 upgrades to an owned writable page.
                    auto const rf1 = aspace->soft_fault(MAP_A + PAGE_SIZE,
                                                        mm::VmFault::Cause::Absent) == Status::Ok &&
                                     aspace->soft_fault(MAP_B + PAGE_SIZE,
                                                        mm::VmFault::Cause::Absent) == Status::Ok;
                    auto const wf1 =
                        rf1 && aspace->soft_fault(MAP_A + PAGE_SIZE, mm::VmFault::Cause::Write) ==
                                   Status::Ok;
                    EXPECT_TRUE(wf1 && is_writable(aspace, MAP_A + PAGE_SIZE) &&
                                    entry_pa(aspace, MAP_A + PAGE_SIZE) != zero_pa &&
                                    !is_readable(aspace, MAP_B + PAGE_SIZE) &&
                                    vmo->committed_pages(0, 3 * PAGE_SIZE) == 2,
                                "write fault upgrades ZERO_PAGE to an owned writable frame and "
                                "invalidates peer mappings");

                    // 4. Clone, read-fault hole on page 2 while m_parent != null, drop clone
                    //    (merging hidden parent away so m_parent returns to null), then vmo->write().
                    ustl::Arc<mm::VmObjectPaged> temp_clone;
                    auto const cloned =
                        vmo->create_clone(0, 3 * PAGE_SIZE, &temp_clone) == Status::Ok;
                    auto const rf2 = cloned &&
                                     aspace->soft_fault(MAP_A + 2 * PAGE_SIZE,
                                                        mm::VmFault::Cause::Absent) == Status::Ok &&
                                     entry_pa(aspace, MAP_A + 2 * PAGE_SIZE) == zero_pa;
                    temp_clone = {};
                    EXPECT_TRUE(rf2 && poke(vmo, 2, 0x99bb'5678) &&
                                    !is_readable(aspace, MAP_A + 2 * PAGE_SIZE) &&
                                    peek(vmo, 2) == 0x99bb'5678,
                                "ZERO_PAGE mapped before clone teardown merge is still unmapped on "
                                "vmo->write()");
                }
                attach(previous);
                EXPECT_TRUE(aspace->destroy() == Status::Ok,
                            "zero-page read-fault test space is destroyed");
            }
        }
    }

    KTEST(VmoSnapshot, ANodeDiesWithItsLastView) {
        constexpr u32 ORIGINAL = 0x5AFE'0001;
        ustl::Arc<mm::VmObjectPaged> vmo;
        ASSERT_TRUE(mm::VmObjectPaged::create(mm::ALLOC_USER, PAGE_SIZE, mm::VmoFlags::Lazy,
                                              &vmo) == Status::Ok &&
                        poke(vmo, 0, ORIGINAL),
                    "a VMO with one page");
        ustl::Arc<mm::VmObjectPaged> clone;
        ASSERT_TRUE(vmo->create_clone(0, PAGE_SIZE, &clone) == Status::Ok && clone,
                    "and a clone of it");

        // The reference held here keeps the node's memory, not the node.
        Node pages = vmo->cow_pages();
        Node survivor = clone->cow_pages();
        vmo = {};
        EXPECT_TRUE(is_dead(pages) && nr_pages(pages) == 0,
                    "the node died with its view and holds nothing");
        EXPECT_TRUE(parent_of(pages) == nullptr, "and has let go of its parent");
        EXPECT_TRUE(parent_of(survivor) == nullptr && !is_dead(survivor),
                    "the hidden node, left with one child, was merged into it");
        EXPECT_EQ(peek(clone, 0), ORIGINAL, "which still reads the page");
    }
} // namespace
} // namespace ours
