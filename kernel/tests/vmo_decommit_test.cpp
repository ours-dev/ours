/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// VmoDecommit: what VmObject::decommit() gives back, and what it refuses.
//
// The first tests are one thread and one object each:
//
//   - the pages of a range are freed and the range reads zero, a write
//     allocates again, and nothing outside the range changes;
//   - every entry that maps a freed page goes, a read fault after it maps
//     zero, and a write fault gives a page that holds zero;
//   - a slice frees the pages of its window, and only those;
//   - InvArgs, OutOfRange, an empty range, BadState for a pinned page in the
//     range (and not for one outside it), and NotSupported for an object that
//     has a parent, which stops once its clone is gone.
//
// The last test is the one that needs CPUs: each thread owns a region of one
// VMO that all of them map, writes it, decommits runs of it and faults pages
// of every region. What it checks is that no entry anywhere maps a frame that
// holds something other than zero or what the owner of that page wrote to it,
// which is what an entry that outlived its frame would show once the frame
// was given to somebody else.
//
// A pager's VMO has none of its own pages to give back; that is checked in
// pager_test.cpp, which has the pager.
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <array>
#include <atomic>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr usize P = PAGE_SIZE;
    /// The last word of a page. A page is tagged at both ends, so that half a
    /// write is seen.
    constexpr usize LAST_WORD = P / sizeof(u64) - 1;

    /// What a page holds once written: who wrote it, which page it was, and the
    /// number of the write. Never zero.
    constexpr auto tag_of(usize const owner, usize const page, u64 const sequence) -> u64 {
        return (static_cast<u64>(owner + 1) << 56) | (static_cast<u64>(page) << 40) | sequence;
    }

    constexpr auto tag_owner(u64 const tag) -> usize {
        return static_cast<usize>(tag >> 56) - 1;
    }

    constexpr auto tag_page(u64 const tag) -> usize {
        return static_cast<usize>((tag >> 40) & 0xffff);
    }

    auto write_tag(mm::VmObjectPaged &vmo, usize const page, u64 const tag) -> bool {
        return vmo.write(&tag, page * P, sizeof(tag)) == Status::Ok &&
               vmo.write(&tag, page * P + LAST_WORD * sizeof(u64), sizeof(tag)) == Status::Ok;
    }

    struct Ends {
        u64 first = 0;
        u64 last = 0;
        bool ok = false;
    };

    auto read_ends(mm::VmObjectPaged &vmo, usize const page) -> Ends {
        Ends ends;
        ends.ok =
            vmo.read(&ends.first, page * P, sizeof(u64)) == Status::Ok &&
            vmo.read(&ends.last, page * P + LAST_WORD * sizeof(u64), sizeof(u64)) == Status::Ok;
        return ends;
    }

    /// Whether |page| of |vmo| reads |tag| at both ends.
    auto reads(mm::VmObjectPaged &vmo, usize const page, u64 const tag) -> bool {
        auto const ends = read_ends(vmo, page);
        return ends.ok && ends.first == tag && ends.last == tag;
    }

    /// A VMO and an address space that maps all of it.
    class Rig final {
      public:
        Rig() = default;
        Rig(Rig const &) = delete;
        auto operator=(Rig const &) -> Rig & = delete;

        ~Rig() {
            if (m_aspace) {
                auto _ = m_aspace->destroy();
            }
        }

        /// A VMO of |num_pages| pages, mapped, and with |owner|'s tag written
        /// to each page when |tagged|.
        auto make(usize const num_pages, bool const tagged) -> bool {
            m_pages = num_pages;
            if (mm::VmObjectPaged::create(mm::ALLOC_USER, num_pages * P, mm::VmoFlags::Lazy,
                                          &m_vmo) != Status::Ok) {
                return false;
            }
            if (mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                     mm::VmasKind::User, mm::VmasFlags::None, "vmo-decommit",
                                     &m_aspace) != Status::Ok) {
                return false;
            }
            auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
            auto mapped = m_aspace->root_vma()->map_vmo(VirtAddr::Anywhere, num_pages * P, 0, rw,
                                                        mm::VmaFlags::PermMask, m_vmo,
                                                        mm::MapOptions::Lazy, "vmo-decommit");
            if (mapped.is_err()) {
                return false;
            }
            m_base = mapped.unwrap()->base();
            if (!tagged) {
                return true;
            }
            for (usize page = 0; page < num_pages; ++page) {
                if (!write_tag(*m_vmo, page, tag_of(0, page, 1))) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]]
        auto vmo() -> mm::VmObjectPaged & {
            return *m_vmo;
        }

        [[nodiscard]]
        auto vmo_ref() -> ustl::Arc<mm::VmObjectPaged> & {
            return m_vmo;
        }

        [[nodiscard]]
        auto aspace() -> mm::VmAspace & {
            return *m_aspace;
        }

        [[nodiscard]]
        auto pages() const -> usize {
            return m_pages;
        }

        [[nodiscard]]
        auto address(usize const page) const -> VirtAddr {
            return m_base + page * P;
        }

        /// The words of the frame |page| is mapped to, if it is mapped.
        [[nodiscard]]
        auto entry(usize const page, mm::MmuFlags *const flags) -> ustl::Option<u64 *> {
            PhysAddr pa{};
            if (m_aspace->arch_aspace().query(address(page), &pa, flags) != Status::Ok) {
                return ustl::NONE;
            }
            return ustl::some(mm::PhysMap::phys_to_virt<u64>(pa));
        }

        [[nodiscard]]
        auto is_mapped(usize const page) -> bool {
            mm::MmuFlags flags{};
            return entry(page, &flags).is_some();
        }

        /// Whether |page| is mapped to a frame that holds |tag| at both ends.
        [[nodiscard]]
        auto maps(usize const page, u64 const tag) -> bool {
            mm::MmuFlags flags{};
            auto const words = entry(page, &flags);
            return words && (*words)[0] == tag && (*words)[LAST_WORD] == tag;
        }

        auto read_fault(usize const page) -> Status {
            return m_aspace->soft_fault(address(page), mm::VmFault::Cause::User);
        }

        auto write_fault(usize const page) -> Status {
            return m_aspace->soft_fault(address(page),
                                        mm::VmFault::Cause::Write | mm::VmFault::Cause::User);
        }

      private:
        ustl::Arc<mm::VmObjectPaged> m_vmo;
        ustl::Arc<mm::VmAspace> m_aspace;
        VirtAddr m_base{};
        usize m_pages = 0;
    };

    KTEST(VmoDecommit, FreesTheRangeAndItReadsZero) {
        Rig rig;
        ASSERT_TRUE(rig.make(16, true), "make a tagged VMO");
        auto &vmo = rig.vmo();
        ASSERT_TRUE(vmo.committed_pages(0, 16 * P) == 16, "every page is committed");

        EXPECT_TRUE(vmo.decommit(4 * P, 4 * P) == Status::Ok, "decommit four pages");
        EXPECT_TRUE(vmo.committed_pages(0, 16 * P) == 12, "four pages fewer are committed");

        auto zeroed = true;
        auto kept = true;
        for (usize page = 0; page < 16; ++page) {
            if (page >= 4 && page < 8) {
                zeroed = zeroed && reads(vmo, page, 0);
            } else {
                kept = kept && reads(vmo, page, tag_of(0, page, 1));
            }
        }
        EXPECT_TRUE(zeroed, "the range reads zero");
        EXPECT_TRUE(kept, "the pages outside it read what was written");
        EXPECT_TRUE(vmo.committed_pages(0, 16 * P) == 12, "reading the range commits nothing");

        EXPECT_TRUE(write_tag(vmo, 5, tag_of(0, 5, 2)), "write a page of the range");
        EXPECT_TRUE(reads(vmo, 5, tag_of(0, 5, 2)) && reads(vmo, 4, 0) && reads(vmo, 6, 0),
                    "the write allocated its own page and its neighbors still read zero");
        EXPECT_TRUE(vmo.committed_pages(0, 16 * P) == 13, "and one page more is committed");

        EXPECT_TRUE(vmo.decommit(0, 16 * P) == Status::Ok, "decommit all of it, holes included");
        EXPECT_TRUE(vmo.committed_pages(0, 16 * P) == 0, "nothing is committed");
        EXPECT_TRUE(vmo.decommit(0, 16 * P) == Status::Ok, "and again, with nothing left to free");
    }

    KTEST(VmoDecommit, TakesEveryEntryThatMapsTheRange) {
        Rig rig;
        ASSERT_TRUE(rig.make(16, true), "make a tagged VMO");

        auto mapped = true;
        for (usize page = 0; page < 16; ++page) {
            mapped = mapped && rig.read_fault(page) == Status::Ok && rig.is_mapped(page);
        }
        ASSERT_TRUE(mapped, "map every page");

        EXPECT_TRUE(rig.vmo().decommit(4 * P, 4 * P) == Status::Ok, "decommit four pages");
        auto gone = true;
        auto kept = true;
        for (usize page = 0; page < 16; ++page) {
            if (page >= 4 && page < 8) {
                gone = gone && !rig.is_mapped(page);
            } else {
                kept = kept && rig.maps(page, tag_of(0, page, 1));
            }
        }
        EXPECT_TRUE(gone, "no entry maps a page of the range");
        EXPECT_TRUE(kept, "every entry outside it is as it was");

        EXPECT_TRUE(rig.read_fault(5) == Status::Ok && rig.maps(5, 0),
                    "a read of the range maps zero");
        EXPECT_TRUE(rig.write_fault(6) == Status::Ok && rig.maps(6, 0),
                    "a write fault gives a page that holds zero");
        mm::MmuFlags flags{};
        auto const words = rig.entry(6, &flags);
        EXPECT_TRUE(words && !!(flags & mm::MmuFlags::Writable), "and its entry can be written");
        if (words) {
            (*words)[0] = tag_of(0, 6, 3);
            (*words)[LAST_WORD] = tag_of(0, 6, 3);
        }
        EXPECT_TRUE(reads(rig.vmo(), 6, tag_of(0, 6, 3)), "what a store through it wrote is read");
    }

    KTEST(VmoDecommit, ASliceFreesItsWindow) {
        Rig rig;
        ASSERT_TRUE(rig.make(16, true), "make a tagged VMO");
        ustl::Arc<mm::VmObjectPaged> slice;
        ASSERT_TRUE(rig.vmo().create_slice(4 * P, 4 * P, &slice) == Status::Ok,
                    "slice pages 4 to 8");

        EXPECT_TRUE(slice->decommit(0, 2 * P) == Status::Ok, "decommit its first two pages");
        EXPECT_TRUE(reads(rig.vmo(), 4, 0) && reads(rig.vmo(), 5, 0),
                    "the parent reads zero there");
        EXPECT_TRUE(reads(rig.vmo(), 6, tag_of(0, 6, 1)) && reads(rig.vmo(), 7, tag_of(0, 7, 1)),
                    "and what is left of the window as it was");
        EXPECT_TRUE(reads(rig.vmo(), 3, tag_of(0, 3, 1)) && reads(rig.vmo(), 8, tag_of(0, 8, 1)),
                    "and the pages on either side of it");

        EXPECT_TRUE(slice->decommit(0, 5 * P) == Status::OutOfRange,
                    "a range past the window's end is OutOfRange, though the parent has the pages");
        EXPECT_TRUE(slice->decommit(3 * P, 2 * P) == Status::OutOfRange, "and so is one that "
                                                                         "crosses it");
        EXPECT_TRUE(reads(rig.vmo(), 7, tag_of(0, 7, 1)) && reads(rig.vmo(), 8, tag_of(0, 8, 1)),
                    "and nothing was freed");
    }

    KTEST(VmoDecommit, RefusesWhatItCannotDo) {
        Rig rig;
        ASSERT_TRUE(rig.make(8, true), "make a tagged VMO");
        auto &vmo = rig.vmo();

        EXPECT_TRUE(vmo.decommit(1, P) == Status::InvArgs, "an offset off a page is InvArgs");
        EXPECT_TRUE(vmo.decommit(0, P + 1) == Status::InvArgs, "and so is a size");
        EXPECT_TRUE(vmo.decommit(8 * P, P) == Status::OutOfRange, "a range past the end");
        EXPECT_TRUE(vmo.decommit(0, 9 * P) == Status::OutOfRange, "and one that runs past it");
        EXPECT_TRUE(vmo.decommit(P, ~usize{0}) == Status::OutOfRange, "and one that would wrap");
        EXPECT_TRUE(vmo.decommit(2 * P, 0) == Status::Ok && vmo.decommit(8 * P, 0) == Status::Ok,
                    "an empty range is Ok, at the end too");
        EXPECT_TRUE(vmo.committed_pages(0, 8 * P) == 8, "none of those freed anything");

        // A pin in the range stops it, one outside does not.
        ASSERT_TRUE(vmo.pin_range(2 * P, 2 * P) == Status::Ok, "pin pages 2 and 3");
        EXPECT_TRUE(vmo.decommit(0, 8 * P) == Status::BadState, "a pinned page in the range");
        EXPECT_TRUE(vmo.decommit(3 * P, P) == Status::BadState, "also when it is the only one");
        EXPECT_TRUE(vmo.committed_pages(0, 8 * P) == 8 && reads(vmo, 2, tag_of(0, 2, 1)) &&
                        reads(vmo, 3, tag_of(0, 3, 1)),
                    "BadState frees nothing, not even the pages before the pinned one");
        EXPECT_TRUE(vmo.decommit(4 * P, 4 * P) == Status::Ok &&
                        vmo.decommit(0, 2 * P) == Status::Ok,
                    "a pin on either side of the range does not matter");
        EXPECT_TRUE(vmo.unpin_range(2 * P, 2 * P) == Status::Ok, "unpin them");
        EXPECT_TRUE(vmo.decommit(0, 8 * P) == Status::Ok, "and they can go");
        EXPECT_TRUE(vmo.committed_pages(0, 8 * P) == 0, "nothing is left");
    }

    KTEST(VmoDecommit, ACloneHasAParentUntilItIsGone) {
        Rig rig;
        ASSERT_TRUE(rig.make(8, true), "make a tagged VMO");
        auto &vmo = rig.vmo();

        ustl::Arc<mm::VmObjectPaged> clone;
        ASSERT_TRUE(vmo.create_clone(0, 8 * P, &clone) == Status::Ok, "clone it");
        EXPECT_TRUE(vmo.decommit(0, P) == Status::NotSupported,
                    "the origin has a hidden parent now, so its holes would not read zero");
        EXPECT_TRUE(clone->decommit(0, P) == Status::NotSupported, "and so has the clone");
        EXPECT_TRUE(reads(vmo, 0, tag_of(0, 0, 1)) && reads(*clone, 0, tag_of(0, 0, 1)),
                    "both still read what was written");

        clone.reset();
        EXPECT_TRUE(vmo.decommit(0, P) == Status::Ok,
                    "with the clone gone the hidden node is merged away and the origin may");
        EXPECT_TRUE(reads(vmo, 0, 0) && reads(vmo, 1, tag_of(0, 1, 1)), "and it frees its page");
    }

    // The threads of the concurrent test.

    constexpr usize REGION = 8;
    constexpr usize MAX_WORKERS = 8;
    constexpr usize OPS = 600;
    constexpr auto STUCK_AFTER = Seconds(30);
    constexpr auto POLL_INTERVAL = Milliseconds(10);

    class Worker final {
      public:
        auto init(usize const index, usize const num_workers,
                  ustl::Arc<mm::VmObjectPaged> const &vmo) -> bool {
            m_index = index;
            m_num_workers = num_workers;
            m_vmo = vmo;
            m_seed = (index + 1) * 0x9e3779b97f4a7c15ULL;
            if (mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                     mm::VmasKind::User, mm::VmasFlags::None, "decommit-stress",
                                     &m_aspace) != Status::Ok) {
                return false;
            }
            auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
            auto mapped = m_aspace->root_vma()->map_vmo(
                VirtAddr::Anywhere, num_workers * REGION * P, 0, rw, mm::VmaFlags::PermMask, m_vmo,
                mm::MapOptions::Lazy, "decommit-stress");
            if (mapped.is_err()) {
                return false;
            }
            m_base = mapped.unwrap()->base();
            return true;
        }

        auto destroy() -> void {
            auto _ = m_aspace->destroy();
        }

        auto run() -> void {
            for (usize i = 0; i < OPS && m_failures == 0; ++i) {
                step();
            }
            for (usize page = first_page(); page < first_page() + REGION; ++page) {
                check_read(page);
            }
            check_mapped();
        }

        [[nodiscard]]
        auto failures() const -> usize {
            return m_failures;
        }

        [[nodiscard]]
        auto done() -> std::atomic<bool> & {
            return m_done;
        }

        [[nodiscard]]
        auto decommits() const -> usize {
            return m_decommits;
        }

        [[nodiscard]]
        auto entries() const -> usize {
            return m_entries;
        }

        auto report() const -> void {
            if (m_failures != 0) {
                log::info("decommit-stress: thread {}: {} at page {}: want {}, got {} "
                          "({} failures)",
                          m_index, m_first.what, m_first.page, m_first.want, m_first.got,
                          m_failures);
            }
        }

      private:
        struct Failure {
            char const *what = nullptr;
            usize page = 0;
            u64 want = 0;
            u64 got = 0;
        };

        auto fail(char const *const what, usize const page, u64 const want, u64 const got) -> void {
            if (m_failures == 0) {
                m_first = {.what = what, .page = page, .want = want, .got = got};
            }
            ++m_failures;
        }

        auto first_page() const -> usize {
            return m_index * REGION;
        }

        /// xorshift64.
        auto random(usize const bound) -> usize {
            m_seed ^= m_seed << 13;
            m_seed ^= m_seed >> 7;
            m_seed ^= m_seed << 17;
            return m_seed % bound;
        }

        auto own_page() -> usize {
            return first_page() + random(REGION);
        }

        auto step() -> void {
            switch (random(8)) {
                case 0:
                case 1:
                    write(own_page());
                    break;
                case 2:
                    write_mapped(own_page());
                    break;
                case 3:
                case 4:
                    decommit_run();
                    break;
                case 5:
                    check_read(own_page());
                    break;
                default:
                    fault_read(random(m_num_workers * REGION));
                    break;
            }
        }

        auto entry(usize const page, mm::MmuFlags *const flags) -> ustl::Option<u64 *> {
            PhysAddr pa{};
            if (m_aspace->arch_aspace().query(m_base + page * P, &pa, flags) != Status::Ok) {
                return ustl::NONE;
            }
            return ustl::some(mm::PhysMap::phys_to_virt<u64>(pa));
        }

        /// The two ends of the frame |page| is mapped to, when it is mapped and
        /// stayed mapped to that frame while they were read. Only this thread
        /// puts an entry in its mapping, and it does not while it is here, so an
        /// entry that is still there afterwards was there throughout: the frame
        /// had not been freed. One that is gone may have been freed before the
        /// read, and the frame given to another page, so it says nothing.
        auto read_mapped(usize const page, u64 *const first, u64 *const last) -> bool {
            mm::MmuFlags flags{};
            PhysAddr before{};
            if (m_aspace->arch_aspace().query(m_base + page * P, &before, &flags) != Status::Ok) {
                return false;
            }
            auto const *const words = mm::PhysMap::phys_to_virt<u64>(before);
            *first = words[0];
            *last = words[LAST_WORD];
            PhysAddr after{};
            return m_aspace->arch_aspace().query(m_base + page * P, &after, &flags) == Status::Ok &&
                   after == before;
        }

        auto check_read(usize const page) -> void {
            auto const ends = read_ends(*m_vmo, page);
            auto const want = m_model[page - first_page()];
            if (!ends.ok || ends.first != want || ends.last != want) {
                fail("read", page, want, ends.first);
            }
        }

        auto write(usize const page) -> void {
            auto const tag = next_tag(page);
            if (!write_tag(*m_vmo, page, tag)) {
                fail("write", page, tag, 0);
                return;
            }
            m_model[page - first_page()] = tag;
        }

        /// A write as a program makes it: a fault, then a store through the entry.
        auto write_mapped(usize const page) -> void {
            auto const cause = mm::VmFault::Cause::Write | mm::VmFault::Cause::User;
            if (m_aspace->soft_fault(m_base + page * P, cause) != Status::Ok) {
                fail("write fault", page, 0, 0);
                return;
            }
            mm::MmuFlags flags{};
            auto const words = entry(page, &flags);
            if (!words || !(flags & mm::MmuFlags::Writable)) {
                fail("no writable entry after a write fault", page, 0, 0);
                return;
            }
            auto const want = m_model[page - first_page()];
            if ((*words)[0] != want || (*words)[LAST_WORD] != want) {
                fail("copied", page, want, (*words)[0]);
                return;
            }
            auto const tag = next_tag(page);
            (*words)[0] = tag;
            (*words)[LAST_WORD] = tag;
            m_model[page - first_page()] = tag;
        }

        /// A run of the thread's own region. Right after it, the pages read
        /// zero and this thread's mapping has no entry over them: nobody maps
        /// the thread's pages but the thread's faults, which are not running.
        auto decommit_run() -> void {
            auto const start = random(REGION);
            auto const length = 1 + random(REGION - start);
            auto const first = first_page() + start;
            if (m_vmo->decommit(first * P, length * P) != Status::Ok) {
                fail("decommit", first, 0, 0);
                return;
            }
            ++m_decommits;
            for (usize page = first; page < first + length; ++page) {
                m_model[page - first_page()] = 0;
                check_read(page);
                mm::MmuFlags flags{};
                if (entry(page, &flags).is_some()) {
                    fail("an entry survived a decommit", page, 0, 0);
                }
            }
        }

        auto fault_read(usize const page) -> void {
            if (m_aspace->soft_fault(m_base + page * P, mm::VmFault::Cause::User) != Status::Ok) {
                fail("read fault", page, 0, 0);
                return;
            }
            check_mapped();
        }

        /// Every entry this thread's mapping has, over any region: it holds
        /// zero, or what the page's owner wrote to this very page. A frame
        /// that was freed and given to somebody else holds neither. An entry
        /// over the thread's own region is exact, since only it writes there.
        auto check_mapped() -> void {
            for (usize page = 0; page < m_num_workers * REGION; ++page) {
                u64 first = 0;
                u64 last = 0;
                if (!read_mapped(page, &first, &last)) {
                    continue;
                }
                ++m_entries;
                auto const owner = page / REGION;
                for (auto const word: {first, last}) {
                    if (owner == m_index) {
                        if (word != m_model[page - first_page()]) {
                            fail("mapped own", page, m_model[page - first_page()], word);
                        }
                    } else if (word != 0 && (tag_owner(word) != owner || tag_page(word) != page)) {
                        fail("mapped other", page, 0, word);
                    }
                }
            }
        }

        auto next_tag(usize const page) -> u64 {
            ++m_writes;
            return tag_of(m_index, page, m_writes);
        }

        usize m_index = 0;
        usize m_num_workers = 0;
        u64 m_seed = 1;
        u64 m_writes = 0;
        usize m_decommits = 0;
        usize m_entries = 0;
        usize m_failures = 0;
        Failure m_first;
        std::array<u64, REGION> m_model{};
        ustl::Arc<mm::VmObjectPaged> m_vmo;
        ustl::Arc<mm::VmAspace> m_aspace;
        VirtAddr m_base{};
        std::atomic<bool> m_done{false};
    };

    auto work(void *const raw) -> i32 {
        auto *const worker = static_cast<Worker *>(raw);
        worker->run();
        worker->done().store(true, std::memory_order_release);
        return 0;
    }

    KTEST(VmoDecommit, NoEntryOutlivesAFrameWhileOtherCpusFault) {
        usize num_workers = Cpu::num_online_cpus();
        if (num_workers < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        if (num_workers > MAX_WORKERS) {
            num_workers = MAX_WORKERS;
        }

        ustl::Arc<mm::VmObjectPaged> vmo;
        ASSERT_TRUE(mm::VmObjectPaged::create(mm::ALLOC_USER, num_workers * REGION * P,
                                              mm::VmoFlags::Lazy, &vmo) == Status::Ok,
                    "make the VMO the threads share");

        auto *const workers = new (mm::ALLOC_KERNEL) std::array<Worker, MAX_WORKERS>{};
        ASSERT_NONNULL(workers, "allocate the workers");
        for (usize i = 0; i < num_workers; ++i) {
            ASSERT_TRUE((*workers)[i].init(i, num_workers, vmo), "map the VMO in a thread's space");
        }

        std::array<task::Thread *, MAX_WORKERS> threads{};
        for (usize i = 0; i < num_workers; ++i) {
            threads[i] = task::Thread::spawn("decommit-stress", work, &(*workers)[i],
                                             task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(threads[i], "spawn a thread");
            threads[i]->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i)));
            auto _ = threads[i]->resume();
        }

        // A thread that is stuck still uses the workers, so they are left as
        // they are when it does not finish.
        auto const started = time::SteadyClock::now();
        auto finished = false;
        while (!finished && time::SteadyClock::now() - started < STUCK_AFTER) {
            finished = true;
            for (usize i = 0; i < num_workers; ++i) {
                finished = finished && (*workers)[i].done().load(std::memory_order_acquire);
            }
            if (!finished) {
                auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
        }
        ASSERT_TRUE(finished, "every thread finishes");

        usize failures = 0;
        usize decommits = 0;
        usize entries = 0;
        for (usize i = 0; i < num_workers; ++i) {
            i32 rc = 0;
            auto _ = threads[i]->join(&rc, time::Deadline::infinite());
            (*workers)[i].report();
            failures += (*workers)[i].failures();
            decommits += (*workers)[i].decommits();
            entries += (*workers)[i].entries();
        }
        EXPECT_TRUE(failures == 0, "no entry mapped a frame that was not its page's");
        log::info("decommit-stress: {} decommits, {} entries checked", decommits, entries);

        for (usize i = 0; i < num_workers; ++i) {
            (*workers)[i].destroy();
        }
        delete workers;
    }
} // namespace
} // namespace ours
