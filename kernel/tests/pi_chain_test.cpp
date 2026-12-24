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
// PiPropagate: the weight an edge adds or removes travelling down the chain.
// The same chain is given weights (the threads are spawned at different
// priorities), edges are added and removed one at a time in several orders,
// and after each one every figure of the chain -- each queue's inherited
// weight, each thread's inherited and effective weight, each waiter's record
// of what it has added -- is compared with the figure worked out from scratch
// out of the base weights and the edges that exist. A figure that drifted
// shows at the step that drifted it.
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
#include <ours/sync/mutex.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "chain_spin_lock_test_access.hpp"
#include "mutex_test_access.hpp"
#include "owned_wait_queue_test_access.hpp"
#include "scheduler_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using Locks = sync::ChainSpinLockTestAccess;
    using Transaction = kconcurrent::ChainLockTransaction;
    using sync::MutexTestAccess;
    using task::OwnedWaitQueue;
    using task::OwnedWaitQueueTestAccess;
    using task::SchedulerTestAccess;
    using task::Thread;
    using Token = sync::ChainSpinLockTestAccess::Token;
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
        /// What the threads are spawned at, which the propagation tests vary.
        usize priority[LENGTH] = {task::DEFAULT_PRIORITY, task::DEFAULT_PRIORITY,
                                  task::DEFAULT_PRIORITY};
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

        fixture.woken.fetch_add(1, std::memory_order_release);
        return 0;
    }

    /// Whether the test has to stop waiting for something that does not come.
    auto timed_out(TimePoint started) -> bool {
        return time::SteadyClock::now() >= started + STUCK_AFTER;
    }

    /// Parks LENGTH threads on LENGTH queues and waits until each is on its
    /// queue. Null if one did not arrive: the caller leaks the fixture.
    auto build(Fixture &fixture, bool const link_owners = true) -> bool {
        for (usize i = 0; i < LENGTH; ++i) {
            fixture.slot[i] = Slot{&fixture, i};
            auto *const thread = Thread::spawn("pi-chain-parked", parked_routine, &fixture.slot[i],
                                               fixture.priority[i]);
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

            // It is in the queue, and holds its PI lock until its CPU has switched to another
            // thread. A walk that met the lock before then would be told to back off.
            Guard<sync::ChainSpinLock, lockdep::IrqSave> const switched_out{
                fixture.thread[i]->get_pi_lock()};
        }

        // Queue i is owned by thread i + 1: the chain runs through all of them.
        if (link_owners) {
            for (usize i = 0; i + 1 < LENGTH; ++i) {
                OwnedWaitQueueTestAccess::set_owner(fixture.queue[i], fixture.thread[i + 1]);
            }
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
            auto _ = fixture.queue[i].wake_threads(1, OwnedWaitQueue::default_wake_hook(),
                                                   OwnedWaitQueue::WakeOption::None);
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
            if (Locks::token_of(node_lock(fixture, n)) == token) {
                mask |= usize{1} << n;
            }
        }
        return mask;
    }

    constexpr usize ALL = (usize{1} << NODES) - 1;
    constexpr usize T0 = 1u << 0;
    constexpr usize T1 = 1u << 2;

    /// Takes the first lock of a walk, which a walk's caller holds already.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto take_first(sync::ChainSpinLock &lock) -> bool {
        return lock.acquire_in_chain() == Result::Ok;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto take_alone(sync::ChainSpinLock &lock) -> void {
        lock.acquire_first_in_chain();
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

        Token token{};
        usize taken = 0;
        usize left = 0;
        bool first = false;
        Result result = Result::Backoff;
        void const *cycle_at = &token;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            Transaction transaction;
            token = transaction.token();
            first = take_first(node_lock(*fixture, 0));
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

        Token token{};
        usize taken = 0;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            Transaction transaction;
            token = transaction.token();
            if (take_first(node_lock(*fixture, 1))) {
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

        Token token{};
        usize before_stop = 0;
        usize after_rest = 0;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            Transaction transaction;
            token = transaction.token();
            if (take_first(node_lock(*fixture, 0))) {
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
            Token token{};
            Result result = Result::Ok;
            void const *cycle_at = fixture;
            usize left = 0;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                Transaction transaction;
                token = transaction.token();
                if (take_first(node_lock(*fixture, 0))) {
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
            Token token{};
            Result result = Result::Backoff;
            void const *cycle_at = nullptr;
            bool walk_took = true;
            usize taken = 0;
            usize left = 0;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                Transaction transaction;
                token = transaction.token();
                if (take_first(node_lock(*fixture, 0))) {
                    auto const walk =
                        OwnedWaitQueueTestAccess::lock_stopping_at_cycles(fixture->thread[0]);
                    result = walk.result;
                    cycle_at = walk.cycle_at;
                    walk_took = walk.walk_took_cycle_node;
                    taken = held_under(*fixture, token);
                    OwnedWaitQueueTestAccess::unlock(fixture->thread[0], walk.stop_point());
                    left = held_under(*fixture, token);
                    release(node_lock(*fixture, 0));
                }
            }
            EXPECT_TRUE(result == Result::Ok, "a loop is where the walk ends");
            EXPECT_TRUE(cycle_at == fixture->thread[0], "and it names the node it came back to");
            EXPECT_FALSE(walk_took, "which is the caller's, the walk's first");
            EXPECT_EQ(taken, ALL, "every node on the way is held");
            EXPECT_EQ(left, T0, "and the release does not take the first lock, nor loop for ever");
        }

        // The loop closes on a node in the middle, not on the first one.
        OwnedWaitQueueTestAccess::reset_owner(fixture->queue[LENGTH - 1]);
        close_loop(*fixture, fixture->thread[1]);
        {
            Token token{};
            void const *cycle_at = nullptr;
            bool walk_took = false;
            usize taken = 0;
            usize left = 0;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                Transaction transaction;
                token = transaction.token();
                if (take_first(node_lock(*fixture, 0))) {
                    auto const walk =
                        OwnedWaitQueueTestAccess::lock_stopping_at_cycles(fixture->thread[0]);
                    cycle_at = walk.cycle_at;
                    walk_took = walk.walk_took_cycle_node;
                    taken = held_under(*fixture, token);
                    OwnedWaitQueueTestAccess::unlock(fixture->thread[0], walk.stop_point());
                    left = held_under(*fixture, token);
                    release(node_lock(*fixture, 0));
                }
            }
            EXPECT_TRUE(cycle_at == fixture->thread[1], "a loop into the middle names the middle");
            EXPECT_TRUE(walk_took, "which the walk took on its way there");
            EXPECT_EQ(taken, ALL, "every node on the way is held");
            EXPECT_EQ(left, T0, "and all of them are put back");
        }

        // Refused in the middle: what the walk took after the node the loop
        // closes on is its own too, and goes back with the rest.
        {
            Token token{};
            Result result = Result::Ok;
            usize left = ALL;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                Transaction transaction;
                token = transaction.token();
                if (take_first(node_lock(*fixture, 0))) {
                    auto const walk =
                        OwnedWaitQueueTestAccess::lock_refusing_cycles(fixture->thread[0]);
                    result = walk.result;
                    left = held_under(*fixture, token);
                    release(node_lock(*fixture, 0));
                }
            }
            EXPECT_TRUE(result == Result::Cycle, "a loop into the middle is refused");
            EXPECT_EQ(left, T0, "and leaves nothing held but the first lock");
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
        auto const older = Locks::draw();
        Token walk_token{};

        Result result = Result::Ok;
        void const *cycle_at = fixture;
        usize walk_held = 0;
        usize older_held = 0;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            Transaction transaction;
            walk_token = transaction.token();
            if (Locks::hold(node_lock(*fixture, 3), older) == Result::Ok &&
                take_first(node_lock(*fixture, 0))) {
                auto const walk =
                    OwnedWaitQueueTestAccess::lock_refusing_cycles(fixture->thread[0]);
                result = walk.result;
                cycle_at = walk.cycle_at;
                walk_held = held_under(*fixture, walk_token);
                older_held = held_under(*fixture, older);
                release(node_lock(*fixture, 0));
                Locks::drop(node_lock(*fixture, 3));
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
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto walk_forward(Fixture &fixture) -> void {
        auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
            // Nothing is held yet: giving way is only waiting.
            if (!take_first(node_lock(fixture, 0))) {
                return Transaction::Action::Backoff;
            }
            auto const walk = OwnedWaitQueueTestAccess::lock_refusing_cycles(fixture.thread[0]);
            if (walk.result != Result::Ok) {
                release(node_lock(fixture, 0));
                fixture.gave_way.fetch_add(1, std::memory_order_relaxed);
                return Transaction::Action::Backoff;
            }

            auto const before = fixture.counter;
            arch::spin_hint();
            fixture.counter = before + 1;

            OwnedWaitQueueTestAccess::unlock(fixture.thread[0], nullptr);
            release(node_lock(fixture, 0));
            return Transaction::Done{};
        };
        Transaction::until_done(lockdep::IrqSave{}, attempt);
    }

    /// One walk the other way round at its start: Q0, then T0, then the chain
    /// after Q0.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto walk_backward(Fixture &fixture) -> void {
        auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
            if (!take_first(node_lock(fixture, 1))) {
                return Transaction::Action::Backoff;
            }
            if (node_lock(fixture, 0).acquire_in_chain() != Result::Ok) {
                release(node_lock(fixture, 1));
                fixture.gave_way.fetch_add(1, std::memory_order_relaxed);
                return Transaction::Action::Backoff;
            }
            auto const walk = OwnedWaitQueueTestAccess::lock_refusing_cycles(&fixture.queue[0]);
            if (walk.result != Result::Ok) {
                release(node_lock(fixture, 0));
                release(node_lock(fixture, 1));
                fixture.gave_way.fetch_add(1, std::memory_order_relaxed);
                return Transaction::Action::Backoff;
            }

            auto const before = fixture.counter;
            arch::spin_hint();
            fixture.counter = before + 1;

            OwnedWaitQueueTestAccess::unlock(&fixture.queue[0], nullptr);
            release(node_lock(fixture, 0));
            release(node_lock(fixture, 1));
            return Transaction::Done{};
        };
        Transaction::until_done(lockdep::IrqSave{}, attempt);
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

    using task::Weight;

    /// Which edges the test has added so far.
    struct Edges {
        /// T[i] waits in Q[i] and has added its weight to it.
        bool waits[LENGTH] = {};
        /// Q[i] is owned by T[i + 1].
        bool owns[LENGTH - 1] = {};
        /// What T[i] inherits from queues outside the chain it owns.
        Weight extra[LENGTH] = {};
    };

    /// Every figure of the chain, and the record of each waiter.
    struct Figures {
        Weight inherited[LENGTH] = {};
        Weight effective[LENGTH] = {};
        Weight ipv[LENGTH] = {};
        Weight record[LENGTH] = {};
    };

    /// The figures worked out from nothing but the threads' base weights and
    /// the edges that exist, which is what a propagation has to agree with.
    auto worked_out(Fixture &fixture, Edges const &edges) -> Figures {
        Figures figures;
        for (usize i = 0; i < LENGTH; ++i) {
            figures.inherited[i] = edges.extra[i];
            if (i > 0 && edges.owns[i - 1]) {
                figures.inherited[i] += figures.ipv[i - 1];
            }
            figures.effective[i] =
                OwnedWaitQueueTestAccess::profile_of(*fixture.thread[i]).base.weight +
                figures.inherited[i];
            if (edges.waits[i]) {
                figures.ipv[i] = figures.effective[i];
                figures.record[i] = figures.effective[i];
            }
        }
        return figures;
    }

    auto written(Fixture &fixture) -> Figures {
        Figures figures;
        for (usize i = 0; i < LENGTH; ++i) {
            auto const &profile = OwnedWaitQueueTestAccess::profile_of(*fixture.thread[i]);
            figures.inherited[i] = profile.inherited.inherited_weight;
            figures.effective[i] = profile.effective.weight;
            figures.ipv[i] = OwnedWaitQueueTestAccess::ipv(fixture.queue[i]);
            figures.record[i] = fixture.thread[i]->waiter_state().pi_contribution();
        }
        return figures;
    }

    /// Whether what the propagations wrote is what the edges add up to; says
    /// which figure is off when it is not.
    auto agrees(Fixture &fixture, Edges const &edges, char const *after) -> bool {
        auto const want = worked_out(fixture, edges);
        auto const have = written(fixture);
        bool agrees = true;
        for (usize i = 0; i < LENGTH; ++i) {
            if (want.inherited[i] != have.inherited[i] || want.effective[i] != have.effective[i] ||
                want.ipv[i] != have.ipv[i] || want.record[i] != have.record[i]) {
                agrees = false;
                log::error("pipropagate: after {}: node {} inherited {}/{} effective {}/{} "
                           "queue {}/{} record {}/{} (written/worked out, raw)",
                           after, i, have.inherited[i].raw(), want.inherited[i].raw(),
                           have.effective[i].raw(), want.effective[i].raw(), have.ipv[i].raw(),
                           want.ipv[i].raw(), have.record[i].raw(), want.record[i].raw());
            }
        }
        return agrees;
    }

    /// Takes |first| and then |second|, or neither. A CPU that switches to a thread, or reschedules
    /// the one it runs, holds the thread's PI lock for a moment, and an older holder answers "back
    /// off": the attempt then starts again under the same token, as the kernel's do.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto take_both(sync::ChainSpinLock &first, sync::ChainSpinLock &second) -> bool {
        first.acquire_first_in_chain();
        if (second.acquire_in_chain() != Result::Ok) {
            first.release();
            return false;
        }
        return true;
    }

    /// Adds or removes the edge from thread |i| to the queue it waits in, with
    /// the chain after it held under the token of its lock, as the park path
    /// will hold it. False if the walk refused the chain.
    template <bool Add>
    TA_NO_THREAD_SAFETY_ANALYSIS auto change_waiter_edge(Fixture &fixture, usize const i) -> bool {
        auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<bool> {
            auto &start = node_lock(fixture, 2 * i);
            start.acquire_first_in_chain();
            auto walk = OwnedWaitQueueTestAccess::lock_stopping_at_cycles(fixture.thread[i]);
            if (walk.result == Result::Backoff) {
                release(start);
                return Transaction::Action::Backoff;
            }

            bool const held = walk.result == Result::Ok;
            if (held) {
                if constexpr (Add) {
                    OwnedWaitQueueTestAccess::add_edge(*fixture.thread[i], fixture.queue[i],
                                                       walk.cycle_at);
                } else {
                    OwnedWaitQueueTestAccess::remove_edge(*fixture.thread[i], fixture.queue[i],
                                                          walk.cycle_at);
                }
                OwnedWaitQueueTestAccess::unlock(fixture.thread[i], nullptr);
            }
            release(start);
            return held;
        };
        return Transaction::until_done(lockdep::IrqSave{}, attempt);
    }

    /// The same for the edge from queue |q| to its owner, thread |t|. The
    /// queue's lock is the caller's, then the owner's under the same token,
    /// then the chain after the owner.
    template <bool Add>
    TA_NO_THREAD_SAFETY_ANALYSIS auto change_owner_edge(Fixture &fixture, usize const q,
                                                        usize const t) -> bool {
        auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<bool> {
            auto &queue_lock = node_lock(fixture, 2 * q + 1);
            auto &owner_lock = node_lock(fixture, 2 * t);
            if (!take_both(queue_lock, owner_lock)) {
                return Transaction::Action::Backoff;
            }
            auto walk = OwnedWaitQueueTestAccess::lock_stopping_at_cycles(fixture.thread[t]);
            if (walk.result == Result::Backoff) {
                release(owner_lock);
                release(queue_lock);
                return Transaction::Action::Backoff;
            }

            bool const held = walk.result == Result::Ok;
            if (held) {
                if constexpr (Add) {
                    OwnedWaitQueueTestAccess::add_edge(fixture.queue[q], *fixture.thread[t],
                                                       walk.cycle_at);
                } else {
                    OwnedWaitQueueTestAccess::remove_edge(fixture.queue[q], *fixture.thread[t],
                                                          walk.cycle_at);
                }
                // A loop that closes on the queue the caller started from
                // comes back to a lock the walk did not take, which the walk
                // says, and which stays held.
                OwnedWaitQueueTestAccess::unlock(fixture.thread[t], walk.stop_point());
            }
            release(owner_lock);
            release(queue_lock);
            return held;
        };
        return Transaction::until_done(lockdep::IrqSave{}, attempt);
    }

    struct Step {
        bool owner;
        bool add;
        usize index;
        char const *label;
    };

    auto apply(Fixture &fixture, Edges &edges, Step const &step) -> bool {
        bool held = false;
        if (step.owner) {
            if (step.add) {
                held = change_owner_edge<true>(fixture, step.index, step.index + 1);
            } else {
                held = change_owner_edge<false>(fixture, step.index, step.index + 1);
            }
            edges.owns[step.index] = step.add;
        } else {
            if (step.add) {
                held = change_waiter_edge<true>(fixture, step.index);
            } else {
                held = change_waiter_edge<false>(fixture, step.index);
            }
            edges.waits[step.index] = step.add;
        }
        return held && agrees(fixture, edges, step.label);
    }

    /// Weights that differ at every thread: the head of the chain is the
    /// heaviest.
    auto weigh_unevenly(Fixture &fixture) -> void {
        fixture.priority[0] = task::DEFAULT_PRIORITY + 8;
        fixture.priority[1] = task::DEFAULT_PRIORITY + 4;
        fixture.priority[2] = task::DEFAULT_PRIORITY;
    }

    KTEST(PiPropagate, AddedAndRemovedEdgesCarryTheWeightDownTheChain) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        weigh_unevenly(*fixture);
        if (!build(*fixture, false)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        // Owners first, so each waiter's weight meets a chain that is there;
        // a waiter in the middle leaves first.
        constexpr Step OWNERS_FIRST[] = {
            {true, true, 0, "owner of Q0 added"},
            {true, true, 1, "owner of Q1 added"},
            {false, true, 0, "T0 waits"},
            {false, true, 1, "T1 waits"},
            {false, true, 2, "T2 waits"},
            {false, false, 1, "T1 stops waiting"},
            {false, false, 2, "T2 stops waiting"},
            {false, false, 0, "T0 stops waiting"},
            {true, false, 1, "owner of Q1 removed"},
            {true, false, 0, "owner of Q0 removed"},
        };
        // Waiters first, from the tail, so the owners that come after find
        // queues with weight in them, and take it along.
        constexpr Step WAITERS_FIRST[] = {
            {false, true, 2, "T2 waits"},
            {false, true, 1, "T1 waits"},
            {false, true, 0, "T0 waits"},
            {true, true, 1, "owner of Q1 added with weight in it"},
            {true, true, 0, "owner of Q0 added with weight in it"},
            {true, false, 0, "owner of Q0 removed with weight in it"},
            {true, false, 1, "owner of Q1 removed with weight in it"},
            {false, false, 0, "T0 stops waiting"},
            {false, false, 1, "T1 stops waiting"},
            {false, false, 2, "T2 stops waiting"},
        };

        Edges edges;
        bool every_step_agrees = true;
        for (auto const &step: OWNERS_FIRST) {
            every_step_agrees = apply(*fixture, edges, step) && every_step_agrees;
        }
        for (auto const &step: WAITERS_FIRST) {
            every_step_agrees = apply(*fixture, edges, step) && every_step_agrees;
        }
        EXPECT_TRUE(every_step_agrees,
                    "after every edge the figures are the ones worked out from the edges");

        // The wake path removes an edge that was never added: it takes nothing.
        EXPECT_TRUE(fixture->thread[0]->waiter_state().pi_contribution() == Weight{},
                    "with every edge removed no waiter holds a record");

        EXPECT_TRUE(tear_down(*fixture), "the parked threads come back");
        delete fixture;
    }

    KTEST(PiPropagate, AnOverriddenBaseWeightIsCarriedOn) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        weigh_unevenly(*fixture);
        if (!build(*fixture, false)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        constexpr Step LINK[] = {
            {true, true, 0, "owner of Q0 added"}, {true, true, 1, "owner of Q1 added"},
            {false, true, 0, "T0 waits"},         {false, true, 1, "T1 waits"},
            {false, true, 2, "T2 waits"},
        };
        Edges edges;
        bool every_step_agrees = true;
        for (auto const &step: LINK) {
            every_step_agrees = apply(*fixture, edges, step) && every_step_agrees;
        }

        // The head, then the middle, then a thread that has added nothing.
        fixture->thread[0]->override_base_profile(
            task::BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY + 2)});
        every_step_agrees =
            agrees(*fixture, edges, "the head's base replaced") && every_step_agrees;

        fixture->thread[1]->override_base_profile(
            task::BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY + 10)});
        every_step_agrees =
            agrees(*fixture, edges, "the middle's base replaced") && every_step_agrees;

        every_step_agrees =
            apply(*fixture, edges, {false, false, 1, "T1 stops waiting"}) && every_step_agrees;
        fixture->thread[1]->override_base_profile(
            task::BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY)});
        every_step_agrees =
            agrees(*fixture, edges, "the base of a thread that waits for nobody replaced") &&
            every_step_agrees;
        EXPECT_TRUE(every_step_agrees,
                    "a replaced base weight reaches exactly what waits behind it");

        constexpr Step UNLINK[] = {
            {false, false, 0, "T0 stops waiting"},
            {false, false, 2, "T2 stops waiting"},
            {true, false, 1, "owner of Q1 removed"},
            {true, false, 0, "owner of Q0 removed"},
        };
        for (auto const &step: UNLINK) {
            every_step_agrees = apply(*fixture, edges, step) && every_step_agrees;
        }
        EXPECT_TRUE(every_step_agrees, "and it comes back out");

        EXPECT_TRUE(tear_down(*fixture), "the parked threads come back");
        delete fixture;
    }

    KTEST(PiPropagate, AWeightGoesRoundALoopOnce) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        weigh_unevenly(*fixture);
        if (!build(*fixture, false)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        constexpr Step LINK[] = {
            {true, true, 0, "owner of Q0 added"}, {true, true, 1, "owner of Q1 added"},
            {false, true, 0, "T0 waits"},         {false, true, 1, "T1 waits"},
            {false, true, 2, "T2 waits"},
        };
        Edges edges;
        bool every_step_agrees = true;
        for (auto const &step: LINK) {
            every_step_agrees = apply(*fixture, edges, step) && every_step_agrees;
        }
        auto const before = written(*fixture);
        auto const lap = before.ipv[2];

        // Q2 owned by T0 closes the chain on itself. The walk reports the
        // loop, the propagation goes once round it and stops.
        EXPECT_TRUE(change_owner_edge<true>(*fixture, 2, 0), "the loop's edge is added");
        auto const looped = written(*fixture);
        auto const base1 = OwnedWaitQueueTestAccess::profile_of(*fixture->thread[1]).base.weight;
        auto const base2 = OwnedWaitQueueTestAccess::profile_of(*fixture->thread[2]).base.weight;
        EXPECT_TRUE(looped.inherited[0] == lap, "the head inherits the loop's weight once");
        EXPECT_TRUE(looped.inherited[1] == before.ipv[0] + lap,
                    "and passes that, with its own, on");
        EXPECT_TRUE(looped.inherited[2] == before.ipv[1] + lap, "and so on");
        EXPECT_TRUE(looped.record[2] == base2 + looped.inherited[2],
                    "the tail has added what it weighs now");
        EXPECT_TRUE(looped.ipv[2] == lap, "the queue the loop closes on is not written again");
        static_cast<void>(base1);

        EXPECT_TRUE(change_owner_edge<false>(*fixture, 2, 0), "the loop's edge is removed");
        every_step_agrees = agrees(*fixture, edges, "the loop's edge removed") && every_step_agrees;
        EXPECT_TRUE(every_step_agrees, "and the chain is as it was");

        constexpr Step UNLINK[] = {
            {false, false, 0, "T0 stops waiting"},   {false, false, 1, "T1 stops waiting"},
            {false, false, 2, "T2 stops waiting"},   {true, false, 1, "owner of Q1 removed"},
            {true, false, 0, "owner of Q0 removed"},
        };
        for (auto const &step: UNLINK) {
            every_step_agrees = apply(*fixture, edges, step) && every_step_agrees;
        }
        EXPECT_TRUE(every_step_agrees, "and comes apart");

        EXPECT_TRUE(tear_down(*fixture), "the parked threads come back");
        delete fixture;
    }

    struct RunnerCase {
        std::atomic<bool> stop{false};
        std::atomic<bool> finished{false};
    };

    auto runner_routine(void *arg) -> i32 {
        auto &runner = *static_cast<RunnerCase *>(arg);
        while (!runner.stop.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        runner.finished.store(true, std::memory_order_release);
        return 0;
    }

    /// The end of the chain is a thread that runs, on a CPU of its own, with
    /// its place in that CPU's run queue: its weight changes under it, and the
    /// run queue's accounting has to follow.
    KTEST(PiPropagate, TheOwnerRunningOnAnotherCpuIsPlacedAgain) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }

        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        auto *const runner = new (mm::ALLOC_KERNEL) RunnerCase{};
        ASSERT_NONNULL(runner, "allocate the runner");
        weigh_unevenly(*fixture);
        if (!build(*fixture, false)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        auto *const thread =
            Thread::spawn("pi-propagate-runner", runner_routine, runner, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread, "spawn the runner");
        thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(1)));
        auto _ = thread->detach();
        auto _ = thread->resume();

        constexpr Step LINK[] = {
            {true, true, 0, "owner of Q0 added"}, {true, true, 1, "owner of Q1 added"},
            {false, true, 0, "T0 waits"},         {false, true, 1, "T1 waits"},
            {false, true, 2, "T2 waits"},
        };
        Edges edges;
        bool every_step_agrees = true;
        for (auto const &step: LINK) {
            every_step_agrees = apply(*fixture, edges, step) && every_step_agrees;
        }

        // The runner owns the last queue: the whole chain's weight lands on it.
        auto &last_queue_lock = node_lock(*fixture, 2 * (LENGTH - 1) + 1);
        auto &runner_lock = thread->get_pi_lock().lock();
        auto const take_runner = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
            if (!take_both(last_queue_lock, runner_lock)) {
                return Transaction::Action::Backoff;
            }
            auto const walk = OwnedWaitQueueTestAccess::lock_stopping_at_cycles(thread);
            EXPECT_TRUE(walk.result == Result::Ok, "a thread that waits for nobody ends the chain");
            OwnedWaitQueueTestAccess::add_edge(fixture->queue[LENGTH - 1], *thread, walk.cycle_at);
            OwnedWaitQueueTestAccess::unlock(thread, nullptr);
            release(runner_lock);
            release(last_queue_lock);
            return Transaction::Done{};
        };
        Transaction::until_done(lockdep::IrqSave{}, take_runner);

        auto const want = worked_out(*fixture, edges);
        auto const &profile = OwnedWaitQueueTestAccess::profile_of(*thread);
        EXPECT_TRUE(profile.inherited.inherited_weight == want.ipv[LENGTH - 1],
                    "the runner inherits what waits behind the last queue");
        EXPECT_TRUE(profile.effective.weight == profile.base.weight + want.ipv[LENGTH - 1],
                    "and runs at its own weight and that");

        auto const let_runner_go = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
            if (!take_both(last_queue_lock, runner_lock)) {
                return Transaction::Action::Backoff;
            }
            OwnedWaitQueueTestAccess::remove_edge(fixture->queue[LENGTH - 1], *thread, nullptr);
            release(runner_lock);
            release(last_queue_lock);
            return Transaction::Done{};
        };
        Transaction::until_done(lockdep::IrqSave{}, let_runner_go);
        EXPECT_TRUE(profile.inherited.inherited_weight == Weight{},
                    "the runner gives it back when the queue is let go");
        EXPECT_TRUE(profile.effective.weight == profile.base.weight, "and runs at its own again");

        constexpr Step UNLINK[] = {
            {false, false, 0, "T0 stops waiting"},   {false, false, 1, "T1 stops waiting"},
            {false, false, 2, "T2 stops waiting"},   {true, false, 1, "owner of Q1 removed"},
            {true, false, 0, "owner of Q0 removed"},
        };
        for (auto const &step: UNLINK) {
            every_step_agrees = apply(*fixture, edges, step) && every_step_agrees;
        }
        EXPECT_TRUE(every_step_agrees, "every other node agrees at every step");

        runner->stop.store(true, std::memory_order_release);
        auto const started = time::SteadyClock::now();
        while (!runner->finished.load(std::memory_order_acquire) && !timed_out(started)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        auto const runner_done = runner->finished.load(std::memory_order_acquire);
        EXPECT_TRUE(runner_done, "the runner finishes");

        auto const all_back = tear_down(*fixture);
        EXPECT_TRUE(all_back, "the parked threads come back");
        if (all_back && runner_done) {
            delete fixture;
            delete runner;
        }
    }

    /// The walk from a thread parked in a plain queue and a notify of that
    /// queue on two CPUs, in the one order that matters: the walk has read
    /// the thread's queue, and the notify takes the thread off it before the
    /// walk holds it. Only a plain queue's notify can: it takes a waiter off
    /// under the queue's lock alone, where a wake of an owned queue holds the
    /// waiter's PI lock too, which the walk has.
    struct WakeRace {
        task::WaitQueue queue;
        Thread *thread = nullptr;
        std::atomic<bool> parked_back{false};

        Token walk_token{};
        std::atomic<bool> notifier_runs{false};
        std::atomic<bool> token_drawn{false};
        std::atomic<bool> queue_held{false};
        std::atomic<bool> walking{false};
        std::atomic<usize> finished{0};

        /// Written by the walker before it counts itself finished.
        Result result = Result::Backoff;
        bool walk_holds_the_queue = true;
    };

    /// Long enough that the walk has read the thread's queue and is waiting
    /// for its lock, which it does within a few instructions of saying it is
    /// walking.
    constexpr auto WAKE_DELAY = Milliseconds(100);

    /// Parks in the plain queue.
    auto plain_parked_routine(void *arg) -> i32 {
        auto &race = *static_cast<WakeRace *>(arg);
        auto *const curr = Thread::Current::get();
        auto _ = race.queue.park_thread(curr, time::Deadline::infinite(), task::ThreadSignals::None,
                                        task::Interruptible::No);

        race.parked_back.store(true, std::memory_order_release);
        return 0;
    }

    auto race_notifier(void *arg) -> i32 {
        auto &race = *static_cast<WakeRace *>(arg);
        race.notifier_runs.store(true, std::memory_order_release);
        while (!race.token_drawn.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        ustl::Option<Thread::UnparkList> batch;
        {
            // A lone acquisition's transaction begins now, after the walk's: the
            // walk is the older, and waits for this lock rather than giving
            // way.
            Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{race.queue.get_lock()};
            race.queue_held.store(true, std::memory_order_release);
            auto const started = time::SteadyClock::now();
            while (!race.walking.load(std::memory_order_acquire) && !timed_out(started)) {
                arch::spin_hint();
            }
            auto const walking_since = time::SteadyClock::now();
            while (time::SteadyClock::now() < walking_since + WAKE_DELAY) {
                arch::spin_hint();
            }
            batch = race.queue.lock_for_notify_one<Thread::UnparkList>(Status::Ok);
        }
        // As an event wakes what it collected: this waits for the thread's PI
        // lock, which the walk holds until it is done.
        if (batch) {
            task::Scheduler::unpark_thread(ustl::move(*batch));
        }

        race.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto race_walker(void *arg) -> i32 {
        auto &race = *static_cast<WakeRace *>(arg);
        // Interrupts stay off from the transaction's start, so it starts once nothing this thread
        // waits for needs this CPU.
        while (!race.notifier_runs.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        {
            arch::AutoInterruptDisabler const no_interrupts;
            Transaction transaction;
            race.walk_token = transaction.token();
            race.token_drawn.store(true, std::memory_order_release);
            while (!race.queue_held.load(std::memory_order_acquire)) {
                arch::spin_hint();
            }

            auto &start = race.thread->get_pi_lock().lock();
            start.acquire_first_in_chain();
            race.walking.store(true, std::memory_order_release);
            auto const walk = OwnedWaitQueueTestAccess::lock_refusing_cycles(race.thread);
            race.result = walk.result;
            race.walk_holds_the_queue =
                Locks::token_of(race.queue.get_lock().lock()) == race.walk_token;
            if (walk.result == Result::Ok) {
                OwnedWaitQueueTestAccess::unlock(race.thread, walk.stop_point());
            }
            release(start);
        }

        race.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    KTEST(PiChain, AWalkEndsAtAThreadAWakeTookOff) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }

        auto *const race = new (mm::ALLOC_KERNEL) WakeRace{};
        ASSERT_NONNULL(race, "allocate the race");
        race->thread =
            Thread::spawn("pi-chain-plain", plain_parked_routine, race, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(race->thread, "spawn the thread that parks");
        auto _ = race->thread->detach();
        auto _ = race->thread->resume();

        auto started = time::SteadyClock::now();
        while (true) {
            {
                Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{race->queue.get_lock()};
                if (!race->queue.is_empty()) {
                    break;
                }
            }
            if (timed_out(started)) {
                FAIL("the thread parks in the plain queue; leaking the race");
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        auto const ended_before = OwnedWaitQueueTestAccess::walks_ended_by_a_wake();
        task::Thread::StartRoutine const routines[] = {race_walker, race_notifier};
        for (usize i = 0; i < 2; ++i) {
            auto *const thread =
                Thread::spawn("pi-chain-race", routines[i], race, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(thread, "spawn racer {}", i);
            thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i)));
            auto _ = thread->detach();
            auto _ = thread->resume();
        }

        started = time::SteadyClock::now();
        while ((race->finished.load(std::memory_order_acquire) < 2 ||
                !race->parked_back.load(std::memory_order_acquire)) &&
               !timed_out(started)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        if (race->finished.load(std::memory_order_acquire) < 2 ||
            !race->parked_back.load(std::memory_order_acquire)) {
            FAIL("the walk, the wake and the woken thread all finish; leaking the race");
        }

        EXPECT_TRUE(race->result == Result::Ok, "the walk holds what is left of the chain");
        EXPECT_FALSE(race->walk_holds_the_queue,
                     "which is the thread alone: the queue it had gone from was let go");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::walks_ended_by_a_wake() > ended_before,
                    "the walk found the thread gone from the queue once it held it");
        delete race;
    }

    /// How long a timed parker waits: long enough for the test to see it
    /// parked, and check what its park wrote, before it times out.
    constexpr auto TIMED_PARK = Seconds(1);

    /// A thread that parks through park_and_assign_owner(), naming an owner,
    /// once the test says so.
    struct Parker {
        OwnedWaitQueue *queue = nullptr;
        Thread *owner = nullptr;
        /// The spawning test's; another thread reads |self|, which the parker
        /// publishes itself.
        Thread *thread = nullptr;
        std::atomic<Thread *> self{nullptr};
        std::atomic<bool> go{false};
        /// How it parks. Written before |go|. A timed parker's deadline is
        /// TIMED_PARK from when it parks, not from when the test asks it to.
        bool timed = false;
        task::Interruptible interruptible = task::Interruptible::No;
        /// Set by a test that reads the woken thread afterwards: the thread
        /// stays until the test clears it.
        std::atomic<bool> hold{false};
        std::atomic<bool> woken{false};
        std::atomic<bool> done{false};
        /// Written before |woken|, read after it.
        Status status = Status::BadState;
    };

    auto parker_routine(void *arg) -> i32 {
        auto &parker = *static_cast<Parker *>(arg);
        parker.self.store(Thread::Current::get(), std::memory_order_release);
        while (!parker.go.load(std::memory_order_acquire)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        auto deadline = time::Deadline::infinite();
        if (parker.timed) {
            deadline = time::Deadline::at(time::SteadyClock::now() + TIMED_PARK);
        }
        parker.status = parker.queue->park_and_assign_owner(Thread::Current::get(), parker.owner,
                                                            deadline, parker.interruptible);
        parker.woken.store(true, std::memory_order_release);

        while (parker.hold.load(std::memory_order_acquire)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        parker.done.store(true, std::memory_order_release);
        return 0;
    }

    /// A |cpu| of zero or more pins the parker there.
    auto spawn_parker(Parker &parker, OwnedWaitQueue &queue, Thread *owner, usize priority,
                      i32 const cpu = -1) -> bool {
        parker.queue = &queue;
        parker.owner = owner;
        parker.thread = Thread::spawn("pi-park", parker_routine, &parker, priority);
        if (parker.thread == nullptr) {
            return false;
        }
        if (cpu >= 0) {
            parker.thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(cpu)));
        }
        auto _ = parker.thread->detach();
        auto _ = parker.thread->resume();
        return true;
    }

    /// Whether |thread| is in |queue|, read under the queue's lock: what the
    /// park writes, it writes before it lets go of that lock.
    auto waits_in(Thread &thread, OwnedWaitQueue &queue) -> bool {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{queue.get_lock()};
        return thread.waiter_state().wait_queue() == &queue;
    }

    /// Waits until |parker| is in its queue.
    auto parked(Parker &parker) -> bool {
        auto const started = time::SteadyClock::now();
        while (!waits_in(*parker.thread, *parker.queue)) {
            if (timed_out(started)) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// Lets |parker| park, and waits until it has.
    auto park(Parker &parker) -> bool {
        parker.go.store(true, std::memory_order_release);
        return parked(parker);
    }

    /// Wakes the first waiter of |queue|, which takes its edge back, and the
    /// queue's owner away.
    auto wake_one(OwnedWaitQueue &queue) -> void {
        auto _ = queue.wake_threads(1, OwnedWaitQueue::default_wake_hook(),
                                    OwnedWaitQueue::WakeOption::None);
    }

    /// Waits until each of the |count| parkers from |parkers| is done with
    /// what it points at. True if each came back from a park that ended in
    /// |expected|.
    auto parkers_back(Parker *parkers, usize count, Status expected = Status::Ok) -> bool {
        bool back = true;
        auto const started = time::SteadyClock::now();
        for (usize i = 0; i < count; ++i) {
            parkers[i].hold.store(false, std::memory_order_release);
            while (!parkers[i].done.load(std::memory_order_acquire)) {
                if (timed_out(started)) {
                    return false;
                }
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            back = back && parkers[i].status == expected;
        }
        return back;
    }

    /// Wakes the |count| parkers from |parkers|, which takes their edges
    /// back, and waits until they are done with what they point at. True if
    /// each came back from a park that went through.
    auto unpark(OwnedWaitQueue &queue, Parker *parkers, usize count) -> bool {
        for (usize i = 0; i < count; ++i) {
            wake_one(queue);
        }
        return parkers_back(parkers, count);
    }

    /// A queue outside the chain, and the threads that park in it.
    struct Outside {
        OwnedWaitQueue queue;
        Parker parker[2];
    };

    /// A wake of two threads onto another CPU, watched from between the two.
    struct BatchWake {
        /// Far longer than a reschedule interrupt takes to arrive and be acted on.
        constexpr static auto SETTLE = Milliseconds(2);

        OwnedWaitQueue queue;
        Parker parker[2];
        usize notified = 0;
        /// Whether the thread woken first ran while the second was still to be woken.
        bool ran_early = false;
        std::atomic<bool> done{false};
    };

    auto batch_waking_routine(void *arg) -> i32 {
        auto &wake = *static_cast<BatchWake *>(arg);
        OwnedWaitQueue::INotifyRequeueHook hook{
            .allow = [](task::WaiterState const &) { return OwnedWaitQueue::WakeChoice::Take; },
            .on_notify =
                [wake = &wake] {
                    if (++wake->notified == 2) {
                        auto const until = time::SteadyClock::now() + BatchWake::SETTLE;
                        while (time::SteadyClock::now() < until) {
                            arch::spin_hint();
                        }
                        wake->ran_early = wake->parker[0].woken.load(std::memory_order_acquire) ||
                                          wake->parker[1].woken.load(std::memory_order_acquire);
                    }
                    return true;
                },
            .on_requeue = [] { return false; },
        };
        auto _ = wake.queue.wake_threads(2, hook, OwnedWaitQueue::WakeOption::None);
        wake.done.store(true, std::memory_order_release);
        return 0;
    }

    constexpr Step LINK_ALL[] = {
        {true, true, 0, "owner of Q0 added"}, {true, true, 1, "owner of Q1 added"},
        {false, true, 0, "T0 waits"},         {false, true, 1, "T1 waits"},
        {false, true, 2, "T2 waits"},
    };

    constexpr Step UNLINK_ALL[] = {
        {false, false, 0, "T0 stops waiting"},   {false, false, 1, "T1 stops waiting"},
        {false, false, 2, "T2 stops waiting"},   {true, false, 1, "owner of Q1 removed"},
        {true, false, 0, "owner of Q0 removed"},
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto weight_of(Thread &thread) -> Weight {
        return OwnedWaitQueueTestAccess::profile_of(thread).effective.weight;
    }

    KTEST(PiPark, AParkAddsItsWeightAndTheOwnerCarriesIt) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        auto *const outside = new (mm::ALLOC_KERNEL) Outside{};
        ASSERT_NONNULL(outside, "allocate the queue outside");
        weigh_unevenly(*fixture);
        if (!build(*fixture, false)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        Edges edges;
        bool agreed = true;
        for (auto const &step: LINK_ALL) {
            agreed = apply(*fixture, edges, step) && agreed;
        }

        auto &queue = outside->queue;
        auto &a = outside->parker[0];
        auto &b = outside->parker[1];
        ASSERT_TRUE(spawn_parker(a, queue, fixture->thread[0], task::DEFAULT_PRIORITY + 6),
                    "spawn the first parker");
        ASSERT_TRUE(spawn_parker(b, queue, fixture->thread[0], task::DEFAULT_PRIORITY + 2),
                    "spawn the second parker");

        // A new owner: T0, at the head of the chain, carries the parker's
        // weight all the way down.
        if (!park(a)) {
            FAIL("the first parker parks; leaking the fixture");
        }
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == fixture->thread[0],
                    "the queue is owned by the thread the parker named");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == weight_of(*a.thread),
                    "the queue weighs what the parker does");
        EXPECT_TRUE(a.thread->waiter_state().pi_contribution() == weight_of(*a.thread),
                    "and the parker has recorded adding it");
        edges.extra[0] = OwnedWaitQueueTestAccess::ipv(queue);
        agreed = agrees(*fixture, edges, "a parker named the head its owner") && agreed;

        // The owner stays: the second weight goes the same way.
        if (!park(b)) {
            FAIL("the second parker parks; leaking the fixture");
        }
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) ==
                        weight_of(*a.thread) + weight_of(*b.thread),
                    "the queue weighs both parkers");
        edges.extra[0] = OwnedWaitQueueTestAccess::ipv(queue);
        agreed = agrees(*fixture, edges, "a second parker named the same owner") && agreed;

        // The old owner's chain (T0, Q0, T1, Q1, T2) meets the new owner's at
        // T2: the weight leaves the head and stays where the two meet.
        EXPECT_EQ(queue.assign_owner(fixture->thread[2]), Status::Ok, "the owner is replaced");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == fixture->thread[2], "by the tail");
        edges.extra[0] = Weight{};
        edges.extra[2] = OwnedWaitQueueTestAccess::ipv(queue);
        agreed = agrees(*fixture, edges, "the owner replaced by one down its chain") && agreed;

        // A waiter of the queue as its owner would wait on itself.
        EXPECT_EQ(queue.assign_owner(a.thread), Status::BadState,
                  "a thread that waits in the queue cannot own it");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == fixture->thread[2],
                    "and the owner is as it was");
        agreed = agrees(*fixture, edges, "an owner refused") && agreed;

        EXPECT_EQ(queue.assign_owner(nullptr), Status::Ok, "the owner is taken away");
        edges.extra[2] = Weight{};
        agreed = agrees(*fixture, edges, "the owner taken away") && agreed;

        bool const parkers_back = unpark(queue, outside->parker, 2);
        EXPECT_TRUE(parkers_back, "the parkers come back");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == Weight{},
                    "and the queue weighs nothing");

        for (auto const &step: UNLINK_ALL) {
            agreed = apply(*fixture, edges, step) && agreed;
        }
        EXPECT_TRUE(agreed, "every figure of the chain is what its edges add up to, every step");

        auto const all_back = tear_down(*fixture);
        EXPECT_TRUE(all_back, "the parked threads come back");
        if (all_back) {
            delete fixture;
        }
        // A parker still in the queue outside points at it.
        if (all_back && parkers_back) {
            delete outside;
        }
    }

    KTEST(PiPark, AnOwnerThatWouldCloseALoopIsLeftOut) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        auto *const outside = new (mm::ALLOC_KERNEL) Outside{};
        ASSERT_NONNULL(outside, "allocate the queue outside");
        weigh_unevenly(*fixture);
        if (!build(*fixture, false)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        Edges edges;
        bool agreed = true;
        for (auto const &step: LINK_ALL) {
            agreed = apply(*fixture, edges, step) && agreed;
        }

        auto &queue = outside->queue;
        auto &a = outside->parker[0];
        auto &b = outside->parker[1];
        ASSERT_TRUE(spawn_parker(a, queue, fixture->thread[0], task::DEFAULT_PRIORITY + 6),
                    "spawn the first parker");
        ASSERT_TRUE(spawn_parker(b, queue, fixture->thread[0], task::DEFAULT_PRIORITY + 2),
                    "spawn the second parker");

        // The first parker owns the tail queue: the chain from T0 ends at it.
        auto &tail = fixture->queue[LENGTH - 1];
        EXPECT_EQ(tail.assign_owner(a.thread), Status::Ok, "the parker owns the tail queue");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::profile_of(*a.thread).inherited.inherited_weight ==
                        OwnedWaitQueueTestAccess::ipv(tail),
                    "and inherits its weight");
        EXPECT_EQ(queue.assign_owner(fixture->thread[0]), Status::Ok,
                  "the queue outside is owned by the head");

        // The owner stays, but its chain comes to the parker: parking would
        // close the loop, so the queue loses its owner instead.
        if (!park(a)) {
            FAIL("the first parker parks; leaking the fixture");
        }
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == nullptr,
                    "an owner that waits on the parker is let go");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == weight_of(*a.thread),
                    "the parker's weight is in the queue");
        agreed = agrees(*fixture, edges, "a parker left the head out") && agreed;

        // A new owner whose chain comes to a waiter of the queue is refused.
        if (!park(b)) {
            FAIL("the second parker parks; leaking the fixture");
        }
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == nullptr,
                    "an owner that waits on the queue is not taken");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) ==
                        weight_of(*a.thread) + weight_of(*b.thread),
                    "both parkers' weights are in the queue");
        EXPECT_EQ(queue.assign_owner(fixture->thread[0]), Status::BadState,
                  "nor is it as an owner on its own");
        agreed = agrees(*fixture, edges, "a looping owner refused") && agreed;

        // Before the parker is woken: a thread that ends still owning a queue
        // leaves the queue pointing at it.
        EXPECT_EQ(tail.assign_owner(nullptr), Status::Ok, "the tail queue loses its owner");
        bool const parkers_back = unpark(queue, outside->parker, 2);
        EXPECT_TRUE(parkers_back, "the parkers come back");

        for (auto const &step: UNLINK_ALL) {
            agreed = apply(*fixture, edges, step) && agreed;
        }
        EXPECT_TRUE(agreed, "the chain itself is never touched");

        auto const all_back = tear_down(*fixture);
        EXPECT_TRUE(all_back, "the parked threads come back");
        if (all_back) {
            delete fixture;
        }
        // A parker still in the queue outside points at it.
        if (all_back && parkers_back) {
            delete outside;
        }
    }

    /// The locking half, cancelled: the chains it takes when the new owner's
    /// meets the old one's, and nothing held after.
    KTEST(PiPark, ACancelledParkLeavesNothingHeld) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        auto *const outside = new (mm::ALLOC_KERNEL) Outside{};
        ASSERT_NONNULL(outside, "allocate the queue outside");
        if (!build(*fixture)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        auto &queue = outside->queue;
        auto *const curr = Thread::Current::get();

        struct Case {
            usize old_owner;
            usize new_owner;
            usize stops_at;
            char const *label;
        };
        // The old owner on the new one's chain; then the new owner on the old
        // one's, which stops the old chain where it meets it.
        constexpr Case CASES[] = {
            {2, 0, 2, "the old owner is on the new owner's chain"},
            {0, 1, 1, "the old owner's chain meets the new owner"},
        };

        for (auto const &c: CASES) {
            EXPECT_EQ(queue.assign_owner(fixture->thread[c.old_owner]), Status::Ok, "{}", c.label);

            Token token{};
            bool locked = false;
            Thread *new_owner = nullptr;
            void const *stop_point = nullptr;
            usize held = 0;
            usize left = ALL;
            bool queue_held = false;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                task::AutoPreemptDisabler const no_preemption;
                Transaction transaction;
                token = transaction.token();
                auto &pi_lock = curr->get_pi_lock().lock();
                take_alone(pi_lock);
                auto const result = queue.lock_for_park_and_assign_owner_or_backoff(
                    curr, fixture->thread[c.new_owner]);
                locked = result.is_some();
                if (locked) {
                    new_owner = result->new_owner;
                    stop_point = result->stop_point;
                    held = held_under(*fixture, token);
                    queue.cancel_park_and_assign_owner_locked(curr, *result);
                    left = held_under(*fixture, token);
                    queue_held = Locks::token_of(queue.get_lock().lock()) == token;
                    release(queue.get_lock().lock());
                }
                release(pi_lock);
            }

            EXPECT_TRUE(locked, "nothing else holds a lock: {}", c.label);
            EXPECT_TRUE(new_owner == fixture->thread[c.new_owner], "the owner is taken: {}",
                        c.label);
            EXPECT_TRUE(stop_point == fixture->thread[c.stops_at], "the old chain stops: {}",
                        c.label);
            EXPECT_EQ(held, ALL, "the whole chain is held: {}", c.label);
            EXPECT_EQ(left, usize{0}, "the cancel lets go of it all: {}", c.label);
            EXPECT_TRUE(queue_held, "but the queue, which is the caller's: {}", c.label);
            EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == fixture->thread[c.old_owner],
                        "and nothing changed: {}", c.label);
            EXPECT_EQ(queue.assign_owner(nullptr), Status::Ok, "{}", c.label);
        }

        auto const all_back = tear_down(*fixture);
        EXPECT_TRUE(all_back, "the parked threads come back");
        if (all_back) {
            delete fixture;
            delete outside;
        }
    }

    /// An older walk holds the queue and waits for the parking thread's PI
    /// lock; the parking thread holds that lock and needs the queue.
    struct GiveWayRace {
        Outside outside;
        std::atomic<usize> finished{0};
        u64 give_ways_before = 0;

        /// Written by the walker before it counts itself finished.
        bool saw_give_way = false;
        Result thread_result = Result::Backoff;
    };

    constexpr auto GIVE_WAY_PATIENCE = Seconds(2);

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto give_way_walker(void *arg) -> i32 {
        auto &race = *static_cast<GiveWayRace *>(arg);
        auto &parker = race.outside.parker[0];
        {
            arch::AutoInterruptDisabler const no_interrupts;
            // Begun before the parker is let go, so this walk is the older.
            Transaction transaction;
            auto &queue_lock = race.outside.queue.get_lock().lock();
            queue_lock.acquire_first_in_chain();

            // The parker was spawned before this walker, on another CPU, and
            // is let go from here: nothing this walker waits for depends on
            // the test's thread, which may share this CPU.
            parker.go.store(true, std::memory_order_release);

            // The parker takes its own lock, finds the queue held by an older
            // walk, and gives everything back: that it did is what lets this
            // walk take its lock. One that waited for the queue holding its
            // lock would never be counted, and this walk gives up waiting
            // rather than wait for that lock for ever.
            auto const started = time::SteadyClock::now();
            while (OwnedWaitQueueTestAccess::park_give_ways() == race.give_ways_before &&
                   time::SteadyClock::now() < started + GIVE_WAY_PATIENCE) {
                arch::spin_hint();
            }
            race.saw_give_way = OwnedWaitQueueTestAccess::park_give_ways() != race.give_ways_before;
            if (race.saw_give_way) {
                // Published by the parker before it began to park, which it
                // has, since it gave way.
                Thread *thread = nullptr;
                while (thread == nullptr) {
                    thread = parker.self.load(std::memory_order_acquire);
                }
                auto &thread_lock = thread->get_pi_lock().lock();
                race.thread_result = thread_lock.acquire_in_chain();
                if (race.thread_result == Result::Ok) {
                    release(thread_lock);
                }
            }
            release(queue_lock);
        }

        race.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    KTEST(PiPark, AParkGivesWayToAnOlderWalk) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }

        auto *const race = new (mm::ALLOC_KERNEL) GiveWayRace{};
        ASSERT_NONNULL(race, "allocate the race");
        auto &parker = race->outside.parker[0];
        auto &queue = race->outside.queue;

        race->give_ways_before = OwnedWaitQueueTestAccess::park_give_ways();

        ASSERT_TRUE(spawn_parker(parker, queue, nullptr, task::DEFAULT_PRIORITY, 1),
                    "spawn the parker");
        auto *const walker =
            Thread::spawn("pi-park-walker", give_way_walker, race, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(walker, "spawn the walker");
        walker->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(0)));
        auto _ = walker->detach();
        auto _ = walker->resume();

        auto const started = time::SteadyClock::now();
        while (race->finished.load(std::memory_order_acquire) < 1 && !timed_out(started)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        if (race->finished.load(std::memory_order_acquire) < 1) {
            FAIL("the walker finishes; leaking the race");
        }
        if (!parked(parker)) {
            FAIL("the parker parks once the walk lets go; leaking the race");
        }

        EXPECT_TRUE(race->saw_give_way, "the parker gave way to the older walk");
        EXPECT_TRUE(race->thread_result == Result::Ok,
                    "and the walk took the lock the parker gave back");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == weight_of(*parker.thread),
                    "then the parker parked, with its weight in the queue");
        log::info("pipark: the parker gave way {} times",
                  OwnedWaitQueueTestAccess::park_give_ways() - race->give_ways_before);

        if (unpark(queue, &parker, 1)) {
            delete race;
        } else {
            FAIL("the parker comes back; leaking the race");
        }
    }

    /// A site that never gives way -- a CPU switching to a thread, which waits
    /// for that thread's PI lock holding its running thread's; a thread
    /// entering a wait, which waits for the queue's lock holding its own --
    /// holds a lock of the old owner's chain and waits for the lock that ends
    /// the new owner's chain. A transaction that held the new chain and
    /// waited for the old one would wait for ever.
    struct StubbornRace {
        Fixture *fixture = nullptr;
        Outside *outside = nullptr;
        /// The node of the old owner's chain (T2, Q2) the site holds.
        usize old_chain_node = 4;
        std::atomic<bool> site_runs{false};
        std::atomic<bool> token_drawn{false};
        std::atomic<bool> old_owner_held{false};
        std::atomic<usize> finished{0};

        /// Each written by its thread before it counts itself finished.
        bool site_took_queue = false;
        bool transaction_locked = false;
        usize transaction_attempts = 0;
    };

    /// The site, in a transaction begun after the one it races, as a lone
    /// acquisition's is: the younger, which that one would wait for.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto stubborn_site(void *arg) -> i32 {
        auto &race = *static_cast<StubbornRace *>(arg);
        auto &fixture = *race.fixture;
        race.site_runs.store(true, std::memory_order_release);
        while (!race.token_drawn.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        {
            arch::AutoInterruptDisabler const no_interrupts;
            Transaction transaction;
            auto &old_owner_lock = node_lock(fixture, race.old_chain_node);
            old_owner_lock.acquire_first_in_chain();
            race.old_owner_held.store(true, std::memory_order_release);

            // Q0 ends the new owner's chain (T0, Q0). Asked for once the
            // transaction has it, and then only by tries: a site that waited
            // for good would hang the test rather than fail it.
            auto &queue_lock = node_lock(fixture, 1);
            auto const started = time::SteadyClock::now();
            auto const patient = [&] {
                return time::SteadyClock::now() < started + GIVE_WAY_PATIENCE;
            };
            while (!queue_lock.is_locked() && patient()) {
                arch::spin_hint();
            }
            while (!race.site_took_queue && patient()) {
                race.site_took_queue = queue_lock.try_acquire() == Result::Ok;
            }
            if (race.site_took_queue) {
                queue_lock.release();
            }
            old_owner_lock.release();
        }
        race.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    /// The transaction: a park on the queue outside, owned by T2, naming T0,
    /// locked and then cancelled.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto replacing_transaction(void *arg) -> i32 {
        auto &race = *static_cast<StubbornRace *>(arg);
        auto &fixture = *race.fixture;
        auto &queue = race.outside->queue;
        auto *const curr = Thread::Current::get();
        // Interrupts stay off from the transaction's start, so it starts once nothing this thread
        // waits for needs this CPU.
        while (!race.site_runs.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        auto const started = time::SteadyClock::now();
        auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
            race.token_drawn.store(true, std::memory_order_release);
            while (!race.old_owner_held.load(std::memory_order_acquire)) {
                arch::spin_hint();
            }

            ++race.transaction_attempts;
            auto &pi_lock = curr->get_pi_lock().lock();
            pi_lock.acquire_first_in_chain();
            auto const locked =
                queue.lock_for_park_and_assign_owner_or_backoff(curr, fixture.thread[0]);
            if (locked) {
                race.transaction_locked = true;
                queue.cancel_park_and_assign_owner_locked(curr, *locked);
                release(queue.get_lock().lock());
            }
            release(pi_lock);
            if (!locked && !timed_out(started)) {
                return Transaction::Action::Backoff;
            }
            return Transaction::Done{};
        };
        Transaction::until_done(lockdep::IrqSaveAndPreemptDisable{}, attempt);
        race.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    /// One round of the race, with the site holding |node| of the old chain.
    /// False if a thread did not finish, and the round's memory is leaked.
    auto stubborn_round(usize const node) -> bool {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        auto *const outside = new (mm::ALLOC_KERNEL) Outside{};
        auto *const race = new (mm::ALLOC_KERNEL) StubbornRace{};
        if (fixture == nullptr || outside == nullptr || race == nullptr) {
            return false;
        }
        race->fixture = fixture;
        race->outside = outside;
        race->old_chain_node = node;
        if (!build(*fixture, false)) {
            return false;
        }
        EXPECT_EQ(outside->queue.assign_owner(fixture->thread[2]), Status::Ok,
                  "the queue outside is owned by T2 (node {})", node);

        task::Thread::StartRoutine const routines[] = {replacing_transaction, stubborn_site};
        for (usize i = 0; i < 2; ++i) {
            auto *const thread =
                Thread::spawn("pi-park-stubborn", routines[i], race, task::DEFAULT_PRIORITY);
            if (thread == nullptr) {
                return false;
            }
            thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i)));
            auto _ = thread->detach();
            auto _ = thread->resume();
        }

        auto const started = time::SteadyClock::now();
        while (race->finished.load(std::memory_order_acquire) < 2 && !timed_out(started)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        if (race->finished.load(std::memory_order_acquire) < 2) {
            return false;
        }

        EXPECT_TRUE(race->site_took_queue,
                    "the site got the queue it waited for: the transaction let it go (node {})",
                    node);
        EXPECT_TRUE(race->transaction_locked,
                    "and then the transaction locked everything (node {})", node);
        EXPECT_TRUE(race->transaction_attempts > 1,
                    "after backing off from the old chain at least once (node {})", node);
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(outside->queue) == fixture->thread[2],
                    "and, cancelled, changed nothing (node {})", node);
        log::info("pipark: holding node {} of the old chain, the transaction took {} attempts",
                  node, race->transaction_attempts);
        EXPECT_EQ(outside->queue.assign_owner(nullptr), Status::Ok, "the owner is taken away");

        auto const all_back = tear_down(*fixture);
        EXPECT_TRUE(all_back, "the parked threads come back (node {})", node);
        if (all_back) {
            delete fixture;
            delete outside;
            delete race;
        }
        return true;
    }

    /// The old chain is T2, then Q2: the site holds the head in one round,
    /// and the node after it, which the walk from the head takes, in the
    /// other.
    KTEST(PiPark, TheOldOwnersChainIsNeverWaitedFor) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        for (usize const node: {usize{4}, usize{5}}) {
            if (!stubborn_round(node)) {
                FAIL("the round holding node {} finishes; leaking it", node);
            }
        }
    }

    /// What the queue outside weighs after a wake, checked with the chain:
    /// the head owns the queue, so what the queue weighs is what the head
    /// inherits from outside the chain.
    auto queue_agrees(Fixture &fixture, Edges &edges, OwnedWaitQueue &queue, char const *after)
        -> bool {
        edges.extra[0] = Weight{};
        if (OwnedWaitQueueTestAccess::owner(queue) == fixture.thread[0]) {
            edges.extra[0] = OwnedWaitQueueTestAccess::ipv(queue);
        }
        return agrees(fixture, edges, after);
    }

    /// Waits until |parker| has come back from its park.
    auto back_from_park(Parker &parker) -> bool {
        auto const started = time::SteadyClock::now();
        while (!parker.woken.load(std::memory_order_acquire)) {
            if (timed_out(started)) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// The two wakes aimed at one thread, a timeout and a suspend, each take
    /// the thread's edge back with the chain after the queue held, and leave
    /// the queue's owner where it was. The debug build checks every figure
    /// they write against the sums it is made of.
    KTEST(PiWake, ATimeoutAndASuspendTakeTheEdgeBackUnderTheChain) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        auto *const outside = new (mm::ALLOC_KERNEL) Outside{};
        ASSERT_NONNULL(outside, "allocate the queue outside");
        weigh_unevenly(*fixture);
        if (!build(*fixture, false)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        Edges edges;
        bool agreed = true;
        for (auto const &step: LINK_ALL) {
            agreed = apply(*fixture, edges, step) && agreed;
        }

        auto &queue = outside->queue;
        auto &suspended = outside->parker[0];
        auto &timed = outside->parker[1];
        suspended.interruptible = task::Interruptible::Yes;
        timed.timed = true;
        suspended.hold.store(true, std::memory_order_relaxed);
        timed.hold.store(true, std::memory_order_relaxed);
        ASSERT_TRUE(spawn_parker(suspended, queue, fixture->thread[0], task::DEFAULT_PRIORITY + 6),
                    "spawn the parker to suspend");
        ASSERT_TRUE(spawn_parker(timed, queue, fixture->thread[0], task::DEFAULT_PRIORITY + 2),
                    "spawn the timed parker");

        if (!park(suspended)) {
            FAIL("the parker to suspend parks; leaking the fixture");
        }
        if (!park(timed)) {
            FAIL("the timed parker parks; leaking the fixture");
        }
        agreed = queue_agrees(*fixture, edges, queue, "two parkers named the head") && agreed;

        if (!back_from_park(timed)) {
            FAIL("the timed parker times out; leaking the fixture");
        }
        EXPECT_EQ(timed.status, Status::TimeOut, "the timed park ends at its deadline");
        EXPECT_TRUE(timed.thread->waiter_state().pi_contribution() == Weight{},
                    "and its record is taken back");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == weight_of(*suspended.thread),
                    "so the queue weighs the other parker alone");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == fixture->thread[0],
                    "and keeps its owner");
        agreed = queue_agrees(*fixture, edges, queue, "a timeout") && agreed;

        EXPECT_EQ(suspended.thread->suspend(), Status::Ok, "the parker is suspended");
        if (!back_from_park(suspended)) {
            FAIL("the suspend wakes the parker; leaking the fixture");
        }
        EXPECT_EQ(suspended.status, Status::InternalIrqRetry, "the park ends in the suspend");
        EXPECT_TRUE(suspended.thread->waiter_state().pi_contribution() == Weight{},
                    "and its record is taken back");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == Weight{}, "the queue weighs nothing");
        agreed = queue_agrees(*fixture, edges, queue, "a suspend") && agreed;

        // The signal is still pending: a kernel thread never acts on it.
        auto _ = suspended.thread->resume();
        EXPECT_EQ(queue.assign_owner(nullptr), Status::Ok, "the owner is taken away");
        agreed = queue_agrees(*fixture, edges, queue, "the owner taken away") && agreed;
        bool const back = parkers_back(&suspended, 1, Status::InternalIrqRetry) &&
                          parkers_back(&timed, 1, Status::TimeOut);
        EXPECT_TRUE(back, "the parkers come back");

        for (auto const &step: UNLINK_ALL) {
            agreed = apply(*fixture, edges, step) && agreed;
        }
        EXPECT_TRUE(agreed, "every figure of the chain is what its edges add up to, every step");

        auto const all_back = tear_down(*fixture);
        EXPECT_TRUE(all_back, "the parked threads come back");
        if (all_back) {
            delete fixture;
        }
        if (all_back && back) {
            delete outside;
        }
    }

    /// The parker of |a| and |b| that a wake of one woke, once it has come
    /// back from its park; null if neither does.
    auto the_woken(Parker &a, Parker &b) -> Parker * {
        auto const started = time::SteadyClock::now();
        while (!timed_out(started)) {
            if (a.woken.load(std::memory_order_acquire)) {
                return &a;
            }
            if (b.woken.load(std::memory_order_acquire)) {
                return &b;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return nullptr;
    }

    /// An older walk that holds a queue and wants the PI lock of its owner,
    /// while the owner disowns it.
    struct DisownRace {
        OwnedWaitQueue queue;
        Thread *disowner = nullptr;
        std::atomic<bool> locked{false};
        std::atomic<bool> disowning{false};
        std::atomic<bool> disowned{false};
        std::atomic<bool> walked{false};

        /// Written by the walker before |walked|, read after it.
        bool walk_got_the_pi_lock = false;
    };

    /// How long the walker leaves the disowner to reach the PI lock, after the
    /// disowner has said it is about to.
    constexpr auto DISOWN_REACHES_THE_LOCK = Milliseconds(100);

    auto disowning_routine(void *arg) -> i32 {
        auto &race = *static_cast<DisownRace *>(arg);
        while (!race.locked.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        race.disowning.store(true, std::memory_order_release);
        OwnedWaitQueue::disown_all_queues(Thread::Current::get());
        race.disowned.store(true, std::memory_order_release);
        return 0;
    }

    /// The walk, from the queue to its owner. It takes the PI lock by tries,
    /// for a bounded time: a disown that never gave way would otherwise hang
    /// the test rather than fail it.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto walking_from_the_queue(void *arg) -> i32 {
        auto &race = *static_cast<DisownRace *>(arg);
        {
            arch::AutoInterruptDisabler const no_interrupts;
            Transaction transaction;
            auto &queue_lock = race.queue.get_lock().lock();
            queue_lock.acquire_first_in_chain();
            race.locked.store(true, std::memory_order_release);

            auto const started = time::SteadyClock::now();
            while (!race.disowning.load(std::memory_order_acquire) &&
                   time::SteadyClock::now() < started + GIVE_WAY_PATIENCE) {
                arch::spin_hint();
            }
            auto const reached = time::SteadyClock::now() + DISOWN_REACHES_THE_LOCK;
            while (time::SteadyClock::now() < reached) {
                arch::spin_hint();
            }

            auto &pi_lock = race.disowner->get_pi_lock().lock();
            while (!race.walk_got_the_pi_lock &&
                   time::SteadyClock::now() < started + GIVE_WAY_PATIENCE) {
                race.walk_got_the_pi_lock = pi_lock.try_acquire() == Result::Ok;
                arch::spin_hint();
            }
            if (race.walk_got_the_pi_lock) {
                pi_lock.release();
            }
            queue_lock.release();
        }
        race.walked.store(true, std::memory_order_release);
        return 0;
    }

    KTEST(PiWake, ADisownGivesWayToAnOlderWalk) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }

        auto *const race = new (mm::ALLOC_KERNEL) DisownRace{};
        ASSERT_NONNULL(race, "allocate the race");

        auto *const disowner =
            Thread::spawn("pi-disown", disowning_routine, race, task::DEFAULT_PRIORITY);
        auto *const walker =
            Thread::spawn("pi-disown-walk", walking_from_the_queue, race, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(disowner, "spawn the disowner");
        ASSERT_NONNULL(walker, "spawn the walker");
        race->disowner = disowner;
        OwnedWaitQueueTestAccess::set_owner(race->queue, disowner);

        disowner->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(1)));
        walker->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(0)));
        auto _ = disowner->detach();
        auto _ = walker->detach();
        auto _ = disowner->resume();
        auto _ = walker->resume();

        auto const started = time::SteadyClock::now();
        while (!race->walked.load(std::memory_order_acquire) ||
               !race->disowned.load(std::memory_order_acquire)) {
            if (timed_out(started)) {
                FAIL("the walk and the disown do not finish; leaking the race");
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        EXPECT_TRUE(race->walk_got_the_pi_lock, "the disown gave the PI lock up to the older walk");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(race->queue) == nullptr,
                    "and disowned the queue afterwards");
        delete race;
    }

    /// A wake that assigns the owner takes the old one away, and gives the
    /// queue to the thread it wakes, carrying what the rest weigh.
    /// The CPU the threads go to is asked to reschedule once, when both are on its
    /// queue: asked for each, a later thread takes the CPU from an earlier one
    /// that has begun to run. A tick can do the same, so most attempts decide.
    KTEST(PiWake, AWakeOfSeveralThreadsAsksTheirCpuOnce) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }

        constexpr usize ATTEMPTS = 5;
        usize early = 0;
        for (usize attempt = 0; attempt < ATTEMPTS; ++attempt) {
            auto *const wake = new (mm::ALLOC_KERNEL) BatchWake{};
            ASSERT_NONNULL(wake, "allocate the wake");
            for (auto &parker: wake->parker) {
                ASSERT_TRUE(spawn_parker(parker, wake->queue, nullptr, task::DEFAULT_PRIORITY, 1),
                            "spawn a parker");
                if (!park(parker)) {
                    FAIL("a parker parks; leaking the wake");
                }
            }

            auto *const waker =
                Thread::spawn("pi-wake", batch_waking_routine, wake, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(waker, "spawn the waker");
            waker->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(0)));
            auto _ = waker->detach();
            auto _ = waker->resume();

            auto const started = time::SteadyClock::now();
            while (!wake->done.load(std::memory_order_acquire)) {
                if (timed_out(started)) {
                    FAIL("the waker finishes; leaking the wake");
                }
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            if (!parkers_back(wake->parker, 2)) {
                FAIL("both parkers come back; leaking the wake");
            }
            early += wake->ran_early;
            delete wake;
        }
        EXPECT_TRUE(early * 2 < ATTEMPTS,
                    "no woken thread runs before the wake has woken them all");
    }

    KTEST(PiWake, AHandOffMakesTheWokenThreadTheOwner) {
        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        auto *const outside = new (mm::ALLOC_KERNEL) Outside{};
        ASSERT_NONNULL(outside, "allocate the queue outside");
        weigh_unevenly(*fixture);
        if (!build(*fixture, false)) {
            FAIL("three threads park on three queues; leaking the fixture");
        }

        Edges edges;
        bool agreed = true;
        for (auto const &step: LINK_ALL) {
            agreed = apply(*fixture, edges, step) && agreed;
        }

        auto &queue = outside->queue;
        auto &a = outside->parker[0];
        auto &b = outside->parker[1];
        a.hold.store(true, std::memory_order_relaxed);
        b.hold.store(true, std::memory_order_relaxed);
        ASSERT_TRUE(spawn_parker(a, queue, fixture->thread[0], task::DEFAULT_PRIORITY + 6),
                    "spawn the first parker");
        ASSERT_TRUE(spawn_parker(b, queue, fixture->thread[0], task::DEFAULT_PRIORITY + 2),
                    "spawn the second parker");
        if (!park(a) || !park(b)) {
            FAIL("both parkers park; leaking the fixture");
        }
        agreed = queue_agrees(*fixture, edges, queue, "two parkers named the head") && agreed;

        auto &hook = OwnedWaitQueue::default_wake_hook();
        EXPECT_EQ(queue.wake_threads(1, hook, OwnedWaitQueue::WakeOption::AssignOwner), 1u,
                  "one thread is woken");
        auto *const first = the_woken(a, b);
        if (first == nullptr) {
            FAIL("a parker comes back; leaking the fixture");
        }
        auto *second = &a;
        if (first == &a) {
            second = &b;
        }

        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == first->thread,
                    "the woken thread owns the queue");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == weight_of(*second->thread),
                    "which weighs the thread still in it");
        EXPECT_TRUE(
            OwnedWaitQueueTestAccess::profile_of(*first->thread).inherited.inherited_weight ==
                weight_of(*second->thread),
            "and the new owner inherits that");
        agreed = queue_agrees(*fixture, edges, queue, "the head handed the queue off") && agreed;

        // The last thread: nobody is left to own the queue for.
        EXPECT_EQ(queue.wake_threads(1, hook, OwnedWaitQueue::WakeOption::AssignOwner), 1u,
                  "the other thread is woken");
        if (!back_from_park(*second)) {
            FAIL("the other parker comes back; leaking the fixture");
        }
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == nullptr,
                    "the queue has no owner once nobody waits in it");
        EXPECT_TRUE(
            OwnedWaitQueueTestAccess::profile_of(*first->thread).inherited.inherited_weight ==
                Weight{},
            "and the first thread inherits nothing");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == Weight{}, "the queue weighs nothing");

        bool const back = parkers_back(outside->parker, 2);
        EXPECT_TRUE(back, "the parkers come back");

        for (auto const &step: UNLINK_ALL) {
            agreed = apply(*fixture, edges, step) && agreed;
        }
        EXPECT_TRUE(agreed, "every figure of the chain is what its edges add up to, every step");

        auto const all_back = tear_down(*fixture);
        EXPECT_TRUE(all_back, "the parked threads come back");
        if (all_back) {
            delete fixture;
        }
        if (all_back && back) {
            delete outside;
        }
    }

    /// A thread that takes a mutex once the test says so, and holds it until
    /// the test lets it go.
    struct Contender {
        sync::Mutex *mutex = nullptr;
        Thread *thread = nullptr;
        std::atomic<Thread *> self{nullptr};
        std::atomic<bool> go{false};
        /// Set right before the acquire.
        std::atomic<bool> acquiring{false};
        std::atomic<bool> holds{false};
        std::atomic<bool> let_go{false};
        std::atomic<bool> done{false};
    };

    auto contender_routine(void *arg) -> i32 {
        auto &contender = *static_cast<Contender *>(arg);
        contender.self.store(Thread::Current::get(), std::memory_order_release);
        while (!contender.go.load(std::memory_order_acquire)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        contender.acquiring.store(true, std::memory_order_release);
        contender.mutex->acquire();
        contender.holds.store(true, std::memory_order_release);
        while (!contender.let_go.load(std::memory_order_acquire)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        contender.mutex->release();

        contender.done.store(true, std::memory_order_release);
        return 0;
    }

    auto spawn_contender(Contender &contender, sync::Mutex &mutex, usize priority,
                         i32 const cpu = -1) -> bool {
        contender.mutex = &mutex;
        contender.thread = Thread::spawn("mutex-pi", contender_routine, &contender, priority);
        if (contender.thread == nullptr) {
            return false;
        }
        if (cpu >= 0) {
            contender.thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(cpu)));
        }
        auto _ = contender.thread->detach();
        auto _ = contender.thread->resume();
        return true;
    }

    auto until(std::atomic<bool> const &flag) -> bool {
        auto const started = time::SteadyClock::now();
        while (!flag.load(std::memory_order_acquire)) {
            if (timed_out(started)) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// Lets |contender| contend, and waits until it waits in the mutex's
    /// queue.
    auto contend(Contender &contender) -> bool {
        contender.go.store(true, std::memory_order_release);
        auto &queue = MutexTestAccess::queue(*contender.mutex);
        auto const started = time::SteadyClock::now();
        while (!waits_in(*contender.thread, queue)) {
            if (timed_out(started)) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    struct MutexCase {
        sync::Mutex mutex;
        Contender contender[2];
    };

    auto inherited_of(Thread &thread) -> Weight {
        return OwnedWaitQueueTestAccess::profile_of(thread).inherited.inherited_weight;
    }

    /// The test's thread holds a mutex two heavier threads wait for: it
    /// carries their weight until it lets go, and the one that takes the mutex
    /// next carries the other's.
    KTEST(MutexPi, TheOwnerCarriesItsWaitersWeightUntilItLetsGo) {
        auto *const c = new (mm::ALLOC_KERNEL) MutexCase{};
        ASSERT_NONNULL(c, "allocate the case");
        auto &queue = MutexTestAccess::queue(c->mutex);
        auto *const me = Thread::Current::get();
        auto &a = c->contender[0];
        auto &b = c->contender[1];
        ASSERT_TRUE(spawn_contender(a, c->mutex, task::DEFAULT_PRIORITY + 6), "spawn a contender");
        ASSERT_TRUE(spawn_contender(b, c->mutex, task::DEFAULT_PRIORITY + 2),
                    "spawn the other contender");

        c->mutex.acquire();
        if (!contend(a) || !contend(b)) {
            c->mutex.release();
            FAIL("both contenders wait for the mutex; leaking the case");
        }
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == me, "the holder owns the queue");
        EXPECT_TRUE(inherited_of(*me) == weight_of(*a.thread) + weight_of(*b.thread),
                    "and carries both waiters' weight");

        c->mutex.release();
        EXPECT_TRUE(inherited_of(*me) == Weight{}, "letting go gives the weight back");

        auto const started = time::SteadyClock::now();
        Contender *first = nullptr;
        while (first == nullptr && !timed_out(started)) {
            if (a.holds.load(std::memory_order_acquire)) {
                first = &a;
            } else if (b.holds.load(std::memory_order_acquire)) {
                first = &b;
            } else {
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
        }
        if (first == nullptr) {
            FAIL("a contender takes the mutex; leaking the case");
        }
        auto *second = &a;
        if (first == &a) {
            second = &b;
        }

        EXPECT_TRUE(c->mutex.holder() == first->thread, "the woken contender took the mutex");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == first->thread,
                    "with the queue it guards");
        EXPECT_TRUE(inherited_of(*first->thread) == weight_of(*second->thread),
                    "and the weight still waiting in it");

        first->let_go.store(true, std::memory_order_release);
        if (!until(second->holds)) {
            FAIL("the other contender takes the mutex; leaking the case");
        }
        EXPECT_TRUE(c->mutex.holder() == second->thread, "then the other");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == nullptr,
                    "and the queue has no owner, with nobody waiting");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == Weight{}, "nor any weight");

        second->let_go.store(true, std::memory_order_release);
        if (!until(a.done) || !until(b.done)) {
            FAIL("the contenders let go; leaking the case");
        }
        delete c;
    }

    /// What a releaser saw of the weight it carries around a mutex it took back.
    struct TakeBackCase {
        MutexCase mutex_case;
        bool all_back = true;
        bool took_it_back = false;
        bool owns_the_queue = false;
        bool carries_the_queued = false;
        bool gave_it_back = false;
        std::atomic<bool> done{false};
    };

    /// Holds the mutex with two contenders of its own CPU queued, lets go and takes it again before
    /// the woken one can run.
    auto take_back_routine(void *arg) -> i32 {
        auto &c = *static_cast<TakeBackCase *>(arg);
        auto &mutex = c.mutex_case.mutex;
        auto &queue = MutexTestAccess::queue(mutex);
        auto *const me = Thread::Current::get();
        auto &a = c.mutex_case.contender[0];
        auto &b = c.mutex_case.contender[1];

        mutex.acquire();
        if (!contend(a) || !contend(b)) {
            c.all_back = false;
            mutex.release();
            c.done.store(true, std::memory_order_release);
            return 0;
        }
        {
            task::AutoPreemptDisabler const no_preempt;
            mutex.release();
            // Held by the woken one, it could not be asked for: that would park with preemption
            // off.
            if (mutex.holder() == nullptr) {
                mutex.acquire();
                c.took_it_back = mutex.holder() == me;
                c.owns_the_queue = OwnedWaitQueueTestAccess::owner(queue) == me;
                c.carries_the_queued = inherited_of(*me) == weight_of(*b.thread);
                mutex.release();
                c.gave_it_back = inherited_of(*me) == Weight{};
            }
        }
        a.let_go.store(true, std::memory_order_release);
        b.let_go.store(true, std::memory_order_release);
        c.all_back = until(a.done) && until(b.done);
        c.done.store(true, std::memory_order_release);
        return 0;
    }

    /// A thread that takes a free mutex somebody waits for carries that weight, as if the waiter
    /// had parked behind it.
    KTEST(MutexPi, AThreadThatTakesAFreeMutexCarriesItsWaitersWeight) {
        constexpr CpuNum THEIR_CPU = 1;
        if (!Cpu::is_online(THEIR_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) TakeBackCase{};
        ASSERT_NONNULL(c, "allocate the case");
        auto &a = c->mutex_case.contender[0];
        auto &b = c->mutex_case.contender[1];
        ASSERT_TRUE(spawn_contender(a, c->mutex_case.mutex, task::DEFAULT_PRIORITY + 6, THEIR_CPU),
                    "spawn a contender");
        ASSERT_TRUE(spawn_contender(b, c->mutex_case.mutex, task::DEFAULT_PRIORITY + 2, THEIR_CPU),
                    "spawn the other contender");
        auto *const releaser =
            Thread::spawn("mutex-pi-releaser", take_back_routine, c, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(releaser, "spawn the releaser");
        releaser->set_cpu_affinity_hard(CpuMask::of(THEIR_CPU));
        auto _ = releaser->detach();
        auto _ = releaser->resume();
        if (!until(c->done) || !c->all_back) {
            FAIL("the releaser and the contenders end; leaking the case");
        }

        EXPECT_TRUE(c->took_it_back, "the mutex was free while the woken thread was on its way");
        EXPECT_TRUE(c->owns_the_queue, "who takes it owns its queue");
        EXPECT_TRUE(c->carries_the_queued, "and carries the weight still waiting in it");
        EXPECT_TRUE(c->gave_it_back, "until it lets go");
        delete c;
    }

    /// An older walk holds the mutex's queue and waits for the contending
    /// thread's PI lock; the contender holds that lock on its slow path and
    /// needs the queue.
    struct MutexGiveWayRace {
        MutexCase mutex_case;
        std::atomic<usize> finished{0};
        u64 give_ways_before = 0;

        /// Written by the walker before it counts itself finished.
        Result thread_result = Result::Retry;
        bool contender_was_running = false;
        bool give_ways_moved = false;
    };

    /// How long the walker lets the contender run into the held queue, from
    /// the moment it begins its acquire, before it reaches for the
    /// contender's lock: far past the 150 us spin, so that it is in its
    /// transaction by then.
    constexpr auto INTO_THE_SLOW_PATH = Milliseconds(50);

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto mutex_give_way_walker(void *arg) -> i32 {
        auto &race = *static_cast<MutexGiveWayRace *>(arg);
        auto &contender = race.mutex_case.contender[0];
        {
            arch::AutoInterruptDisabler const no_interrupts;
            Transaction transaction;
            auto &queue_lock = MutexTestAccess::queue(race.mutex_case.mutex).get_lock().lock();
            queue_lock.acquire_first_in_chain();

            // The contender was spawned before this walker, on another CPU,
            // and is let go from here, as in the park's race.
            contender.go.store(true, std::memory_order_release);
            Thread *thread = nullptr;
            while (thread == nullptr) {
                thread = contender.self.load(std::memory_order_acquire);
            }
            auto const started = time::SteadyClock::now();
            while (!contender.acquiring.load(std::memory_order_acquire) &&
                   time::SteadyClock::now() < started + GIVE_WAY_PATIENCE) {
                arch::spin_hint();
            }
            auto const settle = time::SteadyClock::now() + INTO_THE_SLOW_PATH;
            while (time::SteadyClock::now() < settle) {
                arch::spin_hint();
            }

            // The contender holds its PI lock and needs the queue, which this
            // walk holds. Only by giving the PI lock up can it let this walk
            // have it; one that waited for the queue holding it never would,
            // and this walk gives up rather than wait for ever. One attempt
            // at a time, so that giving up is possible.
            auto &thread_lock = thread->get_pi_lock().lock();
            auto const give_up = time::SteadyClock::now() + GIVE_WAY_PATIENCE;
            auto result = thread_lock.try_acquire();
            while (result == Result::Retry && time::SteadyClock::now() < give_up) {
                arch::spin_hint();
                result = thread_lock.try_acquire();
            }
            race.thread_result = result;
            if (result == Result::Ok) {
                // Running, with preemption off from its first lock to its
                // park: it was in the transaction, not in its poll.
                race.contender_was_running = thread->is_state_running();
                release(thread_lock);
            }
            race.give_ways_moved = MutexTestAccess::give_ways() != race.give_ways_before;
            release(queue_lock);
        }

        race.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    /// The acquire's slow path gives way to an older walk that holds the
    /// mutex's queue, where before it held its own PI lock and waited for the
    /// queue, and the walk, waiting for that PI lock, waited for ever.
    KTEST(MutexPi, TheSlowPathGivesWayToAnOlderWalk) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }

        auto *const race = new (mm::ALLOC_KERNEL) MutexGiveWayRace{};
        ASSERT_NONNULL(race, "allocate the race");
        auto &mutex = race->mutex_case.mutex;
        auto &contender = race->mutex_case.contender[0];

        // Held by the test, so the contender takes the slow path.
        mutex.acquire();
        race->give_ways_before = MutexTestAccess::give_ways();
        if (!spawn_contender(contender, mutex, task::DEFAULT_PRIORITY, 1)) {
            mutex.release();
            FAIL("spawn the contender; leaking the race");
        }
        auto *const walker =
            Thread::spawn("mutex-pi-walker", mutex_give_way_walker, race, task::DEFAULT_PRIORITY);
        if (walker == nullptr) {
            mutex.release();
            FAIL("spawn the walker; leaking the race");
        }
        walker->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(0)));
        auto _ = walker->detach();
        auto _ = walker->resume();

        auto const started = time::SteadyClock::now();
        while (race->finished.load(std::memory_order_acquire) < 1 && !timed_out(started)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        auto &queue = MutexTestAccess::queue(mutex);
        bool const queued =
            race->finished.load(std::memory_order_acquire) == 1 && contend(contender);
        mutex.release();
        if (!queued) {
            FAIL("the walker finishes and the contender queues; leaking the race");
        }

        EXPECT_TRUE(race->thread_result == Result::Ok,
                    "the walk took the PI lock the slow path held, holding the queue");
        EXPECT_TRUE(race->contender_was_running, "while the contender ran its slow path");
        EXPECT_TRUE(race->give_ways_moved, "which counted giving way");
        log::info("mutexpi: the slow path gave way {} times",
                  MutexTestAccess::give_ways() - race->give_ways_before);

        contender.let_go.store(true, std::memory_order_release);
        if (!until(contender.holds) || !until(contender.done)) {
            FAIL("the contender takes the mutex and lets go; leaking the race");
        }
        EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == nullptr,
                    "and the queue is left with no owner");
        delete race;
    }

    /// A thread that spins on its CPU until the test stops it, so that a change
    /// of its profile finds it running or waiting its turn.
    struct Spinner {
        Thread *thread = nullptr;
        /// The CPU it found itself on when it first ran.
        std::atomic<CpuNum> cpu{INVALID_CPU_NUM};
        std::atomic<bool> ran{false};
        std::atomic<bool> stop{false};
        std::atomic<bool> done{false};
    };

    auto spinner_routine(void *arg) -> i32 {
        auto &spinner = *static_cast<Spinner *>(arg);
        spinner.cpu.store(Cpu::id(), std::memory_order_relaxed);
        spinner.ran.store(true, std::memory_order_release);
        while (!spinner.stop.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        spinner.done.store(true, std::memory_order_release);
        return 0;
    }

    struct ReschedCase {
        Spinner spinner[2];
    };

    /// Lets every spinner of |c| that runs go, before a check fails and leaks
    /// the case, so that none is left spinning on its CPU for the rest of the
    /// boot.
    auto stop_spinners(ReschedCase &c) -> void {
        for (auto &spinner: c.spinner) {
            spinner.stop.store(true, std::memory_order_release);
        }
    }

    /// Each spinner's priority is changed this many times in a round, up and down
    /// in turn.
    constexpr usize PROFILE_CHANGES = 16;
    constexpr usize RESCHED_ROUNDS = 4;
    /// Rounds tried for RESCHED_ROUNDS that can be judged.
    constexpr usize RESCHED_TRIES = 16;
    constexpr usize RAISED_PRIORITY = task::DEFAULT_PRIORITY + 8;
    static_assert(RAISED_PRIORITY <= task::HIGHEST_PRIORITY);
    constexpr CpuNum SPINNERS_CPU = 1;
    /// The CPU time the running spinner is owed when a round starts: tens of times
    /// what a round takes, and a quarter of what it is owed when it takes its turn
    /// from one that had a whole request.
    constexpr auto OWED_AT_THE_START = task::to_sched_duration(Milliseconds(8));

    /// Waits until the running spinner is owed OWED_AT_THE_START.
    ///
    /// Behavior: a discipline that keeps no lag has nothing to wait for.
    ///
    /// Returns:
    ///   - true: |running| holds what ran on the spinners' CPU then.
    ///   - false: no such moment came in time.
    auto wait_until_owed(SchedulerTestAccess::Running &running) -> bool {
        auto const started = time::SteadyClock::now();
        while (!timed_out(started)) {
            running = SchedulerTestAccess::running(SPINNERS_CPU);
            if (!SCHED_NORMAL_DISCIPLINE_FAIR ||
                task::to_real_time(running.lag, running.weight) >= OWED_AT_THE_START) {
                return true;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return false;
    }

    /// Whether a change of priority reschedules is the discipline's to say, and
    /// each says no to every one here.
    ///
    /// Behavior: two threads share a CPU, one running and one waiting its turn, and
    /// another CPU makes each of them heavier and lighter. Round-robin always says
    /// no, and Fair does while the running thread is owed service, as no weight then
    /// puts the waiting one ahead. A rule of the caller's own, such as a reschedule
    /// for every ready thread that got heavier, shows as one sent. When Fair says
    /// yes is FairProfile's to check (fair_profile_test.cpp).
    KTEST(PiResched, OnlyADisciplineThatAsksGetsAReschedule) {
        if (Cpu::num_online_cpus() < 2 || !Cpu::is_online(SPINNERS_CPU)) {
            KTEST_SKIP("needs the spinners' CPU and another online");
        }

        auto *const c = new (mm::ALLOC_KERNEL) ReschedCase{};
        ASSERT_NONNULL(c, "allocate the case");
        for (auto &spinner: c->spinner) {
            spinner.thread =
                Thread::spawn("pi-resched", spinner_routine, &spinner, task::DEFAULT_PRIORITY);
            if (spinner.thread == nullptr) {
                stop_spinners(*c);
                FAIL("spawn a spinner; leaking the case");
            }
            SchedulerTestAccess::set_slice(*spinner.thread, SchedulerTestAccess::LONG_SLICE);
            spinner.thread->set_cpu_affinity_hard(CpuMask::of(SPINNERS_CPU));
            auto _ = spinner.thread->detach();
            auto _ = spinner.thread->resume();
        }
        if (!until(c->spinner[0].ran) || !until(c->spinner[1].ran)) {
            stop_spinners(*c);
            FAIL("both spinners get the CPU; leaking the case");
        }

        u64 total = 0;
        usize judged = 0;
        for (usize round = 0; round < RESCHED_TRIES && judged < RESCHED_ROUNDS; ++round) {
            SchedulerTestAccess::Running start;
            if (!wait_until_owed(start)) {
                break;
            }
            // Nothing else sends this CPU one while the spinners keep it busy.
            auto const before = task::Scheduler::Current::num_profile_reschedules(SPINNERS_CPU);
            for (usize i = 0; i < 2 * PROFILE_CHANGES; ++i) {
                auto priority = task::DEFAULT_PRIORITY;
                // Ends raised, so that the last change of each is seen in its
                // weight.
                if ((i / 2) % 2 == 1) {
                    priority = RAISED_PRIORITY;
                }
                c->spinner[i % 2].thread->override_base_profile(
                    task::BaseProfile(static_cast<i32>(priority)));
            }
            auto const sent =
                task::Scheduler::Current::num_profile_reschedules(SPINNERS_CPU) - before;
            auto const end = SchedulerTestAccess::running(SPINNERS_CPU);
            // The round waits for nothing the spinners' CPU does, so it is judged as well if the
            // host lets that CPU stand still.
            auto const is_judged = end.thread == start.thread && end.switches == start.switches &&
                                   end.lag >= task::SchedDuration{};
            log::info("piresched: {} reschedules sent for {} changes of profile, judged {}", sent,
                      2 * PROFILE_CHANGES, is_judged);
            if (is_judged) {
                judged += 1;
                total += sent;
            }
        }

        auto const raised = task::BaseProfile(static_cast<i32>(RAISED_PRIORITY)).weight;
        for (auto const &spinner: c->spinner) {
            EXPECT_TRUE(spinner.cpu.load(std::memory_order_relaxed) == SPINNERS_CPU,
                        "each spinner runs on the spinners' CPU");
            auto const &profile = OwnedWaitQueueTestAccess::profile_of(*spinner.thread);
            EXPECT_TRUE(profile.effective.weight == raised,
                        "and its last change of profile reached its weight");
        }
        EXPECT_EQ(judged, RESCHED_ROUNDS, "the running thread stays owed through enough rounds");
        EXPECT_EQ(total, u64{0}, "no change of profile sends the spinners' CPU a reschedule");

        stop_spinners(*c);
        if (!until(c->spinner[0].done) || !until(c->spinner[1].done)) {
            FAIL("both spinners stop; leaking the case");
        }
        delete c;
    }
} // namespace
} // namespace ours
