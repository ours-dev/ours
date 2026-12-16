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
#include <ours/task/auto_preempt_disabler.hpp>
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

    /// The edge from |upstream| to |downstream| is added or removed; the
    /// caller holds the chain, and |cycle_at| is what its walk reported.
    template <typename Upstream, typename Downstream>
    static auto add_edge(Upstream &upstream, Downstream &downstream, void const *cycle_at) -> void {
        OwnedWaitQueue::begin_propagate(upstream, downstream, OwnedWaitQueue::ADD_SINGLE_EDGE_OP,
                                        cycle_at);
    }

    template <typename Upstream, typename Downstream>
    static auto remove_edge(Upstream &upstream, Downstream &downstream, void const *cycle_at)
        -> void {
        OwnedWaitQueue::begin_propagate(upstream, downstream, OwnedWaitQueue::REMOVE_SINGLE_EDGE_OP,
                                        cycle_at);
    }

    static auto ipv(OwnedWaitQueue &queue) -> Weight {
        return queue.m_ipv.inherited_weight;
    }

    static auto profile_of(Thread &thread) -> Profile const & {
        return OwnedWaitQueue::profile_of(thread);
    }

    /// Read by a test after it has seen the change it made under the queue's
    /// lock, which orders the read after the write.
    static auto owner(OwnedWaitQueue &queue) -> Thread * {
        return queue.m_owner;
    }

    static auto park_give_ways() -> u64 {
        return OwnedWaitQueue::park_give_ways();
    }

    static auto walks_ended_by_a_wake() -> u64 {
        return OwnedWaitQueue::walks_ended_by_a_wake();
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
            bool walk_took = true;
            usize taken = 0;
            usize left = 0;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                if (take_first(node_lock(*fixture, 0), token)) {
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
            auto const token = concurrent::ChainLockTokenGenerator::next();
            void const *cycle_at = nullptr;
            bool walk_took = false;
            usize taken = 0;
            usize left = 0;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                if (take_first(node_lock(*fixture, 0), token)) {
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
            auto const token = concurrent::ChainLockTokenGenerator::next();
            Result result = Result::Ok;
            usize left = ALL;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                if (take_first(node_lock(*fixture, 0), token)) {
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

    /// Adds or removes the edge from thread |i| to the queue it waits in, with
    /// the chain after it held under the token of its lock, as the park path
    /// will hold it. False if the chain could not be held, which nothing else
    /// holding a lock makes impossible here.
    template <bool Add>
    auto change_waiter_edge(Fixture &fixture, usize const i) -> bool {
        auto const token = concurrent::ChainLockTokenGenerator::next();
        arch::AutoInterruptDisabler const no_interrupts;
        auto &start = node_lock(fixture, 2 * i);
        if (!take_first(start, token)) {
            return false;
        }

        auto const walk = OwnedWaitQueueTestAccess::lock_stopping_at_cycles(fixture.thread[i]);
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
    }

    /// The same for the edge from queue |q| to its owner, thread |t|. The
    /// queue's lock is the caller's, then the owner's under the same token,
    /// then the chain after the owner.
    template <bool Add>
    auto change_owner_edge(Fixture &fixture, usize const q, usize const t) -> bool {
        auto const token = concurrent::ChainLockTokenGenerator::next();
        arch::AutoInterruptDisabler const no_interrupts;
        auto &queue_lock = node_lock(fixture, 2 * q + 1);
        auto &owner_lock = node_lock(fixture, 2 * t);
        if (!take_first(queue_lock, token)) {
            return false;
        }

        bool held = take_first(owner_lock, token);
        if (held) {
            auto const walk = OwnedWaitQueueTestAccess::lock_stopping_at_cycles(fixture.thread[t]);
            held = walk.result == Result::Ok;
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
        }
        release(queue_lock);
        return held;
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
        // The last thing this thread does with |runner|.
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
        auto const token = concurrent::ChainLockTokenGenerator::next();
        {
            arch::AutoInterruptDisabler const no_interrupts;
            auto &queue_lock = node_lock(*fixture, 2 * (LENGTH - 1) + 1);
            auto &owner_lock = thread->get_pi_lock().lock();
            ASSERT_TRUE(take_first(queue_lock, token), "the last queue is free");
            ASSERT_TRUE(take_first(owner_lock, token), "the runner's PI lock is free");
            auto const walk = OwnedWaitQueueTestAccess::lock_stopping_at_cycles(thread);
            EXPECT_TRUE(walk.result == Result::Ok, "a thread that waits for nobody ends the chain");
            OwnedWaitQueueTestAccess::add_edge(fixture->queue[LENGTH - 1], *thread, walk.cycle_at);
            OwnedWaitQueueTestAccess::unlock(thread, nullptr);
            release(owner_lock);
            release(queue_lock);
        }

        auto const want = worked_out(*fixture, edges);
        auto const &profile = OwnedWaitQueueTestAccess::profile_of(*thread);
        EXPECT_TRUE(profile.inherited.inherited_weight == want.ipv[LENGTH - 1],
                    "the runner inherits what waits behind the last queue");
        EXPECT_TRUE(profile.effective.weight == profile.base.weight + want.ipv[LENGTH - 1],
                    "and runs at its own weight and that");

        {
            arch::AutoInterruptDisabler const no_interrupts;
            auto &queue_lock = node_lock(*fixture, 2 * (LENGTH - 1) + 1);
            auto &owner_lock = thread->get_pi_lock().lock();
            ASSERT_TRUE(take_first(queue_lock, token), "the last queue is free again");
            ASSERT_TRUE(take_first(owner_lock, token), "the runner's PI lock is free again");
            OwnedWaitQueueTestAccess::remove_edge(fixture->queue[LENGTH - 1], *thread, nullptr);
            release(owner_lock);
            release(queue_lock);
        }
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

    /// The walk from a parked thread and a wake of its queue on two CPUs, in
    /// the one order that matters: the walk has read the thread's queue, and
    /// the wake takes the thread off it before the walk holds it.
    struct WakeRace {
        Fixture *fixture;
        Token walk_token{};
        std::atomic<bool> token_drawn{false};
        std::atomic<bool> queue_held{false};
        std::atomic<bool> walking{false};
        std::atomic<usize> finished{0};

        /// Written by the walker before it counts itself finished.
        Result result = Result::Backoff;
        usize taken = 0;
    };

    /// Long enough that the walk has read the thread's queue and is waiting
    /// for its lock, which it does within a few instructions of saying it is
    /// walking.
    constexpr auto WAKE_DELAY = Milliseconds(100);

    auto race_notifier(void *arg) -> i32 {
        auto &race = *static_cast<WakeRace *>(arg);
        auto &fixture = *race.fixture;
        while (!race.token_drawn.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        ustl::Option<Thread::UnparkList> batch;
        {
            // A lone acquisition draws its token now, after the walk's: the
            // walk is the older, and waits for this lock rather than giving
            // way.
            Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{fixture.queue[0].get_lock()};
            race.queue_held.store(true, std::memory_order_release);
            auto const started = time::SteadyClock::now();
            while (!race.walking.load(std::memory_order_acquire) && !timed_out(started)) {
                arch::spin_hint();
            }
            auto const walking_since = time::SteadyClock::now();
            while (time::SteadyClock::now() < walking_since + WAKE_DELAY) {
                arch::spin_hint();
            }
            batch = fixture.queue[0].lock_for_notify_operation<Thread::UnparkList>(
                1, OwnedWaitQueue::default_wake_hook());
        }
        if (batch) {
            fixture.queue[0].notify_threads(ustl::move(*batch), OwnedWaitQueue::default_wake_hook(),
                                            OwnedWaitQueue::NotifyOptions::None);
        }

        race.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto race_walker(void *arg) -> i32 {
        auto &race = *static_cast<WakeRace *>(arg);
        auto &fixture = *race.fixture;
        race.walk_token = concurrent::ChainLockTokenGenerator::next();
        race.token_drawn.store(true, std::memory_order_release);
        while (!race.queue_held.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        {
            arch::AutoInterruptDisabler const no_interrupts;
            auto &start = node_lock(fixture, 0);
            start.acquire_first_in_chain(race.walk_token);
            race.walking.store(true, std::memory_order_release);
            auto const walk = OwnedWaitQueueTestAccess::lock_refusing_cycles(fixture.thread[0]);
            race.result = walk.result;
            race.taken = held_under(fixture, race.walk_token);
            if (walk.result == Result::Ok) {
                OwnedWaitQueueTestAccess::unlock(fixture.thread[0], walk.stop_point());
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

        auto *const fixture = new (mm::ALLOC_KERNEL) Fixture{};
        ASSERT_NONNULL(fixture, "allocate the fixture");
        auto *const race = new (mm::ALLOC_KERNEL) WakeRace{};
        ASSERT_NONNULL(race, "allocate the race");
        race->fixture = fixture;
        if (!build(*fixture)) {
            FAIL("three threads park on three queues; leaking the fixture");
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

        auto const started = time::SteadyClock::now();
        while (race->finished.load(std::memory_order_acquire) < 2 && !timed_out(started)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        if (race->finished.load(std::memory_order_acquire) < 2) {
            FAIL("the walk and the wake both finish; leaking the fixture");
        }

        EXPECT_TRUE(race->result == Result::Ok, "the walk holds what is left of the chain");
        EXPECT_EQ(race->taken, T0,
                  "which is the thread alone: its queue was let go, and the queue's owner was "
                  "never reached");
        EXPECT_TRUE(OwnedWaitQueueTestAccess::walks_ended_by_a_wake() > ended_before,
                    "the walk found the thread gone from the queue once it held it");

        auto const all_back = tear_down(*fixture);
        EXPECT_TRUE(all_back, "the parked threads come back");
        if (all_back) {
            delete fixture;
            delete race;
        }
    }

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
        std::atomic<bool> woken{false};
        /// Written before |woken|, read after it.
        Status status = Status::BadState;
    };

    auto parker_routine(void *arg) -> i32 {
        auto &parker = *static_cast<Parker *>(arg);
        parker.self.store(Thread::Current::get(), std::memory_order_release);
        while (!parker.go.load(std::memory_order_acquire)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        parker.status = parker.queue->park_and_assign_owner(Thread::Current::get(), parker.owner,
                                                            time::Deadline::infinite(),
                                                            task::Interruptible::No);

        // The last thing this thread does with |parker|.
        parker.woken.store(true, std::memory_order_release);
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

    /// Takes |thread|'s edge into |queue| back, under the chain from the
    /// thread, as the wake is to do once it takes it under the chain. Until
    /// then a thread parked with its edge has it taken back this way before
    /// it is woken.
    auto take_edge_back(Thread &thread, OwnedWaitQueue &queue) -> bool {
        auto const token = concurrent::ChainLockTokenGenerator::next();
        arch::AutoInterruptDisabler const no_interrupts;
        auto &start = thread.get_pi_lock().lock();
        start.acquire_first_in_chain(token);
        auto const walk = OwnedWaitQueueTestAccess::lock_stopping_at_cycles(&thread);
        bool const held = walk.result == Result::Ok;
        if (held) {
            OwnedWaitQueueTestAccess::remove_edge(thread, queue, walk.cycle_at);
            OwnedWaitQueueTestAccess::unlock(&thread, walk.stop_point());
        }
        release(start);
        return held;
    }

    /// Wakes the first waiter of |queue|.
    auto wake_one(OwnedWaitQueue &queue) -> void {
        ustl::Option<Thread::UnparkList> batch;
        {
            Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{queue.get_lock()};
            batch = queue.lock_for_notify_operation<Thread::UnparkList>(
                1, OwnedWaitQueue::default_wake_hook());
        }
        if (batch) {
            queue.notify_threads(ustl::move(*batch), OwnedWaitQueue::default_wake_hook(),
                                 OwnedWaitQueue::NotifyOptions::None);
        }
    }

    /// Takes the edges of the |count| parkers from |parkers| back, wakes them,
    /// and waits until they are done with what they point at. True if each
    /// came back from a park that went through.
    auto unpark(OwnedWaitQueue &queue, Parker *parkers, usize count) -> bool {
        bool back = true;
        for (usize i = 0; i < count; ++i) {
            back = take_edge_back(*parkers[i].thread, queue) && back;
        }
        for (usize i = 0; i < count; ++i) {
            wake_one(queue);
        }
        auto const started = time::SteadyClock::now();
        for (usize i = 0; i < count; ++i) {
            while (!parkers[i].woken.load(std::memory_order_acquire)) {
                if (timed_out(started)) {
                    return false;
                }
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            back = back && parkers[i].status == Status::Ok;
        }
        return back;
    }

    /// A queue outside the chain, and the threads that park in it.
    struct Outside {
        OwnedWaitQueue queue;
        Parker parker[2];
    };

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

            auto const token = concurrent::ChainLockTokenGenerator::next();
            bool locked = false;
            Thread *new_owner = nullptr;
            void const *stop_point = nullptr;
            usize held = 0;
            usize left = ALL;
            bool queue_held = false;
            {
                arch::AutoInterruptDisabler const no_interrupts;
                task::AutoPreemptDisabler const no_preemption;
                auto &pi_lock = curr->get_pi_lock().lock();
                pi_lock.acquire_first_in_chain(token);
                auto const result = queue.lock_for_park_and_assign_owner_or_backoff(
                    curr, fixture->thread[c.new_owner]);
                locked = result.is_some();
                if (locked) {
                    new_owner = result->new_owner;
                    stop_point = result->stop_point;
                    held = held_under(*fixture, token);
                    queue.cancel_park_and_assign_owner_locked(curr, *result);
                    left = held_under(*fixture, token);
                    queue_held = queue.get_lock().lock().held_token() == token;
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
        Token older{};
        std::atomic<usize> finished{0};
        u64 give_ways_before = 0;

        /// Written by the walker before it counts itself finished.
        bool saw_give_way = false;
        Result thread_result = Result::Backoff;
    };

    constexpr auto GIVE_WAY_PATIENCE = Seconds(2);

    auto give_way_walker(void *arg) -> i32 {
        auto &race = *static_cast<GiveWayRace *>(arg);
        auto &parker = race.outside.parker[0];
        {
            arch::AutoInterruptDisabler const no_interrupts;
            auto &queue_lock = race.outside.queue.get_lock().lock();
            queue_lock.acquire_first_in_chain(race.older);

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
                race.thread_result = thread_lock.acquire_in_chain(race.older);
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

        // Drawn before the parker draws its own, so the walk is the older.
        race->older = concurrent::ChainLockTokenGenerator::next();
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
        Token transaction_token{};
        std::atomic<bool> token_drawn{false};
        std::atomic<bool> old_owner_held{false};
        std::atomic<usize> finished{0};

        /// Each written by its thread before it counts itself finished.
        bool site_took_queue = false;
        bool transaction_locked = false;
        usize transaction_attempts = 0;
    };

    /// The site, with a token drawn after the transaction's, as a lone
    /// acquisition's is: the younger, which the transaction would wait for.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto stubborn_site(void *arg) -> i32 {
        auto &race = *static_cast<StubbornRace *>(arg);
        auto &fixture = *race.fixture;
        while (!race.token_drawn.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        {
            arch::AutoInterruptDisabler const no_interrupts;
            auto &old_owner_lock = node_lock(fixture, race.old_chain_node);
            old_owner_lock.acquire_first_in_chain(concurrent::ChainLockTokenGenerator::next());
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
                race.site_took_queue = queue_lock.try_acquire();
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
        race.transaction_token = concurrent::ChainLockTokenGenerator::next();
        race.token_drawn.store(true, std::memory_order_release);
        while (!race.old_owner_held.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        {
            arch::AutoInterruptDisabler const no_interrupts;
            task::AutoPreemptDisabler const no_preemption;
            auto &pi_lock = curr->get_pi_lock().lock();
            auto const started = time::SteadyClock::now();
            while (!timed_out(started)) {
                ++race.transaction_attempts;
                pi_lock.acquire_first_in_chain(race.transaction_token);
                auto const locked =
                    queue.lock_for_park_and_assign_owner_or_backoff(curr, fixture.thread[0]);
                if (locked) {
                    race.transaction_locked = true;
                    queue.cancel_park_and_assign_owner_locked(curr, *locked);
                    release(queue.get_lock().lock());
                    release(pi_lock);
                    break;
                }
                release(pi_lock);
                arch::spin_hint();
            }
        }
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
} // namespace
} // namespace ours
