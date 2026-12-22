/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// VmoCowStress.EveryObjectReadsItsOwnContentWhileTheTreeChanges: a thread on
// each CPU works on copy-on-write clones of one origin, so their objects are
// leaves of one tree under shared hidden nodes. A thread writes, reads, faults,
// clones and destroys only its own objects, so it knows what every page of them
// must hold. What the threads share is the tree, which a clone grows and a
// death merges while the others walk it. At the end of a round they all drop
// their objects at once, so that siblings die together.
//
// Checked: a page read through an object, or through any entry a mapping of it
// has, holds what was last written to that object or what it held when it was
// cloned; a write fault ends in a writable entry; and right after a clone no
// mapping of the source has an entry that may be written.
//
// The interleaving is not repeatable, the operations of each thread are: they
// come from its own seed.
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
    /// More than one fault maps around itself, so a run of lookups ends inside
    /// an object as well as at its end.
    constexpr usize PAGES = 24;
    constexpr usize BYTES = PAGES * PAGE_SIZE;
    constexpr usize MAX_WORKERS = 8;
    /// The objects a thread has at most; it has at least one.
    constexpr usize MAX_OBJECTS = 4;
    constexpr usize ROUNDS = 8;
    constexpr usize OPS = 200;
    constexpr auto STUCK_AFTER = Seconds(10);
    constexpr auto POLL_INTERVAL = Milliseconds(10);
    /// The last word of a page. A page is tagged at both ends, so that half a
    /// copy of it is seen.
    constexpr usize LAST_WORD = PAGE_SIZE / sizeof(u64) - 1;

    /// What each page of an object holds: its tag, or 0 where nobody wrote.
    using Pages = std::array<u64, PAGES>;

    /// One of a thread's objects, mapped in the thread's address space.
    struct Object {
        ustl::Arc<mm::VmObjectPaged> vmo;
        VirtAddr base{};
        Pages pages{};
    };

    /// What the threads did, to see that a run did what it is for.
    struct Counts {
        usize clones = 0;
        usize drops = 0;
        usize write_faults = 0;
        usize entries = 0;
    };

    /// The threads of a round meet here before they drop their objects.
    struct Round {
        usize num_workers = 0;
        std::atomic<usize> arrived{0};
        std::atomic<usize> finished{0};
    };

    /// A thread's share of the tree, and what it knows of it.
    class Worker final {
      public:
        /// The address space its mappings go in, made once for all rounds.
        auto init(usize const index) -> Status {
            m_index = index;
            return mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                        mm::VmasKind::User, mm::VmasFlags::None, "cow-stress",
                                        &m_aspace);
        }

        auto destroy() -> void {
            auto _ = m_aspace->destroy();
        }

        auto begin_round(usize const number, Round *const round) -> void {
            m_number = number;
            m_round = round;
            m_seed = (number + 1) * 0x9e3779b97f4a7c15ULL + m_index;
        }

        /// Maps |vmo| and keeps it as an object that holds |pages|.
        auto adopt(ustl::Arc<mm::VmObjectPaged> vmo, Pages const &pages) -> void {
            for (auto &object: m_objects) {
                if (object.vmo) {
                    continue;
                }
                auto const rw =
                    mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
                auto mapped = m_aspace->root_vma()->map_vmo(VirtAddr::Anywhere, BYTES, 0, rw,
                                                            mm::VmaFlags::PermMask, vmo,
                                                            mm::MapOptions::Lazy, "cow-stress");
                if (mapped.is_err()) {
                    fail("map", 0, 0, 0);
                    return;
                }
                object.base = mapped.unwrap()->base();
                object.vmo = ustl::move(vmo);
                object.pages = pages;
                return;
            }
            fail("no free slot", 0, 0, 0);
        }

        auto run() -> void {
            for (usize i = 0; i < OPS && m_failures == 0; ++i) {
                step();
            }
            for (auto &object: m_objects) {
                if (!object.vmo) {
                    continue;
                }
                for (usize page = 0; page < PAGES; ++page) {
                    check_read(object, page);
                }
                check_mapped(object);
            }

            m_round->arrived.fetch_add(1, std::memory_order_acq_rel);
            auto const started = time::SteadyClock::now();
            while (m_round->arrived.load(std::memory_order_acquire) < m_round->num_workers &&
                   time::SteadyClock::now() - started < STUCK_AFTER) {
                task::Thread::Current::yield();
            }
            for (auto &object: m_objects) {
                if (object.vmo) {
                    drop(object);
                }
            }
            m_round->finished.fetch_add(1, std::memory_order_release);
        }

        [[nodiscard]]
        auto counts() const -> Counts const & {
            return m_counts;
        }

        /// Logs the first thing that went wrong, if anything did.
        [[nodiscard]]
        auto report() const -> usize {
            if (m_failures != 0) {
                log::info("cow-stress: thread {} round {}: {} at page {}: want {}, got {} "
                          "({} failures)",
                          m_index, m_first.round, m_first.what, m_first.page, m_first.want,
                          m_first.got, m_failures);
            }
            return m_failures;
        }

      private:
        struct Failure {
            char const *what = nullptr;
            usize round = 0;
            usize page = 0;
            u64 want = 0;
            u64 got = 0;
        };

        auto fail(char const *const what, usize const page, u64 const want, u64 const got) -> void {
            if (m_failures == 0) {
                m_first = {.what = what, .round = m_number, .page = page, .want = want, .got = got};
            }
            ++m_failures;
        }

        /// xorshift64.
        auto random(usize const bound) -> usize {
            m_seed ^= m_seed << 13;
            m_seed ^= m_seed >> 7;
            m_seed ^= m_seed << 17;
            return m_seed % bound;
        }

        auto next_tag() -> u64 {
            ++m_writes;
            return (static_cast<u64>(m_index + 1) << 48) | m_writes;
        }

        [[nodiscard]]
        auto num_objects() const -> usize {
            usize count = 0;
            for (auto const &object: m_objects) {
                if (object.vmo) {
                    ++count;
                }
            }
            return count;
        }

        /// One of the objects, other than |keep|; null if there is no other.
        auto pick(Object const *const keep) -> Object * {
            auto others = num_objects();
            if (keep != nullptr) {
                --others;
            }
            if (others == 0) {
                return nullptr;
            }
            auto skip = random(others);
            for (auto &object: m_objects) {
                if (!object.vmo || &object == keep) {
                    continue;
                }
                if (skip == 0) {
                    return &object;
                }
                --skip;
            }
            return nullptr;
        }

        auto step() -> void {
            auto *const object = pick(nullptr);
            if (object == nullptr) {
                fail("no object", 0, 0, 0);
                return;
            }
            auto const page = random(PAGES);
            switch (random(11)) {
                case 0:
                case 1:
                    write(*object, page);
                    break;
                case 10:
                    zero(*object, page);
                    break;
                case 2:
                    write_mapped(*object, page);
                    break;
                case 3:
                    check_read(*object, page);
                    break;
                case 4:
                case 5:
                    fault_read(*object, page);
                    break;
                case 6:
                case 7:
                    clone(*object);
                    break;
                default:
                    if (num_objects() > 1) {
                        drop(*pick(nullptr));
                    }
                    break;
            }
        }

        /// The entry at |page| of |object|'s mapping, if it has one.
        auto entry(Object const &object, usize const page, mm::MmuFlags *const flags)
            -> ustl::Option<u64 *> {
            PhysAddr pa{};
            if (m_aspace->arch_aspace().query(object.base + page * PAGE_SIZE, &pa, flags) !=
                Status::Ok) {
                return ustl::NONE;
            }
            return ustl::some(mm::PhysMap::phys_to_virt<u64>(pa));
        }

        auto check_words(char const *const what, usize const page, u64 const want, u64 const first,
                         u64 const last) -> void {
            if (first != want) {
                fail(what, page, want, first);
            } else if (last != want) {
                fail(what, page, want, last);
            }
        }

        auto check_read(Object &object, usize const page) -> void {
            auto const offset = page * PAGE_SIZE;
            u64 first = 0;
            u64 last = 0;
            if (object.vmo->read(&first, offset, sizeof(first)) != Status::Ok ||
                object.vmo->read(&last, offset + LAST_WORD * sizeof(u64), sizeof(last)) !=
                    Status::Ok) {
                fail("read", page, object.pages[page], 0);
                return;
            }
            check_words("read", page, object.pages[page], first, last);
        }

        /// Every entry the mapping has, not only the one just faulted in: a
        /// fault maps its neighbors, and a change to the tree must not leave
        /// an entry on a frame the object no longer sees.
        auto check_mapped(Object &object) -> void {
            for (usize page = 0; page < PAGES; ++page) {
                mm::MmuFlags flags{};
                if (auto const words = entry(object, page, &flags)) {
                    ++m_counts.entries;
                    check_words("mapped", page, object.pages[page], (*words)[0],
                                (*words)[LAST_WORD]);
                }
            }
        }

        auto write(Object &object, usize const page) -> void {
            auto const tag = next_tag();
            auto const offset = page * PAGE_SIZE;
            if (object.vmo->write(&tag, offset, sizeof(tag)) != Status::Ok ||
                object.vmo->write(&tag, offset + LAST_WORD * sizeof(u64), sizeof(tag)) !=
                    Status::Ok) {
                fail("write", page, tag, 0);
                return;
            }
            object.pages[page] = tag;
            check_mapped(object);
        }

        /// A run of pages from |page|, read zero in this object and as before in
        /// every other.
        auto zero(Object &object, usize const page) -> void {
            auto const length = 1 + random(PAGES - page);
            if (object.vmo->zero(page * PAGE_SIZE, length * PAGE_SIZE) != Status::Ok) {
                fail("zero", page, 0, 0);
                return;
            }
            for (usize at = page; at < page + length; ++at) {
                object.pages[at] = 0;
                check_read(object, at);
            }
            check_mapped(object);
        }

        /// A write as a program makes it: a write fault, then a store through
        /// the entry it leaves.
        auto write_mapped(Object &object, usize const page) -> void {
            auto const va = object.base + page * PAGE_SIZE;
            auto const cause = mm::VmFault::Cause::Write | mm::VmFault::Cause::User;
            if (m_aspace->soft_fault(va, cause) != Status::Ok) {
                fail("write fault", page, object.pages[page], 0);
                return;
            }
            mm::MmuFlags flags{};
            auto const words = entry(object, page, &flags);
            if (!words || !(flags & mm::MmuFlags::Writable)) {
                fail("no writable entry after a write fault", page, object.pages[page], 0);
                return;
            }
            // The fault copied what the page held: the store must not be the
            // first thing that says what is in it.
            check_words("copied", page, object.pages[page], (*words)[0], (*words)[LAST_WORD]);
            ++m_counts.write_faults;
            auto const tag = next_tag();
            (*words)[0] = tag;
            (*words)[LAST_WORD] = tag;
            object.pages[page] = tag;
        }

        auto fault_read(Object &object, usize const page) -> void {
            auto const va = object.base + page * PAGE_SIZE;
            if (m_aspace->soft_fault(va, mm::VmFault::Cause::User) != Status::Ok) {
                fail("read fault", page, object.pages[page], 0);
                return;
            }
            check_mapped(object);
        }

        auto clone(Object &source) -> void {
            if (num_objects() == MAX_OBJECTS) {
                drop(*pick(&source));
            }
            ustl::Arc<mm::VmObjectPaged> child;
            if (source.vmo->create_clone(0, BYTES, &child) != Status::Ok) {
                fail("clone", 0, 0, 0);
                return;
            }
            for (usize page = 0; page < PAGES; ++page) {
                mm::MmuFlags flags{};
                if (entry(source, page, &flags) && !!(flags & mm::MmuFlags::Writable)) {
                    fail("writable entry after a clone", page, 0, 0);
                }
            }
            adopt(ustl::move(child), source.pages);
            ++m_counts.clones;
        }

        auto drop(Object &object) -> void {
            if (m_aspace->root_vma()->unmap(object.base, BYTES) != Status::Ok) {
                fail("unmap", 0, 0, 0);
            }
            object.vmo = {};
            ++m_counts.drops;
        }

        ustl::Arc<mm::VmAspace> m_aspace;
        std::array<Object, MAX_OBJECTS> m_objects{};
        Round *m_round = nullptr;
        Failure m_first{};
        Counts m_counts{};
        usize m_failures = 0;
        usize m_index = 0;
        usize m_number = 0;
        u64 m_seed = 1;
        u64 m_writes = 0;
    };

    struct Team final {
        Round round;
        std::array<Worker, MAX_WORKERS> workers;
    };

    auto work(void *const raw) -> i32 {
        static_cast<Worker *>(raw)->run();
        return 0;
    }

    /// Gives each thread its first object: the origin to the first, and to each
    /// next one a clone of the one before, with a page of its own written. That
    /// is a chain of hidden nodes with pages at every level, and two leaves
    /// that are siblings at its end.
    auto plant(Team &team, usize const number) -> bool {
        ustl::Arc<mm::VmObjectPaged> current;
        if (mm::VmObjectPaged::create(mm::ALLOC_USER, BYTES, mm::VmoFlags::Lazy, &current) !=
            Status::Ok) {
            return false;
        }
        Pages pages{};
        auto const write = [&](usize const page) {
            auto const tag = (u64{0xff} << 48) | (static_cast<u64>(number) << 16) | (page + 1);
            pages[page] = tag;
            return current->write(&tag, page * PAGE_SIZE, sizeof(tag)) == Status::Ok &&
                   current->write(&tag, page * PAGE_SIZE + LAST_WORD * sizeof(u64), sizeof(tag)) ==
                       Status::Ok;
        };
        // Every other page: the rest are holes, which read as zero.
        for (usize page = 0; page < PAGES; page += 2) {
            if (!write(page)) {
                return false;
            }
        }
        for (usize i = 0; i < team.round.num_workers; ++i) {
            if (i != 0) {
                ustl::Arc<mm::VmObjectPaged> next;
                if (current->create_clone(0, BYTES, &next) != Status::Ok) {
                    return false;
                }
                current = ustl::move(next);
                if (!write(2 * i + 1)) {
                    return false;
                }
            }
            team.workers[i].adopt(current, pages);
        }
        return true;
    }

    KTEST(VmoCowStress, EveryObjectReadsItsOwnContentWhileTheTreeChanges) {
        usize num_workers = Cpu::num_online_cpus();
        if (num_workers < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        if (num_workers > MAX_WORKERS) {
            num_workers = MAX_WORKERS;
        }

        auto *const team = new (mm::ALLOC_KERNEL) Team{};
        ASSERT_NONNULL(team, "allocate the team");
        for (usize i = 0; i < num_workers; ++i) {
            ASSERT_TRUE(team->workers[i].init(i) == Status::Ok, "create a thread's aspace");
        }

        usize failures = 0;
        for (usize number = 0; number < ROUNDS && failures == 0; ++number) {
            team->round.num_workers = num_workers;
            team->round.arrived.store(0, std::memory_order_relaxed);
            team->round.finished.store(0, std::memory_order_relaxed);
            for (usize i = 0; i < num_workers; ++i) {
                team->workers[i].begin_round(number, &team->round);
            }
            ASSERT_TRUE(plant(*team, number), "make the first objects of a round");

            std::array<task::Thread *, MAX_WORKERS> threads{};
            for (usize i = 0; i < num_workers; ++i) {
                threads[i] = task::Thread::spawn("cow-stress", work, &team->workers[i],
                                                 task::DEFAULT_PRIORITY);
                ASSERT_NONNULL(threads[i], "spawn a thread");
                threads[i]->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i)));
                auto _ = threads[i]->resume();
            }

            // A stuck thread still uses the team, so a round that does not end
            // leaves it all where it is.
            auto const started = time::SteadyClock::now();
            while (team->round.finished.load(std::memory_order_acquire) < num_workers &&
                   time::SteadyClock::now() - started < STUCK_AFTER) {
                auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            ASSERT_TRUE(team->round.finished.load(std::memory_order_acquire) == num_workers,
                        "every thread of a round finishes");
            for (usize i = 0; i < num_workers; ++i) {
                i32 rc = 0;
                auto _ = threads[i]->join(&rc, time::Deadline::infinite());
                failures += team->workers[i].report();
            }
        }
        EXPECT_TRUE(failures == 0, "every object read its own content throughout");

        Counts total{};
        for (usize i = 0; i < num_workers; ++i) {
            auto const &counts = team->workers[i].counts();
            total.clones += counts.clones;
            total.drops += counts.drops;
            total.write_faults += counts.write_faults;
            total.entries += counts.entries;
        }
        log::info("cow-stress: {} clones, {} drops, {} write faults, {} entries checked",
                  total.clones, total.drops, total.write_faults, total.entries);

        for (usize i = 0; i < num_workers; ++i) {
            team->workers[i].destroy();
        }
        delete team;
    }
} // namespace
} // namespace ours
