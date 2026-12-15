/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// VmoResize: what VmObject::resize() does to a VMO made Resizable, and what it
// refuses.
//
// The first tests are one thread and one object each:
//
//   - growing gives a tail that reads zero and takes writes;
//   - shrinking frees the pages of the tail, takes every entry that maps it,
//     and leaves a mapping that reached into it with nothing there: a fault in
//     the tail fails, and growing again shows zero and never what the tail
//     held;
//   - a size off a page, past the largest size, and a VMO not made Resizable
//     are refused; so are a clone and a slice of a Resizable one, and a shrink
//     over a pinned page, which frees nothing.
//
// The last test is the one that needs CPUs: one thread resizes the VMO up and
// down while the others fault and write pages of it through mappings of their
// own that reach the largest size. What it checks is that no entry anywhere
// maps a frame that holds something other than zero or what the owner of that
// page wrote to it, which is what an entry that outlived its frame would show
// once the frame was given to another page.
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

    auto write_tag(mm::VmObjectPaged &vmo, usize const page, u64 const tag) -> Status {
        if (auto const status = vmo.write(&tag, page * P, sizeof(tag)); status != Status::Ok) {
            return status;
        }
        return vmo.write(&tag, page * P + LAST_WORD * sizeof(u64), sizeof(tag));
    }

    struct Ends {
        u64 first = 0;
        u64 last = 0;
        Status status = Status::Ok;
    };

    auto read_ends(mm::VmObjectPaged &vmo, usize const page) -> Ends {
        Ends ends;
        ends.status = vmo.read(&ends.first, page * P, sizeof(u64));
        if (ends.status == Status::Ok) {
            ends.status = vmo.read(&ends.last, page * P + LAST_WORD * sizeof(u64), sizeof(u64));
        }
        return ends;
    }

    /// Whether |page| of |vmo| reads |tag| at both ends.
    auto reads(mm::VmObjectPaged &vmo, usize const page, u64 const tag) -> bool {
        auto const ends = read_ends(vmo, page);
        return ends.status == Status::Ok && ends.first == tag && ends.last == tag;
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

        /// A VMO of |num_pages| pages made with |flags|, mapped whole, with a
        /// tag written to each page when |tagged|.
        auto make(usize const num_pages, mm::VmoFlags const flags, bool const tagged) -> bool {
            if (mm::VmObjectPaged::create(mm::ALLOC_USER, num_pages * P, flags, &m_vmo) !=
                Status::Ok) {
                return false;
            }
            if (mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                     mm::VmasKind::User, mm::VmasFlags::None, "vmo-resize",
                                     &m_aspace) != Status::Ok) {
                return false;
            }
            auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
            auto mapped = m_aspace->root_vma()->map_vmo(VirtAddr::Anywhere, num_pages * P, 0, rw,
                                                        mm::VmaFlags::PermMask, m_vmo,
                                                        mm::MapOptions::Lazy, "vmo-resize");
            if (mapped.is_err()) {
                return false;
            }
            m_base = mapped.unwrap()->base();
            if (!tagged) {
                return true;
            }
            for (usize page = 0; page < num_pages; ++page) {
                if (write_tag(*m_vmo, page, tag_of(0, page, 1)) != Status::Ok) {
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
    };

    constexpr auto RESIZABLE = mm::VmoFlags::Lazy | mm::VmoFlags::Resizable;

    KTEST(VmoResize, GrowingGivesATailThatReadsZeroAndTakesWrites) {
        Rig rig;
        ASSERT_TRUE(rig.make(8, RESIZABLE, false), "make a resizable VMO and map it whole");
        auto &vmo = rig.vmo();
        // Written first: only these four pages exist.
        for (usize page = 0; page < 4; ++page) {
            ASSERT_TRUE(write_tag(vmo, page, tag_of(0, page, 1)) == Status::Ok, "tag a page");
        }
        // Shrunk to what is written, then grown back over the cut.
        ASSERT_TRUE(vmo.resize(4 * P) == Status::Ok, "cut the VMO to four pages");
        EXPECT_TRUE(vmo.size() == 4 * P, "it is four pages long");
        EXPECT_TRUE(vmo.resize(6 * P) == Status::Ok, "grow it to six");
        EXPECT_TRUE(vmo.size() == 6 * P, "it is six pages long");

        EXPECT_TRUE(reads(vmo, 4, 0) && reads(vmo, 5, 0), "the new pages read zero");
        EXPECT_TRUE(reads(vmo, 0, tag_of(0, 0, 1)) && reads(vmo, 3, tag_of(0, 3, 1)),
                    "the old ones read what was written");
        EXPECT_TRUE(vmo.committed_pages(0, 6 * P) == 4, "growing committed nothing");

        EXPECT_TRUE(vmo.resize(6 * P) == Status::Ok, "the size it already has is Ok");
        EXPECT_TRUE(write_tag(vmo, 5, tag_of(0, 5, 2)) == Status::Ok &&
                        reads(vmo, 5, tag_of(0, 5, 2)),
                    "the tail takes a write");
        EXPECT_TRUE(rig.write_fault(4) == Status::Ok && rig.maps(4, 0),
                    "and a write fault in it gives a page that holds zero");
    }

    KTEST(VmoResize, ShrinkingFreesTheTailAndGrowingAgainShowsZero) {
        Rig rig;
        ASSERT_TRUE(rig.make(8, RESIZABLE, true), "make a tagged resizable VMO");
        auto &vmo = rig.vmo();

        auto mapped = true;
        for (usize page = 0; page < 8; ++page) {
            mapped = mapped && rig.read_fault(page) == Status::Ok && rig.is_mapped(page);
        }
        ASSERT_TRUE(mapped, "map every page");
        ASSERT_TRUE(vmo.committed_pages(0, 8 * P) == 8, "every page is committed");

        EXPECT_TRUE(vmo.resize(3 * P) == Status::Ok, "cut it to three pages");
        EXPECT_TRUE(vmo.size() == 3 * P, "it is three pages long");
        EXPECT_TRUE(vmo.committed_pages(0, 3 * P) == 3, "the tail's pages are freed");

        auto gone = true;
        auto kept = true;
        for (usize page = 0; page < 8; ++page) {
            if (page >= 3) {
                gone = gone && !rig.is_mapped(page);
            } else {
                kept = kept && rig.maps(page, tag_of(0, page, 1));
            }
        }
        EXPECT_TRUE(gone, "no entry maps a page of the tail");
        EXPECT_TRUE(kept, "every entry before it is as it was");

        EXPECT_TRUE(read_ends(vmo, 3).status == Status::OutOfRange,
                    "a read of the tail is OutOfRange");
        EXPECT_TRUE(vmo.write(&mapped, 3 * P, 1) == Status::OutOfRange,
                    "and so is a write, which commits nothing");
        EXPECT_TRUE(rig.read_fault(5) == Status::OutOfRange,
                    "a fault in the tail, through a mapping that still reaches it, is OutOfRange");
        EXPECT_TRUE(rig.write_fault(7) == Status::OutOfRange, "and a write fault too");
        EXPECT_TRUE(!rig.is_mapped(5) && !rig.is_mapped(7), "neither maps anything");
        EXPECT_TRUE(rig.read_fault(2) == Status::Ok && rig.maps(2, tag_of(0, 2, 1)),
                    "a fault before the cut works");

        EXPECT_TRUE(vmo.resize(8 * P) == Status::Ok, "grow it back to eight pages");
        auto zero = true;
        for (usize page = 3; page < 8; ++page) {
            zero = zero && reads(vmo, page, 0);
        }
        EXPECT_TRUE(zero, "the tail reads zero, not what it held");
        EXPECT_TRUE(rig.read_fault(5) == Status::Ok && rig.maps(5, 0),
                    "and so does a mapping of it");
        EXPECT_TRUE(reads(vmo, 1, tag_of(0, 1, 1)), "the pages before the cut were not touched");

        EXPECT_TRUE(vmo.resize(0) == Status::Ok, "cut it to nothing");
        EXPECT_TRUE(vmo.size() == 0 && vmo.committed_pages(0, 0) == 0, "nothing is left");
        EXPECT_TRUE(rig.read_fault(0) == Status::OutOfRange, "and a fault anywhere is OutOfRange");
        EXPECT_TRUE(vmo.resize(2 * P) == Status::Ok && reads(vmo, 0, 0) && reads(vmo, 1, 0),
                    "it grows again, all zero");
    }

    KTEST(VmoResize, RefusesWhatItCannotDo) {
        Rig rig;
        ASSERT_TRUE(rig.make(8, RESIZABLE, true), "make a tagged resizable VMO");
        auto &vmo = rig.vmo();

        EXPECT_TRUE(vmo.resize(P + 1) == Status::InvArgs, "a size off a page is InvArgs");
        EXPECT_TRUE(vmo.resize(mm::VmObjectPaged::MAX_SIZE + P) == Status::OutOfRange,
                    "a size past the largest is OutOfRange");
        EXPECT_TRUE(vmo.size() == 8 * P && vmo.committed_pages(0, 8 * P) == 8,
                    "neither changed anything");

        ustl::Arc<mm::VmObjectPaged> child;
        EXPECT_TRUE(vmo.create_clone(0, 4 * P, &child) == Status::NotSupported,
                    "a resizable VMO has no clone");
        EXPECT_TRUE(vmo.create_slice(0, 4 * P, &child) == Status::NotSupported, "and no slice");

        // A pin in the tail stops a shrink that would free it, and one outside
        // does not.
        ASSERT_TRUE(vmo.pin_range(5 * P, 2 * P) == Status::Ok, "pin pages 5 and 6");
        EXPECT_TRUE(vmo.resize(4 * P) == Status::BadState, "a cut over a pinned page");
        EXPECT_TRUE(vmo.resize(6 * P) == Status::BadState, "also when it is the last one cut");
        EXPECT_TRUE(vmo.size() == 8 * P && vmo.committed_pages(0, 8 * P) == 8 &&
                        reads(vmo, 4, tag_of(0, 4, 1)) && reads(vmo, 7, tag_of(0, 7, 1)),
                    "BadState frees nothing, not even the pages after the pinned ones");
        EXPECT_TRUE(vmo.resize(7 * P) == Status::Ok && vmo.committed_pages(0, 7 * P) == 7,
                    "a cut that frees only pages after the pinned ones goes through");
        EXPECT_TRUE(vmo.resize(16 * P) == Status::Ok, "growing is not stopped by a pin");
        EXPECT_TRUE(vmo.unpin_range(5 * P, 2 * P) == Status::Ok, "unpin them");
        EXPECT_TRUE(vmo.resize(4 * P) == Status::Ok && vmo.committed_pages(0, 4 * P) == 4,
                    "and the cut goes through");

        // Not made Resizable: the answer for any size, the one it has included.
        Rig fixed;
        ASSERT_TRUE(fixed.make(4, mm::VmoFlags::Lazy, true), "make a VMO that is not resizable");
        EXPECT_TRUE(fixed.vmo().resize(4 * P) == Status::NotSupported &&
                        fixed.vmo().resize(2 * P) == Status::NotSupported,
                    "it cannot be resized");
        EXPECT_TRUE(fixed.vmo().size() == 4 * P && reads(fixed.vmo(), 3, tag_of(0, 3, 1)),
                    "and is as it was");
        ustl::Arc<mm::VmObjectPaged> clone;
        ASSERT_TRUE(fixed.vmo().create_clone(0, 4 * P, &clone) == Status::Ok,
                    "a clone of it is fine, and the clone is not resizable");
        EXPECT_TRUE(clone->resize(2 * P) == Status::NotSupported, "a clone is not resizable");

        ustl::Arc<mm::VmObjectPaged> pinned;
        EXPECT_TRUE(mm::VmObjectPaged::create(mm::ALLOC_USER, 4 * P,
                                              mm::VmoFlags::Pinned | mm::VmoFlags::Resizable,
                                              &pinned) == Status::InvArgs,
                    "a VMO cannot be both permanently pinned and resizable");
    }

    // The threads of the concurrent test.

    constexpr usize MAX_PAGES = 64;
    constexpr usize MIN_PAGES = 4;
    constexpr usize MAX_WORKERS = 8;
    constexpr usize OPS = 800;
    constexpr auto STUCK_AFTER = Seconds(30);
    constexpr auto POLL_INTERVAL = Milliseconds(10);

    /// What the threads share: the VMO, and how many of the touching ones have
    /// finished, which is what the resizing one waits for.
    struct Shared {
        ustl::Arc<mm::VmObjectPaged> vmo;
        std::atomic<usize> touchers_done{0};
        usize num_touchers = 0;
    };

    class Worker final {
      public:
        /// Thread |index| of |num_workers|; the last one resizes, the others
        /// touch.
        auto init(usize const index, usize const num_workers, Shared *const shared) -> bool {
            m_index = index;
            m_num_workers = num_workers;
            m_shared = shared;
            m_seed = (index + 1) * 0x9e3779b97f4a7c15ULL;
            if (mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                     mm::VmasKind::User, mm::VmasFlags::None, "resize-stress",
                                     &m_aspace) != Status::Ok) {
                return false;
            }
            auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
            auto mapped = m_aspace->root_vma()->map_vmo(VirtAddr::Anywhere, MAX_PAGES * P, 0, rw,
                                                        mm::VmaFlags::PermMask, m_shared->vmo,
                                                        mm::MapOptions::Lazy, "resize-stress");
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
            if (is_resizer()) {
                resize_until_done();
            } else {
                for (usize i = 0; i < OPS && m_failures == 0; ++i) {
                    touch();
                }
                check_mapped();
                m_shared->touchers_done.fetch_add(1, std::memory_order_acq_rel);
            }
            m_done.store(true, std::memory_order_release);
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
        auto resizes() const -> usize {
            return m_resizes;
        }

        [[nodiscard]]
        auto entries() const -> usize {
            return m_entries;
        }

        [[nodiscard]]
        auto cut_faults() const -> usize {
            return m_cut_faults;
        }

        auto report() const -> void {
            if (m_failures != 0) {
                log::info("resize-stress: thread {}: {} at page {}: want {}, got {} "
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

        [[nodiscard]]
        auto is_resizer() const -> bool {
            return m_index + 1 == m_num_workers;
        }

        /// xorshift64.
        auto random(usize const bound) -> usize {
            m_seed ^= m_seed << 13;
            m_seed ^= m_seed >> 7;
            m_seed ^= m_seed << 17;
            return m_seed % bound;
        }

        /// A page this thread owns: the touching threads split the pages by
        /// remainder, so only one of them ever writes a given page.
        auto own_page() -> usize {
            auto const num_touchers = m_num_workers - 1;
            return m_index + num_touchers * random(MAX_PAGES / num_touchers);
        }

        auto touch() -> void {
            switch (random(6)) {
                case 0:
                case 1:
                    write_mapped(own_page());
                    break;
                case 2:
                    fault_read(random(MAX_PAGES));
                    break;
                case 3:
                    check_vmo_read(random(MAX_PAGES));
                    break;
                case 4:
                    write_vmo(own_page());
                    break;
                default:
                    check_mapped();
                    break;
            }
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

        /// Whether |word| is what |page| may hold: nothing, or what its owner
        /// wrote to it. A frame given to another page holds something else.
        auto is_page_content(usize const page, u64 const word) -> bool {
            if (word == 0) {
                return true;
            }
            auto const num_touchers = m_num_workers - 1;
            return tag_owner(word) == page % num_touchers && tag_page(word) == page;
        }

        /// A fault past the end is the answer the size gives, and counted; any
        /// other failure is a defect.
        auto accept_fault(Status const status, usize const page) -> bool {
            if (status == Status::Ok) {
                return true;
            }
            if (status == Status::OutOfRange) {
                ++m_cut_faults;
                return false;
            }
            fail("fault", page, 0, static_cast<u64>(status));
            return false;
        }

        /// A write fault, which maps the page writable. No store goes through the
        /// entry: the page may be cut and its frame given to another page
        /// before the store, which a store through a mapping would not survive
        /// either, as the cut takes the entry first.
        auto write_mapped(usize const page) -> void {
            auto const cause = mm::VmFault::Cause::Write | mm::VmFault::Cause::User;
            if (accept_fault(m_aspace->soft_fault(m_base + page * P, cause), page)) {
                check_mapped();
            }
        }

        auto write_vmo(usize const page) -> void {
            auto const status = write_tag(*m_shared->vmo, page, next_tag(page));
            if (status != Status::Ok && status != Status::OutOfRange) {
                fail("write", page, 0, static_cast<u64>(status));
            }
        }

        auto check_vmo_read(usize const page) -> void {
            auto const ends = read_ends(*m_shared->vmo, page);
            if (ends.status == Status::OutOfRange) {
                return;
            }
            if (ends.status != Status::Ok) {
                fail("read", page, 0, static_cast<u64>(ends.status));
            } else if (!is_page_content(page, ends.first) || !is_page_content(page, ends.last)) {
                fail("read content", page, 0, ends.first);
            }
        }

        auto fault_read(usize const page) -> void {
            if (accept_fault(m_aspace->soft_fault(m_base + page * P, mm::VmFault::Cause::User),
                             page)) {
                check_mapped();
            }
        }

        /// Every entry this thread's mapping has, over any page: zero, or what
        /// that page's owner wrote to it.
        auto check_mapped() -> void {
            for (usize page = 0; page < MAX_PAGES; ++page) {
                u64 first = 0;
                u64 last = 0;
                if (!read_mapped(page, &first, &last)) {
                    continue;
                }
                ++m_entries;
                for (auto const word: {first, last}) {
                    if (!is_page_content(page, word)) {
                        fail("mapped", page, 0, word);
                    }
                }
            }
        }

        /// Resizes between MIN_PAGES and MAX_PAGES until every touching thread
        /// has finished. This thread is the only one that resizes, so the size
        /// is what it set, and its own mapping has no entry past it: nobody
        /// else faults in it.
        auto resize_until_done() -> void {
            auto &vmo = *m_shared->vmo;
            while (m_shared->touchers_done.load(std::memory_order_acquire) <
                       m_shared->num_touchers &&
                   m_failures == 0) {
                auto const pages = MIN_PAGES + random(MAX_PAGES - MIN_PAGES + 1);
                if (vmo.resize(pages * P) != Status::Ok) {
                    fail("resize", pages, 0, 0);
                    return;
                }
                ++m_resizes;
                if (vmo.size() != pages * P) {
                    fail("size", pages, pages * P, vmo.size());
                }
                // Fault in what is there, so that this mapping has entries to
                // lose at the next cut.
                for (usize page = 0; page < pages; page += 1 + random(4)) {
                    auto const status =
                        m_aspace->soft_fault(m_base + page * P, mm::VmFault::Cause::User);
                    if (status != Status::Ok && status != Status::OutOfRange) {
                        fail("resizer fault", page, 0, static_cast<u64>(status));
                    }
                }
                task::Thread::Current::yield();
            }
        }

        auto next_tag(usize const page) -> u64 {
            ++m_writes;
            return tag_of(page % (m_num_workers - 1), page, m_writes);
        }

        usize m_index = 0;
        usize m_num_workers = 0;
        Shared *m_shared = nullptr;
        u64 m_seed = 1;
        u64 m_writes = 0;
        usize m_resizes = 0;
        usize m_entries = 0;
        usize m_cut_faults = 0;
        usize m_failures = 0;
        Failure m_first;
        ustl::Arc<mm::VmAspace> m_aspace;
        VirtAddr m_base{};
        std::atomic<bool> m_done{false};
    };

    auto work(void *const raw) -> i32 {
        static_cast<Worker *>(raw)->run();
        return 0;
    }

    KTEST(VmoResize, NoEntryOutlivesAFrameWhileOneCpuResizes) {
        usize num_workers = Cpu::num_online_cpus();
        if (num_workers < 3) {
            KTEST_SKIP("needs at least three online CPUs: one to resize, two to touch");
        }
        if (num_workers > MAX_WORKERS) {
            num_workers = MAX_WORKERS;
        }

        auto *const shared = new (mm::ALLOC_KERNEL) Shared{};
        ASSERT_NONNULL(shared, "allocate what the threads share");
        shared->num_touchers = num_workers - 1;
        ASSERT_TRUE(mm::VmObjectPaged::create(mm::ALLOC_USER, MAX_PAGES * P, RESIZABLE,
                                              &shared->vmo) == Status::Ok,
                    "make the VMO the threads share");

        auto *const workers = new (mm::ALLOC_KERNEL) std::array<Worker, MAX_WORKERS>{};
        ASSERT_NONNULL(workers, "allocate the workers");
        for (usize i = 0; i < num_workers; ++i) {
            ASSERT_TRUE((*workers)[i].init(i, num_workers, shared),
                        "map the VMO in a thread's space");
        }

        std::array<task::Thread *, MAX_WORKERS> threads{};
        for (usize i = 0; i < num_workers; ++i) {
            threads[i] =
                task::Thread::spawn("resize-stress", work, &(*workers)[i], task::DEFAULT_PRIORITY);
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
        usize resizes = 0;
        usize entries = 0;
        usize cut_faults = 0;
        for (usize i = 0; i < num_workers; ++i) {
            i32 rc = 0;
            auto _ = threads[i]->join(&rc, time::Deadline::infinite());
            (*workers)[i].report();
            failures += (*workers)[i].failures();
            resizes += (*workers)[i].resizes();
            entries += (*workers)[i].entries();
            cut_faults += (*workers)[i].cut_faults();
        }
        EXPECT_TRUE(failures == 0, "no entry mapped a frame that was not its page's");
        log::info("resize-stress: {} resizes, {} entries checked, {} faults in a cut tail", resizes,
                  entries, cut_faults);

        for (usize i = 0; i < num_workers; ++i) {
            (*workers)[i].destroy();
        }
        delete workers;
        delete shared;
    }
} // namespace
} // namespace ours
