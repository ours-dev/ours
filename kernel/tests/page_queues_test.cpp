/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// PageQueues.FilesPagesByKindAndAgesThem: every page a VMO holds is filed on
// its node's page queue for its kind, with a backlink to the node that holds
// it, and taken off when it leaves (.agents/tasks/archive/2610/page-reclaim, step 1).
//
//   - a page written into a hole of an anonymous VMO is anonymous zero-fork,
//     owned by the VMO's node at its index;
//   - cloned, the page moves to the hidden node and keeps its kind; written
//     by the clone, the clone's copy is anonymous and the clone's; written by
//     the original, which is then its last viewer, the page is the original's
//     again;
//   - a pinned VMO's pages are pinned;
//   - pages a page source supplied are reclaimable, owned by the VMO's node;
//   - once every VMO here is gone, no page it filed is still on a queue.
//
// And that they age (step 2):
//
//   - the node's aging thread rotates the ring within a period;
//   - a supplied page is in the newest generation, two rotations make it two
//     generations old, and a read through the VMO makes it the newest again;
//   - mapped into a user address space, a page read only through the mapping
//     is a generation younger after a rotation than one not read: the harvest
//     of the accessed bit (step 3), and its shootdown, without which the read
//     hits the TLB and sets no bit.
//
// Why an in-kernel test: the queues are the real nodes', filled by the real
// VMO paths.
#include <ours/arch/aspace_layout.hpp>
#include <ours/boot/options.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/page_queues.hpp>
#include <ours/mm/page_request.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_node.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/priv/alloc_failure.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_cow_pages.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vm_page_splice_list.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <array>
#include <span>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    using Kind = mm::PageQueues::PageKind;
    constexpr u64 P = PAGE_SIZE;

    /// The page |vmo| sees at |offset|, and what its descriptor says about it.
    struct Filed {
        mm::VmPage *page = nullptr;
        Kind kind = Kind::None;
        void *owner = nullptr;
        PgOff index = 0;
    };

    // The analysis cannot tie `node->lock()` to the lock the cursor requires:
    // two expressions through Arc::operator->(). It is held from the guard to
    // the end, and the descriptor is read under it, as the queues require.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto filed_at(mm::VmObjectPaged &vmo, u64 const offset) -> Filed {
        auto &node = const_cast<ustl::Arc<mm::VmCowPages> &>(vmo.cow_pages());
        Guard guard{node->lock(), node->lock_order()};
        auto cursor = node->lookup_cursor_locked(offset, P);
        // Looking is not using: the checks read a page's age after this.
        cursor.disable_mark_accessed();
        auto const found = cursor.maybe_page();
        if (found.is_none()) {
            return {};
        }
        auto *const page = found.value().page;
        auto const &vmm = page->as<mm::page::VmmBody>();
        return {.page = page,
                .kind = mm::find_node(page->nid())->page_queues().kind_of(*page),
                .owner = vmm.owner,
                .index = vmm.pgoff};
    }

    /// The node |vmo| sees its pages through, to compare a backlink with.
    auto node_of(mm::VmObjectPaged &vmo) -> void const * {
        return vmo.cow_pages().as_ptr();
    }

    /// The pages the checks saw filed, to ask once their VMOs are gone whether
    /// they left the queues. Asked of these pages and not of the queues'
    /// counts: a queue is its whole node's, every kernel stack and vmalloc
    /// area a pinned VMO on it, made and destroyed by threads this test knows
    /// nothing of.
    class FiledPages {
      public:
        /// filed_at(), remembered when there is a page.
        auto at(mm::VmObjectPaged &vmo, u64 const offset) -> Filed {
            auto const filed = filed_at(vmo, offset);
            if (filed.page) {
                ASSERT(m_count < m_pages.size(), "no room to remember another page");
                m_pages[m_count++] = filed;
            }
            return filed;
        }

        /// How many are still on a queue as they were seen: the same owner,
        /// index and kind. A frame freed and filed again differs in one of
        /// them unless a later VMO took the same node, frame and place, so
        /// ask before making another VMO.
        [[nodiscard]]
        auto still_queued() const -> usize {
            usize queued = 0;
            for (auto const &filed: std::span{m_pages}.first(m_count)) {
                auto const *const vmm = filed.page->try_as<mm::page::VmmBody>();
                if (vmm && vmm->owner == filed.owner && vmm->pgoff == filed.index &&
                    mm::find_node(filed.page->nid())->page_queues().kind_of(*filed.page) ==
                        filed.kind) {
                    queued += 1;
                }
            }
            return queued;
        }

      private:
        std::array<Filed, 32> m_pages{};
        usize m_count = 0;
    };

    auto write_word(mm::VmObjectPaged &vmo, u64 const offset, u64 const value) -> bool {
        return vmo.write(&value, offset, sizeof(value)) == Status::Ok;
    }

    auto check_anonymous(FiledPages &filings) -> void {
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (mm::VmObjectPaged::create(mm::ALLOC_USER_VMO, 4 * P, mm::VmoFlags::Lazy, &vmo) !=
            Status::Ok) {
            FAIL("allocate an anonymous VMO");
        }
        auto const written = write_word(*vmo, P, 0x0123'4567'89ab'cdef);
        auto const first = filings.at(*vmo, P);
        EXPECT_TRUE(written && first.page && first.kind == Kind::AnonymousZeroFork &&
                        first.owner == node_of(*vmo) && first.index == 1,
                    "a page written into a hole is anonymous zero-fork, the VMO's, at its index");

        ustl::Arc<mm::VmObjectPaged> clone;
        auto const cloned = vmo->create_clone(0, 4 * P, &clone) == Status::Ok;
        auto const hidden = filings.at(*vmo, P);
        EXPECT_TRUE(cloned && hidden.page == first.page && hidden.kind == Kind::AnonymousZeroFork &&
                        hidden.owner != node_of(*vmo) && hidden.owner != nullptr &&
                        hidden.index == 1,
                    "cloned, the page moves to the hidden node and keeps its kind");

        auto const clone_wrote = cloned && write_word(*clone, P, 0x5eed);
        auto const copy = filings.at(*clone, P);
        EXPECT_TRUE(clone_wrote && copy.page && copy.page != first.page &&
                        copy.kind == Kind::Anonymous && copy.owner == node_of(*clone) &&
                        copy.index == 1,
                    "the clone's copy of the page is anonymous and the clone's");

        auto const original_wrote = write_word(*vmo, P, 0xfeed);
        auto const taken = filings.at(*vmo, P);
        EXPECT_TRUE(original_wrote && taken.page == first.page &&
                        taken.kind == Kind::AnonymousZeroFork && taken.owner == node_of(*vmo) &&
                        taken.index == 1,
                    "the last viewer takes the hidden node's page, which is its own again");
    }

    auto check_pinned(FiledPages &filings) -> void {
        ustl::Arc<mm::VmObjectPaged> vmo;
        auto const made = mm::VmObjectPaged::create(mm::ALLOC_KERNEL, 2 * P, mm::VmoFlags::Pinned,
                                                    &vmo) == Status::Ok;
        auto page = Filed{};
        if (made) {
            page = filings.at(*vmo, P);
        }
        EXPECT_TRUE(made && page.page && page.kind == Kind::Pinned && page.owner == node_of(*vmo) &&
                        page.index == 1,
                    "a pinned VMO's pages are pinned");
    }

    /// A provider nobody asks: the test supplies the pages itself.
    class SilentProvider final: public mm::PageProvider {
        auto send_async_request(mm::PageRequest *) -> void override {}
        auto clear_async_request(mm::PageRequest *) -> void override {}
        auto swap_async_request(mm::PageRequest *, mm::PageRequest *) -> void override {}
        auto wait_on_event(sync::Event *, task::Interruptible) -> Status override {
            return Status::TimeOut;
        }
        auto on_detach() -> void override {}
        auto on_close() -> void override {}
    };

    /// A VMO of |num_pages| pages whose content comes from a page source nobody
    /// asks, all supplied; empty if any of that failed.
    auto supplied_vmo(usize const num_pages = 2) -> ustl::Arc<mm::VmObjectPaged> {
        auto *const provider = new (mm::ALLOC_KERNEL) SilentProvider();
        if (!provider) {
            return {};
        }
        ustl::Arc<mm::PageSource> source;
        ustl::Arc<mm::VmObjectPaged> vmo;
        if (mm::PageSource::create(ustl::Arc<mm::PageProvider>::adopt(provider), &source) !=
                Status::Ok ||
            mm::VmObjectPaged::with_source(source, mm::ALLOC_USER, num_pages * P,
                                           mm::VmoFlags::Lazy, &vmo) != Status::Ok) {
            return {};
        }

        mm::VmPageSpliceList pages(num_pages);
        auto supplied = true;
        for (usize i = 0; supplied && i < num_pages; ++i) {
            auto *const frame =
                mm::alloc_frames(mm::ALLOC_KERNEL | mm::Gaf::Zero).value_or(nullptr);
            if (!frame) {
                supplied = false;
                break;
            }
            auto entry = mm::VmPageOrMarker::page(frame);
            if (pages.append(i, entry) != Status::Ok) {
                mm::free_frames(entry.release_page());
                supplied = false;
            }
        }
        if (supplied) {
            pages.finalize();
        }
        if (!supplied ||
            vmo->supply_pages(0, num_pages * P, &pages,
                              mm::VmObjectPaged::SupplyOptions::Default) != Status::Ok) {
            return {};
        }
        return vmo;
    }

    auto check_reclaimable(FiledPages &filings) -> void {
        auto vmo = supplied_vmo();
        auto page = Filed{};
        if (vmo) {
            page = filings.at(*vmo, P);
        }
        EXPECT_TRUE(vmo && page.page && page.kind == Kind::Reclaimable &&
                        page.owner == node_of(*vmo) && page.index == 1,
                    "a page a page source supplied is reclaimable, the VMO's, at its index");
    }

    auto check_pager_dirty(FiledPages &filings) -> void {
        auto vmo = supplied_vmo();
        if (!vmo) {
            FAIL("allocate a supplied VMO for PagerDirty check");
            return;
        }
        auto const clean = filings.at(*vmo, 0);
        ASSERT_TRUE(clean.page && clean.kind == Kind::Reclaimable,
                    "supplied page starts Reclaimable");
        auto &queues = mm::find_node(clean.page->nid())->page_queues();
        auto const anon_before = queues.count(Kind::Anonymous);
        auto const dirty_before = queues.count(Kind::PagerDirty);

        auto const wrote = write_word(*vmo, 0, 0xd1a7'1234'5678'9abc);
        auto const dirty = filings.at(*vmo, 0);
        EXPECT_TRUE(wrote && dirty.page == clean.page && dirty.kind == Kind::PagerDirty &&
                        dirty.owner == node_of(*vmo) && dirty.index == 0 &&
                        queues.count(Kind::PagerDirty) == dirty_before + 1 &&
                        queues.count(Kind::Anonymous) == anon_before,
                    "dirtying a PageSource page transitions it to PagerDirty rather than "
                    "collapsing to plain Anonymous");
    }

    auto check_aging_thread() -> void {
        // The next rotation is due at most a period after the last one, so
        // waiting a period and a second sees one, whenever the last one was.
        auto const &queues = mm::find_node(0)->page_queues();
        auto const before = queues.rotations();
        auto const period = Seconds(boot::options().page_aging_seconds());
        auto _ = task::Thread::Current::sleep_for(period + Seconds(1), task::Interruptible::No);
        EXPECT_TRUE(queues.rotations() != before, "the aging thread rotates within a period");
    }

#if MM_TEST_ALLOC_FAILURE
    auto check_aging_start_failure() -> void {
        using mm::test::AllocationFailure;
        using mm::test::AllocationSite;
        mm::PageQueues queues;
        for (auto const site: {AllocationSite::Object, AllocationSite::Frame}) {
            AllocationFailure failure(site);
            auto const status = queues.start_aging(Seconds(1));
            ASSERT(status != Status::Ok, "a test queue must not leave a live aging thread");
            EXPECT_TRUE(status == Status::OutOfMem && failure.triggered(),
                        "starting an aging thread can be retried after allocation failure");
        }
    }
#endif

    auto check_aging(FiledPages &filings) -> void {
        // Every node rotated first, before the pages are supplied: that puts
        // each aging thread's next rotation a period away, so none of its own
        // lands between the checks below, whichever node the pages come from.
        mm::for_each_node(mm::NodeState::Online,
                          [](mm::PmNode &node) { node.page_queues().rotate(); });

        auto vmo = supplied_vmo();
        auto page = Filed{};
        if (vmo) {
            page = filings.at(*vmo, P);
        }
        if (!page.page || page.kind != Kind::Reclaimable) {
            FAIL("allocate a supplied page to age");
        }
        auto &queues = mm::find_node(page.page->nid())->page_queues();
        EXPECT_TRUE(queues.age_of(*page.page) == 0, "a supplied page is in the newest generation");
        EXPECT_TRUE(queues.generation_count(0) >= 1, "a supplied page is counted in generation 0");

        queues.rotate();
        queues.rotate();
        EXPECT_TRUE(queues.age_of(*page.page) == 2, "two rotations make it two generations old");

        u64 word = 0;
        auto const read = vmo->read(&word, P, sizeof(word)) == Status::Ok;
        EXPECT_TRUE(read && queues.age_of(*page.page) == 0,
                    "a read through the VMO makes it the newest again");

        // Push past NUM_RECLAIMABLE rotations so full-ring folding runs; an
        // unaccessed page clamps to NUM_RECLAIMABLE - 1 rather than wrapping.
        auto const older = filings.at(*vmo, 0);
        for (usize i = 0; i < mm::PageQueues::NUM_RECLAIMABLE + 2; ++i) {
            queues.rotate();
        }
        EXPECT_TRUE(older.page && queues.age_of(*older.page) == mm::PageQueues::NUM_RECLAIMABLE - 1,
                    "a folded page clamps to the oldest generation without wrapping");

        // Mark only the first page accessed (lock-free, still physically in the
        // oldest slot), then reclaim 1 page: lazy reconcile must promote the
        // accessed page and evict the genuinely older unaccessed second page.
        auto const read_first = vmo->read(&word, 0, sizeof(word)) == Status::Ok;
        EXPECT_TRUE(read_first && queues.age_of(*older.page) == 0,
                    "marking a folded page accessed immediately resets its age to 0");
        auto const freed = queues.reclaim(1);
        auto const first_after = filings.at(*vmo, 0);
        auto const second_after = filings.at(*vmo, P);
        EXPECT_TRUE(freed == 1 && first_after.page == older.page && second_after.page == nullptr,
                    "reclaim lazily promotes a lock-free accessed page and evicts the older one");
    }

    /// Puts the calling thread on |next| and loads its page tables, and hands
    /// back what it was on before, with preemption off across the two steps,
    /// as usercopy.test does and for its reason: the scheduler loads the
    /// tables of the thread's address space on every switch.
    auto attach(mm::VmAspace *const next) -> mm::VmAspace * {
        task::AutoPreemptDisabler no_preemption;
        auto *const thread = task::Thread::Current::get();
        auto *const previous = thread->aspace();
        thread->set_aspace(next);
        mm::VmAspace::switch_aspace(previous, next);
        return previous;
    }

    /// Every node rotated, each harvesting first: the pages may be on any.
    auto rotate_every_node() -> void {
        mm::for_each_node(mm::NodeState::Online,
                          [](mm::PmNode &node) { node.page_queues().rotate(); });
    }

    auto age_of(Filed const &filed) -> usize {
        return mm::find_node(filed.page->nid())->page_queues().age_of(*filed.page);
    }

    /// Both pages of a supplied VMO mapped, present, into an address space of
    /// the test's own; the second read through the mapping. A read of a
    /// present page takes no fault and so no lookup, and no software mark:
    /// only the hardware's accessed bit records it.
    auto check_harvest(FiledPages &filings) -> void {
        ustl::Arc<mm::VmAspace> aspace;
        auto vmo = supplied_vmo();
        if (!vmo ||
            mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE, mm::VmasKind::User,
                                 mm::VmasFlags::None, "pagequeues.test", &aspace) != Status::Ok) {
            FAIL("allocate a user address space and a supplied VMO");
        }
        auto *const previous = attach(aspace.as_ptr_mut());
        auto root = aspace->root_vma();
        auto mapping =
            root->map_vmo(VirtAddr::Anywhere, 2 * P, 0, mm::MmuFlags::Readable | mm::MmuFlags::User,
                          mm::VmaFlags::PermMask, vmo, mm::MapOptions::Resident, "pagequeues.test");
        auto const first = filings.at(*vmo, 0);
        auto const second = filings.at(*vmo, P);
        auto const mapped = mapping.is_ok() && first.page && second.page;
        EXPECT_TRUE(mapped, "the VMO is mapped");
        if (mapped) {
            auto const base = mapping.unwrap()->base();
            u64 word = 0;
            // Read once before the first harvest too, so that this CPU's TLB
            // holds the translation the harvest's shootdown has to drop.
            auto const loaded = user_copy::copy_from_user(&word, base + P, sizeof(word));
            // Both bits are set, as every leaf is made: both pages to the
            // newest generation, then a generation older.
            rotate_every_node();
            auto const read = user_copy::copy_from_user(&word, base + P, sizeof(word));
            rotate_every_node();
            log::info("pagequeues:   ages after a read through the mapping: {} and {}",
                      age_of(first), age_of(second));
            EXPECT_TRUE(loaded == Status::Ok && read == Status::Ok && age_of(first) == 2 &&
                            age_of(second) == 1,
                        "a page read only through a mapping is a generation younger than one not");
        }
        attach(previous);
        EXPECT_TRUE(aspace->destroy() == Status::Ok, "the address space is destroyed");
    }

    auto count_accessed_leaves(mm::VmAspace &aspace, VirtAddr const base, usize const num_pages)
        -> usize {
        usize seen = 0;
        usize cleared = 0;
        auto const status = aspace.arch_aspace().harvest_accessed(
            base, num_pages, mm::HarvestOptions::UpdateAge,
            [](void *const ctx, PhysAddr, usize) -> bool {
                *static_cast<usize *>(ctx) += 1;
                return false;
            },
            &seen, &cleared);
        EXPECT_TRUE(status == Status::Ok && cleared == 0,
                    "probing accessed bits with UpdateAge alone clears nothing");
        return seen;
    }

    /// Reverse-mapping harvest leaves anonymous PTE.A bits untouched while
    /// harvesting sparse reads across both a direct mapping and a sibling slice
    /// view of a source-backed VMO.
    auto check_rmap_harvest_skips_anonymous_and_tracks_views(FiledPages &filings) -> void {
        ustl::Arc<mm::VmAspace> aspace;
        ustl::Arc<mm::VmObjectPaged> anon_vmo;
        auto reclaim_vmo = supplied_vmo(4);
        ustl::Arc<mm::VmObjectPaged> slice_vmo;
        if (!reclaim_vmo ||
            mm::VmObjectPaged::create(mm::ALLOC_USER, 2 * P, mm::VmoFlags{}, &anon_vmo) !=
                Status::Ok ||
            reclaim_vmo->create_slice(2 * P, 2 * P, &slice_vmo) != Status::Ok ||
            mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE, mm::VmasKind::User,
                                 mm::VmasFlags::None, "pagequeues.rmap", &aspace) != Status::Ok) {
            FAIL("allocate user address space, anonymous VMO, and sliced reclaimable VMO");
        }

        auto *const previous = attach(aspace.as_ptr_mut());
        auto root = aspace->root_vma();
        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        auto const rw = ro | mm::MmuFlags::Writable;
        auto anon_map = root->map_vmo(VirtAddr::Anywhere, 2 * P, 0, rw, mm::VmaFlags::PermMask,
                                      anon_vmo, mm::MapOptions::Resident, "pq.anon");
        auto full_map = root->map_vmo(VirtAddr::Anywhere, 4 * P, 0, ro, mm::VmaFlags::PermMask,
                                      reclaim_vmo, mm::MapOptions::Resident, "pq.reclaim");
        auto slice_map = root->map_vmo(VirtAddr::Anywhere, 2 * P, 0, ro, mm::VmaFlags::PermMask,
                                       slice_vmo, mm::MapOptions::Resident, "pq.slice");
        auto const ok = anon_map.is_ok() && full_map.is_ok() && slice_map.is_ok();
        EXPECT_TRUE(ok, "anonymous, full reclaimable, and slice mappings are installed");
        if (ok) {
            auto const anon_base = anon_map.unwrap()->base();
            auto const full_base = full_map.unwrap()->base();
            auto const slice_base = slice_map.unwrap()->base();

            std::array<Filed, 4> pages{};
            for (usize i = 0; i < pages.size(); ++i) {
                pages[i] = filings.at(*reclaim_vmo, i * P);
                ASSERT(pages[i].page != nullptr, "reclaimable page missing");
            }

            u64 word = 0;
            auto const anon0 = user_copy::copy_from_user(&word, anon_base, sizeof(word));
            auto const anon1 = user_copy::copy_from_user(&word, anon_base + P, sizeof(word));
            EXPECT_TRUE(anon0 == Status::Ok && anon1 == Status::Ok, "touch anonymous pages");
            auto _ = filings.at(*anon_vmo, 0);
            auto _ = filings.at(*anon_vmo, P);

            // First rotation clears initial PTE.A bits on both reclaimable
            // mappings while leaving the anonymous mapping's PTE.A bits intact.
            rotate_every_node();
            EXPECT_TRUE(count_accessed_leaves(*aspace, anon_base, 2) == 2,
                        "anonymous PTE.A bits remain untouched across page-queue harvest");
            EXPECT_TRUE(count_accessed_leaves(*aspace, full_base, 4) == 0 &&
                            count_accessed_leaves(*aspace, slice_base, 2) == 0,
                        "reclaimable PTE.A bits are cleared across direct and slice mappings");

            // Read page 1 through the direct mapping and page 3 through the
            // sibling slice mapping, leaving pages 0 and 2 untouched.
            auto const read1 = user_copy::copy_from_user(&word, full_base + P, sizeof(word));
            auto const read3 = user_copy::copy_from_user(&word, slice_base + P, sizeof(word));
            rotate_every_node();

            EXPECT_TRUE(read1 == Status::Ok && read3 == Status::Ok && age_of(pages[0]) == 2 &&
                            age_of(pages[1]) == 1 && age_of(pages[2]) == 2 && age_of(pages[3]) == 1,
                        "sparse reads through direct and slice mappings update ages accurately");
            EXPECT_TRUE(count_accessed_leaves(*aspace, anon_base, 2) == 2,
                        "anonymous PTE.A bits still remain untouched after second harvest");
        }
        attach(previous);
        EXPECT_TRUE(aspace->destroy() == Status::Ok, "the address space is destroyed");
    }

    /// Runs |check|, whose VMOs are all gone when it returns, and asks whether
    /// the pages it saw filed left the queues with them.
    auto leaves_nothing_filed(char const *const name, auto (*const check)(FiledPages &)->void)
        -> void {
        FiledPages filings;
        check(filings);
        EXPECT_EQ(usize{0}, filings.still_queued(),
                  "{}: with its VMOs gone, no page they filed is still on a queue", name);
    }

    KTEST(PageQueues, FilesPagesByKindAndAgesThem) {
        leaves_nothing_filed("anonymous", check_anonymous);
        leaves_nothing_filed("pinned", check_pinned);
        leaves_nothing_filed("reclaimable", check_reclaimable);
        leaves_nothing_filed("pager-dirty", check_pager_dirty);
        check_aging_thread();
#if MM_TEST_ALLOC_FAILURE
        check_aging_start_failure();
#endif
        leaves_nothing_filed("aging", check_aging);
        leaves_nothing_filed("harvest", check_harvest);
        leaves_nothing_filed("rmap", check_rmap_harvest_skips_anonymous_and_tracks_views);
    }
} // namespace
} // namespace ours
