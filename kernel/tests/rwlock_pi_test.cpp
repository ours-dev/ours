/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// What the writer that holds a sync::RwLock carries for those that wait, and whom a release leaves
// holding the lock.
//
//   RwLockPi.TheWriterCarriesItsWaitersWeightUntilItLetsGo: a reader's and a writer's.
//
//   RwLockPi.TheWeightReachesTheHolderOfTheMutexTheWriterWaitsFor: the second hop.
//
//   RwLockPi.AWritersReleaseHandsTheLockToAWaitingWriter and
//   RwLockPi.TheLastReadersReleaseHandsTheLockToAWaitingWriter: it holds the lock before it has
//   run, with the weight of the writer that still waits.
//
//   RwLockPi.AWritersReleaseLetsInEveryReaderThatWaits: also those behind a waiting writer.
//
//   RwLockPi.NoWeightStaysWithAThreadThatHoldsNothing: threads of several priorities, on every
//   CPU, contend for the lock and for a mutex taken inside it, so that parks and wakes meet walks.
//
// Why an in-kernel test: who waits, and what that does to a thread's weight, is the scheduler's.
// The hand-over cases keep every thread on one CPU and hold preemption off, so the woken thread
// cannot have run when the releaser looks.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/rwlock.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "owned_wait_queue_test_access.hpp"
#include <heap/new.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::OwnedWaitQueueTestAccess;
    using task::Thread;
    using time::SteadyClock;

    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto STUCK_AFTER = Seconds(20);
    constexpr CpuNum ONE_CPU = 0;
    constexpr usize HEAVIER = task::DEFAULT_PRIORITY + 6;
    constexpr usize HEAVY = task::DEFAULT_PRIORITY + 2;

    /// How a thread holds the lock.
    enum class Held : u8 {
        Exclusive,
        Shared,
    };

    /// A thread that takes the lock once and keeps it until told to let go.
    struct Contender {
        sync::RwLock *lock = nullptr;
        Held hold = Held::Exclusive;
        Thread *thread = nullptr;
        std::atomic<bool> holds{false};
        std::atomic<bool> let_go{false};
        std::atomic<bool> done{false};
    };

    auto nap() -> void {
        auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
    }

    /// Whether |thread| is in a wait queue.
    auto waits(Thread &thread) -> bool {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{thread.get_pi_lock()};
        return thread.waiter_state().wait_queue() != nullptr;
    }

    /// Naps until |reached| answers true. False if it did not come to that.
    template <typename Predicate>
    auto until(Predicate reached) -> bool {
        auto const deadline = SteadyClock::now() + STUCK_AFTER;
        while (!reached()) {
            if (SteadyClock::now() >= deadline) {
                return false;
            }
            nap();
        }
        return true;
    }

    auto until(std::atomic<bool> const &flag) -> bool {
        return until([&flag] { return flag.load(std::memory_order_acquire); });
    }

    auto spawn(char const *const name, Thread::StartRoutine const entry, void *const arg,
               usize const priority) -> Thread * {
        auto *const thread = Thread::spawn(name, entry, arg, priority);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(ONE_CPU));
            auto _ = thread->detach();
            _ = thread->resume();
        }
        return thread;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto contender_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Contender *>(arg);
        if (c.hold == Held::Exclusive) {
            c.lock->acquire();
        } else {
            c.lock->acquire_shared();
        }
        c.holds.store(true, std::memory_order_release);
        auto _ = until(c.let_go);
        if (c.hold == Held::Exclusive) {
            c.lock->release();
        } else {
            c.lock->release_shared();
        }
        c.done.store(true, std::memory_order_release);
        return 0;
    }

    /// Starts |c| and returns once it waits for the lock. False if it did not come to that.
    auto queue_up(Contender &c, sync::RwLock &lock, Held const hold, usize const priority) -> bool {
        c.lock = &lock;
        c.hold = hold;
        c.thread = spawn("rwlock-pi", contender_routine, &c, priority);
        return c.thread != nullptr &&
               until([&c] { return !c.holds.load(std::memory_order_acquire) && waits(*c.thread); });
    }

    auto inherited_of(Thread &thread) -> task::Weight {
        return OwnedWaitQueueTestAccess::profile_of(thread).inherited.inherited_weight;
    }

    auto base_of(Thread &thread) -> task::Weight {
        return OwnedWaitQueueTestAccess::profile_of(thread).base.weight;
    }

    auto weight_of(Thread &thread) -> task::Weight {
        return OwnedWaitQueueTestAccess::profile_of(thread).effective.weight;
    }

    /// The lock and those that contend for it. Leaked when a thread did not end: it may still use
    /// it.
    struct Case {
        sync::RwLock lock;
        Contender contender[3];
    };

    KTEST(RwLockPi, TheWriterCarriesItsWaitersWeightUntilItLetsGo) {
        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        auto &me = *Thread::Current::get();
        auto &reader = c->contender[0];
        auto &writer = c->contender[1];

        c->lock.acquire();
        if (!queue_up(reader, c->lock, Held::Shared, HEAVIER) ||
            !queue_up(writer, c->lock, Held::Exclusive, HEAVY)) {
            c->lock.release();
            FAIL("a reader and a writer wait for the lock; leaking the case");
        }
        EXPECT_TRUE(inherited_of(me) == weight_of(*reader.thread) + weight_of(*writer.thread),
                    "the writer carries the weight of both");
        EXPECT_TRUE(c->lock.num_readers() == 0, "no reader holds it");

        c->lock.release();
        EXPECT_TRUE(inherited_of(me) == task::Weight{}, "letting go gives the weight back");

        if (!until(reader.holds)) {
            FAIL("the reader takes the lock; leaking the case");
        }
        EXPECT_TRUE(!writer.holds.load(std::memory_order_acquire), "the writer still waits");
        EXPECT_TRUE(inherited_of(*reader.thread) == task::Weight{}, "a reader carries nothing");

        reader.let_go.store(true, std::memory_order_release);
        if (!until(writer.holds)) {
            FAIL("then the writer takes it; leaking the case");
        }
        writer.let_go.store(true, std::memory_order_release);
        if (!until(reader.done) || !until(writer.done)) {
            FAIL("both let go; leaking the case");
        }
        delete c;
    }

    struct HopCase {
        sync::Mutex mutex;
        sync::RwLock lock;
        std::atomic<bool> writer_done{false};
        Contender reader;
    };

    /// Takes the RwLock, then waits for the mutex while it holds it.
    auto hop_writer_routine(void *const arg) -> i32 {
        auto &c = *static_cast<HopCase *>(arg);
        c.lock.acquire();
        c.mutex.acquire();
        c.mutex.release();
        c.lock.release();
        c.writer_done.store(true, std::memory_order_release);
        return 0;
    }

    KTEST(RwLockPi, TheWeightReachesTheHolderOfTheMutexTheWriterWaitsFor) {
        auto *const c = new (mm::ALLOC_KERNEL) HopCase{};
        ASSERT_NONNULL(c, "allocate the case");
        auto &me = *Thread::Current::get();

        c->mutex.acquire();
        auto *const writer = spawn("rwlock-hop", hop_writer_routine, c, HEAVY);
        if (writer == nullptr || !until([writer] { return waits(*writer); }) ||
            !queue_up(c->reader, c->lock, Held::Shared, HEAVIER)) {
            c->mutex.release();
            FAIL("a writer waits for the mutex and a reader for the writer; leaking the case");
        }
        EXPECT_TRUE(inherited_of(me) == base_of(*writer) + weight_of(*c->reader.thread),
                    "the mutex's holder carries the writer and what waits for the writer");

        c->mutex.release();
        EXPECT_TRUE(inherited_of(me) == task::Weight{}, "letting go gives the weight back");
        c->reader.let_go.store(true, std::memory_order_release);
        if (!until(c->writer_done) || !until(c->reader.done)) {
            FAIL("both finish; leaking the case");
        }
        delete c;
    }

    /// What a releaser saw right after its release, before any thread it woke could run.
    struct HandOverCase {
        Case base;
        Held releasers_hold = Held::Exclusive;
        bool all_back = false;
        bool writer_holds_at_release = false;
        bool carries_the_other = false;
        std::atomic<bool> done{false};
    };

    /// Holds the lock while two writers of its own CPU queue up, lets go, and looks.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto releaser_routine(void *const arg) -> i32 {
        auto &c = *static_cast<HandOverCase *>(arg);
        auto &lock = c.base.lock;
        auto &first = c.base.contender[0];
        auto &second = c.base.contender[1];
        auto const exclusive = c.releasers_hold == Held::Exclusive;

        if (exclusive) {
            lock.acquire();
        } else {
            lock.acquire_shared();
        }
        auto const queued = queue_up(first, lock, Held::Exclusive, HEAVIER) &&
                            queue_up(second, lock, Held::Exclusive, HEAVY);
        {
            task::AutoPreemptDisabler const no_preempt;
            if (exclusive) {
                lock.release();
            } else {
                lock.release_shared();
            }
            if (queued) {
                c.writer_holds_at_release = lock.is_locked_exclusive();
                c.carries_the_other = inherited_of(*first.thread) == weight_of(*second.thread);
            }
        }
        first.let_go.store(true, std::memory_order_release);
        second.let_go.store(true, std::memory_order_release);
        c.all_back = queued && until(first.done) && until(second.done);
        c.done.store(true, std::memory_order_release);
        return 0;
    }

    auto expect_hand_over(Held const releasers_hold) -> void {
        auto *const c = new (mm::ALLOC_KERNEL) HandOverCase{};
        ASSERT_NONNULL(c, "allocate the case");
        c->releasers_hold = releasers_hold;
        ASSERT_NONNULL(spawn("rwlock-releaser", releaser_routine, c, task::DEFAULT_PRIORITY),
                       "spawn the releaser");
        if (!until(c->done)) {
            FAIL("the releaser finishes; leaking the case");
        }
        EXPECT_TRUE(c->writer_holds_at_release, "a waiting writer holds it at the release");
        EXPECT_TRUE(c->carries_the_other, "and carries the weight of the one that still waits");
        ASSERT_TRUE(c->all_back, "every thread ends; leaking the case");
        delete c;
    }

    KTEST(RwLockPi, AWritersReleaseHandsTheLockToAWaitingWriter) {
        expect_hand_over(Held::Exclusive);
    }

    KTEST(RwLockPi, TheLastReadersReleaseHandsTheLockToAWaitingWriter) {
        expect_hand_over(Held::Shared);
    }

    KTEST(RwLockPi, AWritersReleaseLetsInEveryReaderThatWaits) {
        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        auto &ahead = c->contender[0];
        auto &writer = c->contender[1];
        auto &behind = c->contender[2];

        c->lock.acquire();
        if (!queue_up(ahead, c->lock, Held::Shared, HEAVY) ||
            !queue_up(writer, c->lock, Held::Exclusive, HEAVY) ||
            !queue_up(behind, c->lock, Held::Shared, HEAVY)) {
            c->lock.release();
            FAIL("a reader, a writer and a reader wait; leaking the case");
        }
        c->lock.release();
        EXPECT_TRUE(c->lock.num_readers() == 2, "both readers hold it at the release");

        if (!until(ahead.holds) || !until(behind.holds)) {
            FAIL("both readers run; leaking the case");
        }
        EXPECT_TRUE(!writer.holds.load(std::memory_order_acquire), "the writer still waits");

        ahead.let_go.store(true, std::memory_order_release);
        behind.let_go.store(true, std::memory_order_release);
        writer.let_go.store(true, std::memory_order_release);
        if (!until(ahead.done) || !until(behind.done) || !until(writer.done)) {
            FAIL("all three let go; leaking the case");
        }
        delete c;
    }

    constexpr usize CHURN_THREADS = 8;
    constexpr usize CHURN_ROUNDS = 1500;

    /// What a churn thread does with the two locks, over and over.
    enum class Role : u8 {
        Writer,
        Reader,
        MutexOnly,
    };

    struct Churn;

    struct Churner {
        Churn *churn = nullptr;
        Role role = Role::Writer;
    };

    struct Churn {
        sync::RwLock lock;
        sync::Mutex mutex;
        /// Both written under the lock held exclusively.
        usize first = 0;
        usize second = 0;
        std::atomic<usize> torn{0};
        /// Releases that left a thread holding nothing with a weight it had inherited.
        std::atomic<usize> left_over{0};
        std::atomic<usize> done{0};
        Churner churner[CHURN_THREADS];
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto churn_routine(void *const arg) -> i32 {
        auto &churner = *static_cast<Churner *>(arg);
        auto &c = *churner.churn;
        auto &me = *Thread::Current::get();
        for (usize i = 0; i < CHURN_ROUNDS; ++i) {
            switch (churner.role) {
                case Role::Writer:
                    c.lock.acquire();
                    c.mutex.acquire();
                    ++c.first;
                    ++c.second;
                    c.mutex.release();
                    c.lock.release();
                    break;
                case Role::Reader:
                    c.lock.acquire_shared();
                    if (c.first != c.second) {
                        c.torn.fetch_add(1, std::memory_order_relaxed);
                    }
                    c.lock.release_shared();
                    break;
                case Role::MutexOnly:
                    c.mutex.acquire();
                    c.mutex.release();
                    break;
            }
            // Holding nothing, this thread has nobody waiting for it.
            if (inherited_of(me) != task::Weight{}) {
                c.left_over.fetch_add(1, std::memory_order_relaxed);
            }
        }
        c.done.fetch_add(1, std::memory_order_release);
        return 0;
    }

    KTEST(RwLockPi, NoWeightStaysWithAThreadThatHoldsNothing) {
        auto const num_cpus = Cpu::num_online_cpus();
        auto *const c = new (mm::ALLOC_KERNEL) Churn{};
        ASSERT_NONNULL(c, "allocate the case");
        constexpr Role ROLES[CHURN_THREADS] = {Role::Writer, Role::Reader,   Role::Writer,
                                               Role::Reader, Role::Reader,   Role::MutexOnly,
                                               Role::Writer, Role::MutexOnly};
        usize writers = 0;
        for (usize i = 0; i < CHURN_THREADS; ++i) {
            c->churner[i] = Churner{c, ROLES[i]};
            if (ROLES[i] == Role::Writer) {
                ++writers;
            }
            auto *const thread = Thread::spawn("rwlock-churn", churn_routine, &c->churner[i],
                                               task::DEFAULT_PRIORITY + i % 5);
            ASSERT_NONNULL(thread, "spawn a churn thread");
            thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i % num_cpus)));
            auto _ = thread->detach();
            _ = thread->resume();
        }
        if (!until([c] { return c->done.load(std::memory_order_acquire) == CHURN_THREADS; })) {
            FAIL("every churn thread finishes; leaking the case");
        }
        EXPECT_TRUE(c->first == writers * CHURN_ROUNDS, "no write is lost");
        EXPECT_TRUE(c->torn.load(std::memory_order_relaxed) == 0, "no reader sees half a write");
        EXPECT_TRUE(c->left_over.load(std::memory_order_relaxed) == 0,
                    "a thread that holds nothing inherits nothing");
        delete c;
    }
} // namespace
} // namespace ours
