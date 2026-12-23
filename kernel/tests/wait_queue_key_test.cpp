/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// WaitKey: the order a wait queue wakes its waiters in, which is the order of
// their keys (WaiterState::QueueKey), and what moves a waiter in it while it is
// parked. The key is the time a thread parked plus a virtual period at its
// weight (`to_virtual_time()`), so:
//
//   WaitKey.EqualWeightsKeepArrivalOrder: waiters of one weight wake in the
//   order they parked.
//
//   WaitKey.ABaseProfileOverrideMovesAParkedWaiterAhead: a waiter that parks
//   later and is then given a much heavier base profile wakes first.
//
//   WaitKey.AnInheritedWeightMovesAParkedOwnerAhead: the same through priority
//   inheritance, a heavy thread waiting for a mutex that a parked waiter holds,
//   and the queue's lock held by the walk that carries the weight to it.
//
//   WaitKey.AHeavierWaiterDoesNotPassOneThatArrivedLongBefore: the move is
//   bounded, so a heavier waiter that parks a long time later does not pass an
//   earlier one for good, which an order by weight alone would let it.
//
// Why an in-kernel test: a wait queue's order is only seen by waking its
// waiters, and a parked waiter is changed by another thread while it is parked.
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <ustl/option.hpp>

namespace ours {
namespace {
    using task::Thread;

    constexpr auto STUCK_AFTER = Seconds(20);
    constexpr auto POLL_INTERVAL = Milliseconds(2);

    /// The waiters are light, and a raised one weighs about twenty times as much, which moves its key
    /// earlier by KEY_GAP: a later arrival within that gap passes an earlier one. A light waiter is
    /// what makes the gap many times the few milliseconds between two arrivals.
    constexpr usize WAITER_PRIORITY = task::DEFAULT_PRIORITY - 7;
    constexpr usize RAISED_PRIORITY = task::DEFAULT_PRIORITY + 8;
    static_assert(WAITER_PRIORITY > task::IDLE_PRIORITY);
    static_assert(RAISED_PRIORITY <= task::HIGHEST_PRIORITY);

    constexpr task::SchedDuration KEY_GAP =
        task::to_virtual_time(task::scheduling_period(),
                              task::priority_to_weight(WAITER_PRIORITY)) -
        task::to_virtual_time(task::scheduling_period(), task::priority_to_weight(RAISED_PRIORITY));
    static_assert(KEY_GAP >= task::to_sched_duration(Milliseconds(30)),
                  "the later waiter may arrive too late to pass the first");

    /// Well past KEY_GAP, so the later arrival's key is later still.
    constexpr auto LONG_BEFORE = Milliseconds(200);
    static_assert(KEY_GAP < task::to_sched_duration(LONG_BEFORE / 2));

    struct KeyCase;

    struct Waiter {
        KeyCase *owner = nullptr;
        Thread *thread = nullptr;
        /// Takes the mutex before it parks, and holds it until it is woken.
        bool takes_mutex = false;
        /// The place in the order the waiters were woken in, from one; zero until it is woken.
        std::atomic<usize> woke_as{0};
        std::atomic<bool> done{false};
    };

    struct Contender {
        KeyCase *owner = nullptr;
        Thread *thread = nullptr;
        std::atomic<bool> done{false};
    };

    struct KeyCase {
        task::WaitQueue queue;
        sync::Mutex mutex;
        Waiter waiter[2];
        Contender contender;
        std::atomic<usize> woken{0};
    };

    /// Holds the mutex only when asked to, which the analysis cannot follow.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto waiter_routine(void *arg) -> i32 {
        auto &waiter = *static_cast<Waiter *>(arg);
        auto &key_case = *waiter.owner;
        auto *const curr = Thread::Current::get();

        if (waiter.takes_mutex) {
            key_case.mutex.acquire();
        }
        {
            // As the waiter of an event parks, its PI lock held across the park.
            Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> const guard{
                curr->get_pi_lock()};
            auto _ = key_case.queue.park_thread(curr, time::Deadline::infinite(),
                                                task::ThreadSignals::None, task::Interruptible::No);
        }
        waiter.woke_as.store(key_case.woken.fetch_add(1, std::memory_order_acq_rel) + 1,
                             std::memory_order_release);
        if (waiter.takes_mutex) {
            key_case.mutex.release();
        }

        // Once the test sees |done| it may free |waiter|, so nothing after this store reads it.
        waiter.done.store(true, std::memory_order_release);
        return 0;
    }

    auto contender_routine(void *arg) -> i32 {
        auto &contender = *static_cast<Contender *>(arg);
        contender.owner->mutex.acquire();
        contender.owner->mutex.release();

        // Once the test sees |done| it may free |contender|, so nothing after this store reads it.
        contender.done.store(true, std::memory_order_release);
        return 0;
    }

    auto timed_out(time::SteadyClock::TimePoint const started) -> bool {
        return time::SteadyClock::now() >= started + STUCK_AFTER;
    }

    auto sleep_for(Duration const duration) -> void {
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
    }

    template <typename Condition>
    auto poll_until(Condition const &condition) -> bool {
        auto const started = time::SteadyClock::now();
        while (!condition()) {
            if (timed_out(started)) {
                return false;
            }
            sleep_for(POLL_INTERVAL);
        }
        return true;
    }

    auto start(Thread *&out, char const *const name, Thread::StartRoutine const entry,
               void *const arg, usize const priority) -> bool {
        out = Thread::spawn(name, entry, arg, priority);
        if (out == nullptr) {
            return false;
        }
        auto _ = out->detach();
        auto _ = out->resume();
        return true;
    }

    /// Parks a waiter and waits until |count| are parked in the queue.
    auto park_waiter(KeyCase &key_case, usize const index, usize const count,
                     bool const takes_mutex) -> bool {
        auto &waiter = key_case.waiter[index];
        waiter.owner = &key_case;
        waiter.takes_mutex = takes_mutex;
        if (!start(waiter.thread, "wait-key", waiter_routine, &waiter, WAITER_PRIORITY)) {
            return false;
        }
        return poll_until([&key_case, count] {
            Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{key_case.queue.get_lock()};
            return key_case.queue.size() == count;
        });
    }

    /// Wakes the waiter at the head of the queue, as a notify does.
    auto wake_one(KeyCase &key_case) -> void {
        ustl::Option<Thread::UnparkList> batch;
        {
            Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{key_case.queue.get_lock()};
            batch = key_case.queue.lock_for_notify_one<Thread::UnparkList>(Status::Ok);
        }
        if (batch) {
            task::Scheduler::unpark_thread(ustl::move(*batch));
        }
    }

    /// Wakes the head of the queue and returns which waiter it was, or two if none came back.
    auto first_woken(KeyCase &key_case) -> usize {
        wake_one(key_case);
        if (!poll_until(
                [&key_case] { return key_case.woken.load(std::memory_order_acquire) >= 1; })) {
            return 2;
        }
        for (usize i = 0; i < 2; ++i) {
            if (key_case.waiter[i].woke_as.load(std::memory_order_acquire) == 1) {
                return i;
            }
        }
        return 2;
    }

    /// Wakes what is left and waits for every thread to be done, then frees the case.
    auto finish(KeyCase *const key_case, bool const with_contender) -> bool {
        wake_one(*key_case);
        auto const done = poll_until([key_case, with_contender] {
            auto all = key_case->waiter[0].done.load(std::memory_order_acquire) &&
                       key_case->waiter[1].done.load(std::memory_order_acquire);
            if (with_contender) {
                all = all && key_case->contender.done.load(std::memory_order_acquire);
            }
            return all;
        });
        if (done) {
            delete key_case;
        }
        return done;
    }

    KTEST(WaitKey, EqualWeightsKeepArrivalOrder) {
        auto *const key_case = new (mm::ALLOC_KERNEL) KeyCase{};
        ASSERT_NONNULL(key_case, "allocate the case");
        if (!park_waiter(*key_case, 0, 1, false) || !park_waiter(*key_case, 1, 2, false)) {
            FAIL("both waiters park; leaking the case");
        }

        EXPECT_TRUE(first_woken(*key_case) == 0, "the one that parked first wakes first");
        if (!finish(key_case, false)) {
            FAIL("every thread finishes; leaking the case");
        }
    }

    KTEST(WaitKey, ABaseProfileOverrideMovesAParkedWaiterAhead) {
        auto *const key_case = new (mm::ALLOC_KERNEL) KeyCase{};
        ASSERT_NONNULL(key_case, "allocate the case");
        if (!park_waiter(*key_case, 0, 1, false) || !park_waiter(*key_case, 1, 2, false)) {
            FAIL("both waiters park; leaking the case");
        }

        key_case->waiter[1].thread->override_base_profile(
            task::BaseProfile(static_cast<i32>(RAISED_PRIORITY)));

        EXPECT_TRUE(first_woken(*key_case) == 1,
                    "the later arrival, made heavier while it waits, wakes first");
        if (!finish(key_case, false)) {
            FAIL("every thread finishes; leaking the case");
        }
    }

    KTEST(WaitKey, AnInheritedWeightMovesAParkedOwnerAhead) {
        auto *const key_case = new (mm::ALLOC_KERNEL) KeyCase{};
        ASSERT_NONNULL(key_case, "allocate the case");
        if (!park_waiter(*key_case, 0, 1, false) || !park_waiter(*key_case, 1, 2, true)) {
            FAIL("both waiters park; leaking the case");
        }

        // A heavier thread waits for the mutex the later waiter holds while it is parked, and
        // lends it its weight.
        key_case->contender.owner = key_case;
        if (!start(key_case->contender.thread, "wait-key-heavy", contender_routine,
                   &key_case->contender, task::HIGHEST_PRIORITY)) {
            FAIL("the heavier thread starts; leaking the case");
        }
        if (!poll_until([key_case] { return key_case->contender.thread->is_state_parked(); })) {
            FAIL("the heavier thread waits for the mutex; leaking the case");
        }

        EXPECT_TRUE(first_woken(*key_case) == 1,
                    "the waiter that holds what a heavier thread waits for wakes first");
        if (!finish(key_case, true)) {
            FAIL("every thread finishes; leaking the case");
        }
    }

    KTEST(WaitKey, AHeavierWaiterDoesNotPassOneThatArrivedLongBefore) {
        auto *const key_case = new (mm::ALLOC_KERNEL) KeyCase{};
        ASSERT_NONNULL(key_case, "allocate the case");
        if (!park_waiter(*key_case, 0, 1, false)) {
            FAIL("the first waiter parks; leaking the case");
        }
        sleep_for(LONG_BEFORE);
        if (!park_waiter(*key_case, 1, 2, false)) {
            FAIL("the second waiter parks; leaking the case");
        }
        key_case->waiter[1].thread->override_base_profile(
            task::BaseProfile(static_cast<i32>(RAISED_PRIORITY)));

        EXPECT_TRUE(first_woken(*key_case) == 0,
                    "a much later arrival, however heavy, does not pass the first");
        if (!finish(key_case, false)) {
            FAIL("every thread finishes; leaking the case");
        }
    }
} // namespace
} // namespace ours
