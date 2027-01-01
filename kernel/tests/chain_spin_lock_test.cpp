/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// ChainSpinLock: the lock of a thread's PI lock, taken alone, as a SpinLock is.
//
// AloneBehavesLikeASpinLock checks what the code around the lock relies on,
// on one CPU: a held lock is seen as held by this CPU and not by a try, it is
// counted among the spin locks held (what the page fault path and the
// reschedule's assertion read), and releasing it makes it free again.
//
// ACallerWithInterruptsOffSavesNothing holds it with NoIrqSave: the same lock
// and the same transaction around it, with interrupts left as they were.
//
// ExcludesAcrossCpus is the one that needs more CPUs: every CPU takes the same
// lock for a plain read-spin-write of a counter, so two inside at once lose an
// increment, and each draws its own token to wait under, so a token that
// ranked two waiters the same way, or never let an older one in, shows as a
// wrong count or a thread that does not finish.
//
// AThreadThatHoldsNoneCountsNone reads the count as an assertion does, with
// preemption on: a thread that moves to another CPU in the middle of the read
// must not be told of the locks held there.
//
// Not covered here: a blocking thread letting its PI lock go around the switch
// and taking it again. Every block does that, so every test that sleeps covers
// it.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "chain_spin_lock_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ktest/ktest.hpp>
#include <ktest/thread_group.hpp>
#include <ktl/vec.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    constexpr usize ROUNDS = 20'000;
    constexpr auto STUCK_AFTER = Seconds(20);
    constexpr auto POLL_INTERVAL = Milliseconds(10);

    /// A try on a lock the caller holds, which the analysis refuses to see: the
    /// point of the call is what the lock answers to it.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto try_acquire_held(sync::ChainSpinLock &lock) -> bool {
        return lock.try_acquire() == sync::ChainSpinLock::Result::Ok;
    }

    KTEST(ChainSpinLock, ACallerWithInterruptsOffSavesNothing) {
        using Transaction = kconcurrent::ChainLockTransaction;
        lockdep::Lock<sync::ChainSpinLock> lock{lockdep::lock_class<struct ChainSpinLockNoSave>};

        arch::AutoInterruptDisabler const no_interrupts;
        {
            Guard const guard{lock, sync::NoIrqSave};
            EXPECT_TRUE(lock.lock().is_held(), "this CPU holds the lock");
            EXPECT_TRUE(lock.lock().is_held_by_transaction(), "in a transaction of its own");
        }
        EXPECT_FALSE(lock.lock().is_locked(), "a released lock is free");
        EXPECT_NULL(Transaction::active(), "and its transaction is over");
        EXPECT_TRUE(arch::irqs_disabled(), "interrupts are still off");
    }

    KTEST(ChainSpinLock, AloneBehavesLikeASpinLock) {
        lockdep::Lock<sync::ChainSpinLock> lock{lockdep::lock_class<struct ChainSpinLockAlone>};

        // Interrupts off for the whole of it, so every count read below is one
        // CPU's and nothing can move the thread to another between the reads.
        arch::AutoInterruptDisabler const no_interrupts;
        auto const held_before = sync::SpinLock::num_held_cpu();
        EXPECT_FALSE(lock.lock().is_locked(), "a new lock is free");

        {
            Guard const guard{lock, IrqSave};
            EXPECT_TRUE(lock.lock().is_locked(), "a held lock is locked");
            EXPECT_TRUE(lock.lock().is_held(), "and this CPU is its holder");
            EXPECT_EQ(sync::SpinLock::num_held_cpu(), held_before + 1,
                      "and is counted among the spin locks held");

            EXPECT_FALSE(try_acquire_held(lock.lock()), "a try on a held lock fails");
            EXPECT_EQ(sync::SpinLock::num_held_cpu(), held_before + 1, "and counts nothing");
            EXPECT_TRUE(lock.lock().is_held(), "and leaves the holder as it was");
        }

        EXPECT_FALSE(lock.lock().is_locked(), "a released lock is free");
        EXPECT_FALSE(lock.lock().is_held(), "and has no holder");
        EXPECT_EQ(sync::SpinLock::num_held_cpu(), held_before, "and is no longer counted");

        {
            kconcurrent::ChainLockTransaction transaction;
            if (try_acquire_held(lock.lock())) {
                lock.lock().assert_held();
                EXPECT_TRUE(lock.lock().is_held(), "a try on a free lock takes it, as the holder");
                EXPECT_EQ(sync::SpinLock::num_held_cpu(), held_before + 1, "and counts it");
                lock.lock().release();
            } else {
                FAIL("a try on a free lock takes it");
            }
        }
        EXPECT_EQ(sync::SpinLock::num_held_cpu(), held_before, "and its release uncounts it");
    }

    struct StressState {
        lockdep::Lock<sync::ChainSpinLock> lock{lockdep::lock_class<struct ChainSpinLockStress>};
        /// Guarded by |lock|. Deliberately not atomic: see the file note.
        usize counter = 0;
        std::atomic<usize> finished{0};
        std::atomic<usize> not_held{0};
    };

    auto worker_routine(void *arg) -> i32 {
        auto &state = *static_cast<StressState *>(arg);

        for (usize i = 0; i < ROUNDS; ++i) {
            Guard const guard{state.lock, IrqSave};
            if (!state.lock.lock().is_held()) {
                state.not_held.fetch_add(1, std::memory_order_relaxed);
            }

            auto const before = state.counter;
            arch::spin_hint();
            state.counter = before + 1;
        }

        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    KTEST(ChainSpinLock, ExcludesAcrossCpus) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        auto const num_workers = num_cpus < 4 ? num_cpus : usize{4};

        // On the heap and leaked when a worker does not come back: it still
        // points here after the test has returned.
        auto *const state = new (mm::ALLOC_KERNEL) StressState{};
        ASSERT_NONNULL(state, "allocate the stress state");

        auto const started = time::SteadyClock::now();
        for (usize i = 0; i < num_workers; ++i) {
            auto *const thread = task::Thread::spawn("chain-spin-lock", worker_routine, state,
                                                     task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(thread, "spawn worker {}", i);
            thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i % num_cpus)));
            auto _ = thread->detach();
            auto _ = thread->resume();
        }

        auto const give_up = started + STUCK_AFTER;
        while (state->finished.load(std::memory_order_acquire) < num_workers &&
               time::SteadyClock::now() < give_up) {
            auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        auto const elapsed = time::SteadyClock::now() - started;

        auto const finished = state->finished.load(std::memory_order_acquire);
        if (finished < num_workers) {
            log::error("chainspinlock: STUCK -- {}/{} workers finished after {} ms", finished,
                       num_workers, duration_cast<Milliseconds>(elapsed).count());
            FAIL("all the workers finish before the timeout; leaking the state");
        }

        auto const counter = state->counter;
        auto const not_held = state->not_held.load(std::memory_order_relaxed);
        delete state;

        EXPECT_EQ(counter, ROUNDS * num_workers,
                  "no increment is lost, so no two threads were inside at once");
        EXPECT_EQ(not_held, 0u, "the thread inside always sees its own CPU as the holder");
        log::info("chainspinlock: {} rounds x {} threads in {} us", ROUNDS, num_workers,
                  duration_cast<Microseconds>(elapsed).count());
    }

    /// One CPU holds the lock under a token for a while; another takes it as the
    /// first lock of a transaction begun before that token was drawn, or after.
    struct FirstInChain {
        sync::ChainSpinLock lock;
        /// Drawn by the holder, after the taker's transaction, if not drawn before it.
        sync::ChainSpinLockTestAccess::Token holder_token{};
        std::atomic<bool> holder_runs{false};
        std::atomic<bool> taker_began{false};
        std::atomic<bool> held{false};
        std::atomic<bool> looked{false};
        std::atomic<usize> finished{0};

        /// Written by the taker before it counts itself finished.
        bool found_held = false;
        bool took = false;
    };

    constexpr auto HOLD_FOR = Milliseconds(20);

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto first_in_chain_holder(void *arg) -> i32 {
        using Locks = sync::ChainSpinLockTestAccess;
        auto &state = *static_cast<FirstInChain *>(arg);
        state.holder_runs.store(true, std::memory_order_release);
        {
            arch::AutoInterruptDisabler const no_interrupts;
            while (!state.taker_began.load(std::memory_order_acquire)) {
                arch::spin_hint();
            }
            if (!state.holder_token.is_valid()) {
                state.holder_token = Locks::draw();
            }
            auto const taken = Locks::hold(state.lock, state.holder_token);
            state.held.store(true, std::memory_order_release);
            // Held on until the taker has looked at it, however late its
            // thread starts, and a while after, so that it waits.
            auto const patience = time::SteadyClock::now() + STUCK_AFTER;
            while (!state.looked.load(std::memory_order_acquire) &&
                   time::SteadyClock::now() < patience) {
                arch::spin_hint();
            }
            auto const until = time::SteadyClock::now() + HOLD_FOR;
            while (time::SteadyClock::now() < until) {
                arch::spin_hint();
            }
            if (taken == Locks::Result::Ok) {
                Locks::drop(state.lock);
            }
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto first_in_chain_taker(void *arg) -> i32 {
        auto &state = *static_cast<FirstInChain *>(arg);
        // Interrupts stay off from the transaction's start, so it starts once nothing this thread
        // waits for needs this CPU.
        while (!state.holder_runs.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        {
            arch::AutoInterruptDisabler const no_interrupts;
            kconcurrent::ChainLockTransaction transaction;
            state.taker_began.store(true, std::memory_order_release);
            while (!state.held.load(std::memory_order_acquire)) {
                arch::spin_hint();
            }
            state.found_held = state.lock.is_locked();
            state.looked.store(true, std::memory_order_release);
            state.lock.acquire_first_in_chain();
            state.took = state.lock.is_held_by_transaction() && state.lock.is_held();
            state.lock.release();
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    /// The first lock of a walk is waited for whoever holds it: an older
    /// holder answers "back off", which with nothing else held means only
    /// "wait", and a younger one answers "retry".
    KTEST(ChainSpinLock, TheFirstLockOfAWalkWaitsForAnyHolder) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }

        for (bool const holder_older: {true, false}) {
            auto *const state = new (mm::ALLOC_KERNEL) FirstInChain{};
            ASSERT_NONNULL(state, "allocate the state");
            if (holder_older) {
                state->holder_token = sync::ChainSpinLockTestAccess::draw();
            }

            // The taker first: the holder spins with interrupts off until the
            // taker is on its way, and must not wait on this thread to start
            // it, which may share its CPU.
            task::Thread::StartRoutine const routines[] = {first_in_chain_taker,
                                                           first_in_chain_holder};
            for (usize i = 0; i < 2; ++i) {
                auto *const thread =
                    task::Thread::spawn("chain-first", routines[i], state, task::DEFAULT_PRIORITY);
                ASSERT_NONNULL(thread, "spawn thread {}", i);
                thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i)));
                auto _ = thread->detach();
                auto _ = thread->resume();
            }

            auto const give_up = time::SteadyClock::now() + STUCK_AFTER;
            while (state->finished.load(std::memory_order_acquire) < 2 &&
                   time::SteadyClock::now() < give_up) {
                auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            if (state->finished.load(std::memory_order_acquire) < 2) {
                FAIL("both threads finish; leaking the state");
            }

            EXPECT_TRUE(state->found_held, "the taker came while the lock was held (older {})",
                        holder_older);
            EXPECT_TRUE(state->took, "and took it once it was let go (older {})", holder_older);
            delete state;
        }
    }

    struct CountReaders {
        std::atomic<bool> stop{false};
        std::atomic<usize> num_misread{0};
    };

    /// Reads the count while it holds nothing, and holds a lock in between, for the others to
    /// misread.
    auto read_count(void *arg) -> i32 {
        auto &readers = *static_cast<CountReaders *>(arg);
        lockdep::Lock<sync::ChainSpinLock> own{lockdep::lock_class<struct ChainSpinLockOwn>};

        while (!readers.stop.load(std::memory_order_relaxed)) {
            for (auto i = 0; i < 64; ++i) {
                if (sync::SpinLock::num_held_cpu() != 0) {
                    readers.num_misread.fetch_add(1, std::memory_order_relaxed);
                }
            }
            Guard const guard{own, IrqSave};
            for (auto i = 0; i < 64; ++i) {
                arch::spin_hint();
            }
        }
        return 0;
    }

    KTEST(ChainSpinLock, AThreadThatHoldsNoneCountsNone) {
        constexpr auto NUM_MOVES = usize{200};
        auto const cpus = Cpu::online_mask();
        if (cpus.count() < 2) {
            KTEST_SKIP("needs a second CPU to move to");
        }

        CountReaders readers;
        ktest::ThreadGroup threads{[&] { readers.stop = true; }};
        ktl::Vec<task::Thread *> moved;
        for (auto i = usize{0}; i < cpus.count(); ++i) {
            auto *const thread =
                threads.spawn("lock-count-reader", read_count, &readers, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(thread);
            ASSERT_TRUE(moved.try_push_back(thread).is_ok());
            auto _ = thread->resume();
        }

        auto next = usize{0};
        for (auto i = usize{0}; i < NUM_MOVES; ++i) {
            cpus.for_each([&](CpuNum const cpu) {
                moved[next++ % moved.size()]->set_cpu_affinity_hard(CpuMask::of(cpu));
            });
            next += 1;
            auto _ = task::Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }
        threads.finish();
        EXPECT_EQ(readers.num_misread.load(), 0_usize, "reads that counted another CPU's locks");
    }
} // namespace
} // namespace ours
