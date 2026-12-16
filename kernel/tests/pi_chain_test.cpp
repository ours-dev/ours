/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// PiChain: the walk down the priority inheritance chain that takes each
// node's lock under one token and gives way to an older walk.
//
// The chain is real. Three threads park on three OwnedWaitQueues, each queue
// is made owned by the next thread, and so the chain from the first thread is
//
//     T0 -> Q0 -> T1 -> Q1 -> T2 -> Q2
//
// with nothing after Q2. The tests walk it with tokens they pick, so that
// every answer a lock can give is reached on purpose and not by luck:
//
//  - the whole chain is taken, and put back, under one token;
//  - a stop point leaves the part of the chain from it on held;
//  - a loop in the chain is refused, or stopped at, as the caller asks;
//  - a lock held by an older token makes the walk give way and leave nothing
//    behind but its first lock.
//
// OppositeWalksExcludeEachOther is the one that needs two CPUs. One walk goes
// the way the chain does (T0, then Q0, ...); the other takes Q0 first and
// then T0, the other way round, which deadlocks two locks that can only wait.
// Both increment a plain counter while they hold the whole chain, so two
// inside at once lose an increment, and a walk that never gave way, or never
// stopped giving way, is a thread that does not finish.
#include <ours/cpu.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <concurrent/chain_lock.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours::task {
/// Names what OwnedWaitQueue keeps private, for the tests in this file.
struct OwnedWaitQueueTestAccess {
    /// |thread|'s PI lock is taken for the call, as set_owner() asks.
    static auto set_owner(OwnedWaitQueue &queue, Thread *thread) -> void {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{thread->get_pi_lock()};
        queue.set_owner(thread);
    }

    static auto reset_owner(OwnedWaitQueue &queue) -> void {
        auto *const owner = queue.m_owner;
        if (owner == nullptr) {
            return;
        }
        Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{owner->get_pi_lock()};
        queue.reset_owner();
    }

    template <typename Node>
    static auto lock_refusing_cycles(Node *start) {
        return OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::RefuseCycle>(
            start);
    }

    template <typename Node>
    static auto lock_stopping_at_cycles(Node *start) {
        return OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::StopAtCycle>(
            start);
    }

    template <typename Node>
    static auto unlock(Node *start, void const *stop_point) -> void {
        OwnedWaitQueue::unlock_pi_chain_common(start, stop_point);
    }
};
} // namespace ours::task

namespace ours {
namespace {
    using task::OwnedWaitQueue;
    using task::OwnedWaitQueueTestAccess;
    using task::Thread;
    using Token = sync::ChainSpinLock::Token;
    using Result = sync::ChainSpinLock::Result;

    using TimePoint = decltype(time::SteadyClock::now());

    constexpr usize LENGTH = 3;
    constexpr usize ROUNDS = 3000;
    constexpr auto STUCK_AFTER = Seconds(20);
    constexpr auto POLL_INTERVAL = Milliseconds(2);

    struct Fixture;

    struct Slot {
        Fixture *fixture;
        usize index;
    };

    /// The chain, on the heap: a parked thread still points here when a test
    /// gives up on it, and then the fixture is leaked rather than freed.
    struct Fixture {
        OwnedWaitQueue queue[LENGTH];
        Thread *thread[LENGTH] = {};
        Slot slot[LENGTH] = {};
        std::atomic<usize> woken{0};

        /// Guarded by the locks of the chain, which the walks hold.
        usize counter = 0;
        std::atomic<usize> finished{0};
        /// Walks that held a lock and gave it up for an older walk.
        std::atomic<usize> gave_way{0};
    };

    auto parked_routine(void *arg) -> i32 {
        auto &slot = *static_cast<Slot *>(arg);
        auto &fixture = *slot.fixture;
        auto _ = fixture.queue[slot.index].park_and_assign_owner(
            Thread::Current::get(), time::Deadline::infinite(), task::Interruptible::No);

        // The last thing this thread does with the fixture.
        fixture.woken.fetch_add(1, std::memory_order_release);
        return 0;
    }

    /// Whether the test has to stop waiting for something that does not come.
    auto timed_out(TimePoint started) -> bool {
        return time::SteadyClock::now() >= started + STUCK_AFTER;
    }

    /// Parks LENGTH threads on LENGTH queues and waits until each is on its
    /// queue. Null if one did not arrive: the caller leaks the fixture.
    auto build(Fixture &fixture) -> bool {
        for (usize i = 0; i < LENGTH; ++i) {
            fixture.slot[i] = Slot{&fixture, i};
            auto *const thread = Thread::spawn("pi-chain-parked", parked_routine, &fixture.slot[i],
                                               task::DEFAULT_PRIORITY);
            if (thread == nullptr) {
                return false;
            }
            fixture.thread[i] = thread;
            auto _ = thread->detach();
            auto _ = thread->resume();
        }

        auto const started = time::SteadyClock::now();
        for (usize i = 0; i < LENGTH; ++i) {
            while (true) {
                {
                    Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{
                        fixture.queue[i].get_lock()};
                    if (!fixture.queue[i].is_empty()) {
                        break;
                    }
                }
                if (timed_out(started)) {
                    return false;
                }
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
        }

        // Queue i is owned by thread i + 1: the chain runs through all of them.
        for (usize i = 0; i + 1 < LENGTH; ++i) {
            OwnedWaitQueueTestAccess::set_owner(fixture.queue[i], fixture.thread[i + 1]);
        }
        return true;
    }

    /// Puts the owners back and wakes the parked threads. True if they all
    /// came back; the fixture is not to be freed when they did not.
    auto tear_down(Fixture &fixture) -> bool {
        for (usize i = 0; i < LENGTH; ++i) {
            OwnedWaitQueueTestAccess::reset_owner(fixture.queue[i]);
        }

        for (usize i = 0; i < LENGTH; ++i) {
            ustl::Option<Thread::UnparkList> batch;
            {
                Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{
                    fixture.queue[i].get_lock()};
                batch = fixture.queue[i].lock_for_notify_operation<Thread::UnparkList>(
                    1, OwnedWaitQueue::default_wake_hook());
            }
            if (batch) {
                fixture.queue[i].notify_threads(ustl::move(*batch),
                                                OwnedWaitQueue::default_wake_hook(),
                                                OwnedWaitQueue::NotifyOptions::None);
            }
        }

        auto const started = time::SteadyClock::now();
        while (fixture.woken.load(std::memory_order_acquire) < LENGTH) {
            if (timed_out(started)) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// The six locks of the chain in the order a walk takes them.
    constexpr usize NODES = 2 * LENGTH;

    auto node_lock(Fixture &fixture, usize index) -> sync::ChainSpinLock & {
        auto const i = index / 2;
        if (index % 2 == 0) {
            return fixture.thread[i]->get_pi_lock().lock();
        }
        return fixture.queue[i].get_lock().lock();
    }

    /// Bit n is set when node n of the chain is held under |token|.
    auto held_under(Fixture &fixture, Token token) -> usize {
        usize mask = 0;
        for (usize n = 0; n < NODES; ++n) {
            if (node_lock(fixture, n).held_token() == token) {
                mask |= usize{1} << n;
            }
        }
        return mask;
    }

    constexpr usize ALL = (usize{1} << NODES) - 1;
    constexpr usize T0 = 1u << 0;
    constexpr usize T1 = 1u << 2;

    /// Takes the first lock of a walk, which a walk's caller holds already.
    auto take_first(sync::ChainSpinLock &lock, Token token) -> bool {
        return lock.acquire_in_chain(token) == Result::Ok;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto release(sync::ChainSpinLock &lock) -> void {
        lock.release();
    }

    KTEST(PiChain, WalkLocksTheWholeChainAndPutsItBack) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        if (!build(*fixture)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        auto const token = concurrent::ChainLockTokenGenerator::next();
        usize taken = 0;
        usize left = 0;
        bool first = false;
        Result result = Result::Backoff;
        void const *cycle_at = &token;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            first = take_first(node_lock(*fixture, 0), token);
            if (first) {
                auto const walk =
                    OwnedWaitQueueTestAccess::lock_refusing_cycles(fixture->thread[0]);
                result = walk.result;
                cycle_at = walk.cycle_at;
                taken = held_under(*fixture, token);
                OwnedWaitQueueTestAccess::unlock(fixture->thread[0], nullptr);
                left = held_under(*fixture, token);
                release(node_lock(*fixture, 0));
            }
        }

        EXPECT_TRUE(first, "the first lock of an idle chain is free");
        EXPECT_TRUE(result == Result::Ok, "the walk takes the chain");
        EXPECT_TRUE(cycle_at == nullptr, "and met no cycle");
        EXPECT_EQ(taken, ALL, "every node of the chain is held under the walk's token");
        EXPECT_EQ(left, T0, "the release leaves only the first lock, which is the caller's");
        EXPECT_EQ(held_under(*fixture, token), usize{0}, "and the caller's goes with it");

        EXPECT_TRUE(tear_down(*fixture), "the parked threads come back");
        delete fixture;
    }

    KTEST(PiChain, AWalkFromAQueueTakesTheChainAfterIt) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        if (!build(*fixture)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        auto const token = concurrent::ChainLockTokenGenerator::next();
        usize taken = 0;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            if (take_first(node_lock(*fixture, 1), token)) {
                auto const walk =
                    OwnedWaitQueueTestAccess::lock_refusing_cycles(&fixture->queue[0]);
                EXPECT_TRUE(walk.result == Result::Ok, "the walk takes the chain");
                taken = held_under(*fixture, token);
                OwnedWaitQueueTestAccess::unlock(&fixture->queue[0], nullptr);
                release(node_lock(*fixture, 1));
            }
        }

        // Q0, T1, Q1, T2, Q2: the thread before the queue is not in the chain.
        EXPECT_EQ(taken, ALL & ~T0, "everything after the queue is held, and nothing before it");
        EXPECT_EQ(held_under(*fixture, token), usize{0}, "and everything is put back");

        EXPECT_TRUE(tear_down(*fixture), "the parked threads come back");
        delete fixture;
    }

    KTEST(PiChain, AStopPointLeavesTheRestHeld) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        if (!build(*fixture)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        auto const token = concurrent::ChainLockTokenGenerator::next();
        usize before_stop = 0;
        usize after_rest = 0;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            if (take_first(node_lock(*fixture, 0), token)) {
                auto const walk =
                    OwnedWaitQueueTestAccess::lock_refusing_cycles(fixture->thread[0]);
                EXPECT_TRUE(walk.result == Result::Ok, "the walk takes the chain");

                // Let go of what comes before T1, and nothing from T1 on.
                OwnedWaitQueueTestAccess::unlock(fixture->thread[0], fixture->thread[1]);
                before_stop = held_under(*fixture, token);

                // The rest is released from the node before it, which is what
                // a caller that stopped at T1 does next.
                OwnedWaitQueueTestAccess::unlock(fixture->thread[1], nullptr);
                after_rest = held_under(*fixture, token);

                release(node_lock(*fixture, 2));
                release(node_lock(*fixture, 0));
            }
        }

        EXPECT_EQ(before_stop, ALL & ~(1u << 1),
                  "all but Q0 are held: T0 is the caller's, "
                  "and T1 on is where the release stopped");
        EXPECT_EQ(after_rest, T0 | T1, "T0 and T1 stay held, and the rest is released");
        EXPECT_EQ(held_under(*fixture, token), usize{0}, "and then nothing is");

        EXPECT_TRUE(tear_down(*fixture), "the parked threads come back");
        delete fixture;
    }

    /// Q2 owned by |owner|, which closes a loop.
    auto close_loop(Fixture &fixture, Thread *owner) -> void {
        OwnedWaitQueueTestAccess::set_owner(fixture.queue[LENGTH - 1], owner);
    }

    KTEST(PiChain, ALoopIsRefusedOrStoppedAt) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        if (!build(*fixture)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        // Q2 is owned by T0: T0 -> Q0 -> T1 -> Q1 -> T2 -> Q2 -> T0.
        close_loop(*fixture, fixture->thread[0]);

        // Refused: the walk holds nothing but the lock it was given.
        {
            auto const token = concurrent::ChainLockTokenGenerator::next();
            Result result = Result::Ok;
            void const *cycle_at = fixture;
            usize left = 0;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                if (take_first(node_lock(*fixture, 0), token)) {
                    auto const walk =
                        OwnedWaitQueueTestAccess::lock_refusing_cycles(fixture->thread[0]);
                    result = walk.result;
                    cycle_at = walk.cycle_at;
                    left = held_under(*fixture, token);
                    release(node_lock(*fixture, 0));
                }
            }
            EXPECT_TRUE(result == Result::Cycle, "a loop back to the first node is refused");
            EXPECT_TRUE(cycle_at == nullptr, "with no place to report");
            EXPECT_EQ(left, T0, "and everything the walk took is back");
        }

        // Stopped at: everything is held, and the node it came back to is named.
        {
            auto const token = concurrent::ChainLockTokenGenerator::next();
            Result result = Result::Backoff;
            void const *cycle_at = nullptr;
            usize taken = 0;
            usize left = 0;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                if (take_first(node_lock(*fixture, 0), token)) {
                    auto const walk =
                        OwnedWaitQueueTestAccess::lock_stopping_at_cycles(fixture->thread[0]);
                    result = walk.result;
                    cycle_at = walk.cycle_at;
                    taken = held_under(*fixture, token);
                    OwnedWaitQueueTestAccess::unlock(fixture->thread[0], nullptr);
                    left = held_under(*fixture, token);
                    release(node_lock(*fixture, 0));
                }
            }
            EXPECT_TRUE(result == Result::Ok, "a loop is where the walk ends");
            EXPECT_TRUE(cycle_at == fixture->thread[0], "and it names the node it came back to");
            EXPECT_EQ(taken, ALL, "every node on the way is held");
            EXPECT_EQ(left, T0, "and the release does not take the first lock, nor loop for ever");
        }

        // The loop closes on a node in the middle, not on the first one.
        OwnedWaitQueueTestAccess::reset_owner(fixture->queue[LENGTH - 1]);
        close_loop(*fixture, fixture->thread[1]);
        {
            auto const token = concurrent::ChainLockTokenGenerator::next();
            void const *cycle_at = nullptr;
            usize taken = 0;
            usize left = 0;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                if (take_first(node_lock(*fixture, 0), token)) {
                    auto const walk =
                        OwnedWaitQueueTestAccess::lock_stopping_at_cycles(fixture->thread[0]);
                    cycle_at = walk.cycle_at;
                    taken = held_under(*fixture, token);
                    OwnedWaitQueueTestAccess::unlock(fixture->thread[0], nullptr);
                    left = held_under(*fixture, token);
                    release(node_lock(*fixture, 0));
                }
            }
            EXPECT_TRUE(cycle_at == fixture->thread[1], "a loop into the middle names the middle");
            EXPECT_EQ(taken, ALL, "every node on the way is held");
            EXPECT_EQ(left, T0, "and all of them are put back");
        }

        EXPECT_TRUE(tear_down(*fixture), "the parked threads come back");
        delete fixture;
    }

    KTEST(PiChain, AnOlderHolderMakesTheWalkGiveWay) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        if (!build(*fixture)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        // |older| is drawn first, so it outranks |walk|, and holds Q1.
        auto const older = concurrent::ChainLockTokenGenerator::next();
        auto const walk_token = concurrent::ChainLockTokenGenerator::next();

        Result result = Result::Ok;
        void const *cycle_at = fixture;
        usize walk_held = 0;
        usize older_held = 0;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            if (take_first(node_lock(*fixture, 3), older) &&
                take_first(node_lock(*fixture, 0), walk_token)) {
                auto const walk =
                    OwnedWaitQueueTestAccess::lock_refusing_cycles(fixture->thread[0]);
                result = walk.result;
                cycle_at = walk.cycle_at;
                walk_held = held_under(*fixture, walk_token);
                older_held = held_under(*fixture, older);
                release(node_lock(*fixture, 0));
                release(node_lock(*fixture, 3));
            }
        }

        EXPECT_TRUE(result == Result::Backoff, "a lock held by an older token is not waited for");
        EXPECT_TRUE(cycle_at == nullptr, "and is not a loop");
        EXPECT_EQ(walk_held, T0, "the walk gave back Q0 and T1 and holds only its first lock");
        EXPECT_EQ(older_held, usize{1} << 3, "the older holder is where it was");

        EXPECT_TRUE(tear_down(*fixture), "the parked threads come back");
        delete fixture;
    }

    /// One walk of the chain the way it runs: T0 first. Gives way as often as
    /// it is told to and begins again under the same token.
    auto walk_forward(Fixture &fixture) -> void {
        auto const token = concurrent::ChainLockTokenGenerator::next();
        while (true) {
            arch::AutoInterruptDisabler const no_interrupts;
            // Nothing is held yet: giving way is only waiting.
            if (!take_first(node_lock(fixture, 0), token)) {
                continue;
            }
            auto const walk = OwnedWaitQueueTestAccess::lock_refusing_cycles(fixture.thread[0]);
            if (walk.result != Result::Ok) {
                release(node_lock(fixture, 0));
                fixture.gave_way.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            auto const before = fixture.counter;
            arch::spin_hint();
            fixture.counter = before + 1;

            OwnedWaitQueueTestAccess::unlock(fixture.thread[0], nullptr);
            release(node_lock(fixture, 0));
            return;
        }
    }

    /// One walk the other way round at its start: Q0, then T0, then the chain
    /// after Q0.
    auto walk_backward(Fixture &fixture) -> void {
        auto const token = concurrent::ChainLockTokenGenerator::next();
        while (true) {
            arch::AutoInterruptDisabler const no_interrupts;
            if (!take_first(node_lock(fixture, 1), token)) {
                continue;
            }
            if (node_lock(fixture, 0).acquire_in_chain(token) != Result::Ok) {
                release(node_lock(fixture, 1));
                fixture.gave_way.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            auto const walk = OwnedWaitQueueTestAccess::lock_refusing_cycles(&fixture.queue[0]);
            if (walk.result != Result::Ok) {
                release(node_lock(fixture, 0));
                release(node_lock(fixture, 1));
                fixture.gave_way.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            auto const before = fixture.counter;
            arch::spin_hint();
            fixture.counter = before + 1;

            OwnedWaitQueueTestAccess::unlock(&fixture.queue[0], nullptr);
            release(node_lock(fixture, 0));
            release(node_lock(fixture, 1));
            return;
        }
    }

    struct WorkerArg {
        Fixture *fixture;
        bool forward;
    };

    auto worker_routine(void *arg) -> i32 {
        auto const worker = *static_cast<WorkerArg *>(arg);
        for (usize i = 0; i < ROUNDS; ++i) {
            if (worker.forward) {
                walk_forward(*worker.fixture);
            } else {
                walk_backward(*worker.fixture);
            }
        }

        // The last thing this thread does with the fixture.
        worker.fixture->finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    KTEST(PiChain, OppositeWalksExcludeEachOther) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        auto const num_workers = num_cpus < 4 ? usize{2} : usize{4};

        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        if (!build(*fixture)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        WorkerArg args[4] = {};
        auto const started = time::SteadyClock::now();
        for (usize i = 0; i < num_workers; ++i) {
            args[i] = WorkerArg{fixture, i % 2 == 0};
            auto *const thread =
                Thread::spawn("pi-chain-walker", worker_routine, &args[i], task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(thread, "spawn worker {}", i);
            thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i % num_cpus)));
            auto _ = thread->detach();
            auto _ = thread->resume();
        }

        while (fixture->finished.load(std::memory_order_acquire) < num_workers &&
               !timed_out(started)) {
            auto _ = Thread::Current::sleep_for(Milliseconds(10), task::Interruptible::No);
        }
        auto const elapsed = time::SteadyClock::now() - started;

        auto const finished = fixture->finished.load(std::memory_order_acquire);
        if (finished < num_workers) {
            log::error("pichain: STUCK -- {}/{} walks finished after {} ms", finished, num_workers,
                       duration_cast<Milliseconds>(elapsed).count());
            FAIL("every walk finishes before the timeout; leaking the fixture");
        }

        auto const counter = fixture->counter;
        auto const gave_way = fixture->gave_way.load(std::memory_order_relaxed);
        auto const all_back = tear_down(*fixture);
        if (all_back) {
            // |args| live in this frame, and the workers are done with them.
            delete fixture;
        }

        EXPECT_EQ(counter, ROUNDS * num_workers,
                  "no increment is lost, so no two walks held the chain at once");
        EXPECT_TRUE(all_back, "the parked threads come back");
        log::info("pichain: {} rounds x {} walks, {} gave way, in {} us", ROUNDS, num_workers,
                  gave_way, duration_cast<Microseconds>(elapsed).count());
    }
} // namespace
} // namespace ours
