/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// A thread that goes to sleep says so before it leaves its run queue. A change of its weight that
// comes in between is a change to a thread the queue still counts, though its state reads asleep.
// Counted at the old weight and taken off at the new one, it would leave the CPU's load wrong by
// the difference for as long as the machine runs, and the balancer goes by that load.
//
// So the tests make such a change and then ask the CPU, once nothing is on its queue, what weight
// it still counts. Whatever else runs there does not matter: with nothing queued the answer is
// zero.
//
// The moment is short, and each test gets it in its own way. A park is held open: the thread does
// the two halves of WaitQueue's park itself, and lets go of its PI lock between them with
// interrupts off until the change is made. An exit is the real one, which is Dead with its PI lock
// free on its way to its last switch, and the change is made over and over while it goes.
//
// Why an in-kernel test: the load is a CPU's, and the change is made from another CPU while that
// one is in the middle of a block.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using kconcurrent::ChainLockTransaction;
    using task::SchedulerTestAccess;
    using task::Thread;
    using ChainGuard = kconcurrent::ChainLockGuard<sync::ChainSpinLock>;

    /// The test thread makes the changes, and the thread it changes sleeps elsewhere.
    constexpr CpuNum TEST_CPU = 0;
    constexpr CpuNum SLEEPER_CPU = 1;

    constexpr usize RAISED_PRIORITY = task::DEFAULT_PRIORITY + 8;
    constexpr usize LOWERED_PRIORITY = task::DEFAULT_PRIORITY - 8;
    static_assert(RAISED_PRIORITY <= task::HIGHEST_PRIORITY);

    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto STUCK_AFTER = Seconds(20);
    /// How long the sleeper stays between saying that it is asleep and leaving, at most. Interrupts
    /// are off on its CPU for all of it, which the lockup detector takes for a hang after ten
    /// seconds, so that a test that goes wrong meanwhile would take the machine with it.
    constexpr auto HELD_AT_MOST = Seconds(4);
    /// How long a test waits for what it needs to happen meanwhile.
    constexpr auto CHANGED_WITHIN = Seconds(2);
    static_assert(CHANGED_WITHIN < HELD_AT_MOST);

    template <typename Predicate>
    auto eventually(Predicate &&holds, Duration const within = STUCK_AFTER) -> bool {
        auto const give_up = time::SteadyClock::now() + within;
        while (!holds()) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    auto is_set(std::atomic<bool> const &flag) -> bool {
        return eventually([&] { return flag.load(std::memory_order_acquire); });
    }

    /// The weight |cpu| counts at a moment nothing is on its queue. None if no such moment comes.
    auto weight_when_empty(CpuNum const cpu) -> ustl::Option<task::Weight> {
        SchedulerTestAccess::Load load;
        auto const is_empty = [&] {
            load = SchedulerTestAccess::load(cpu);
            return load.num_runnable == 0;
        };
        if (!eventually(is_empty)) {
            return ustl::none();
        }
        return ustl::some(load.weight);
    }

    /// Whether |cpu| counts no weight once nothing is on its queue.
    auto counts_nothing(CpuNum const cpu) -> bool {
        auto const weight = weight_when_empty(cpu);
        return weight && *weight == task::Weight{};
    }

    /// A thread that parks with its PI lock free for a while between saying that it is asleep and
    /// leaving its run queue.
    struct Sleeper {
        task::WaitQueue queue;
        /// Held by the sleeper from before it parks until it has woken.
        sync::Mutex mutex;
        std::atomic<bool> asleep{false};
        std::atomic<bool> may_leave{false};
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto sleeper_routine(void *arg) -> i32 {
        auto &sleeper = *static_cast<Sleeper *>(arg);
        auto *const curr = Thread::Current::get();
        auto const deadline = time::Deadline::infinite();

        sleeper.mutex.acquire();
        {
            // What a CPU keeps from here to the switch: an interrupt that found the thread asleep
            // could try to wake it on the CPU it has not left.
            arch::AutoInterruptDisabler const no_interrupts;
            task::AutoPreemptDisabler const no_preemption;

            auto const fall_asleep =
                [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> ChainLockTransaction::Result<> {
                ChainGuard const pi_guard{curr->get_pi_lock().lock()};
                ChainGuard queue_guard{sleeper.queue.get_lock().lock(), ChainGuard::DEFER};
                if (!queue_guard.acquire_or_backoff()) {
                    return ChainLockTransaction::Action::Backoff;
                }
                ChainLockTransaction::finalize();
                auto _ = sleeper.queue.park_thread_preamble_locked(
                    curr, deadline, task::ThreadSignals::None, task::Interruptible::No);
                return ChainLockTransaction::Done{};
            };
            ChainLockTransaction::until_done(lockdep::IrqSaveAndPreemptDisable{}, fall_asleep);

            sleeper.asleep.store(true, std::memory_order_release);
            auto const leave_by = time::SteadyClock::now() + HELD_AT_MOST;
            while (!sleeper.may_leave.load(std::memory_order_acquire) &&
                   time::SteadyClock::now() < leave_by) {
                arch::spin_hint();
            }

            Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> const guard{
                curr->get_pi_lock()};
            auto _ = sleeper.queue.park_thread_postamble(curr, deadline);
        }
        sleeper.mutex.release();
        return 0;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto waiter_routine(void *arg) -> i32 {
        auto &sleeper = *static_cast<Sleeper *>(arg);
        sleeper.mutex.acquire();
        sleeper.mutex.release();
        return 0;
    }

    auto return_at_once(void *) -> i32 {
        return 0;
    }

    /// A thread that is to run |routine| on |cpu| once it is resumed, and to be joined. Null if it
    /// cannot be made.
    [[nodiscard]]
    auto spawn_on(CpuNum const cpu, char const *const name, Thread::StartRoutine const routine,
                  void *const arg) -> Thread * {
        auto *const thread = Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            return nullptr;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        return thread;
    }

    auto join(Thread &thread) -> bool {
        auto const deadline = time::Deadline::at(time::SteadyClock::now() + STUCK_AFTER);
        return thread.join(nullptr, deadline) == Status::Ok;
    }

    auto has_left_its_queue(Thread &thread) -> bool {
        return SchedulerTestAccess::placement(thread).state == task::Placement::State::OffQueue;
    }

    /// Lets |sleeper| leave its queue, and answers whether its CPU counts nothing for it then.
    auto leaves_no_weight_behind(Sleeper &sleeper, Thread &thread) -> bool {
        sleeper.may_leave.store(true, std::memory_order_release);
        return eventually([&] { return has_left_its_queue(thread); }) &&
               counts_nothing(SLEEPER_CPU);
    }

    /// Keeps the test thread off the CPU it asks about while a test runs.
    class OnTestCpu {
      public:
        OnTestCpu() {
            Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(TEST_CPU));
        }
        ~OnTestCpu() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        }

      private:
        USTL_NO_MOVEABLE_AND_COPYABLE(OnTestCpu);
    };

    KTEST(BlockWeight, ABaseWeightThatChangesAsAThreadFallsAsleepIsCounted) {
        if (!Cpu::is_online(SLEEPER_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }
        OnTestCpu const pinned;
        ASSERT_TRUE(counts_nothing(SLEEPER_CPU), "the CPU counts right before the test");

        auto *const sleeper = new (mm::ALLOC_KERNEL) Sleeper{};
        ASSERT_NONNULL(sleeper, "allocate the sleeper");
        auto *const thread = spawn_on(SLEEPER_CPU, "block-weight", sleeper_routine, sleeper);
        ASSERT_NONNULL(thread, "spawn the sleeper");
        auto _ = thread->resume();
        if (!is_set(sleeper->asleep)) {
            FAIL("the sleeper gets to its park; leaking the case");
        }

        thread->override_base_profile(task::BaseProfile{static_cast<i32>(RAISED_PRIORITY)});
        EXPECT_FALSE(has_left_its_queue(*thread), "the change met it on its run queue");
        EXPECT_TRUE(leaves_no_weight_behind(*sleeper, *thread),
                    "the CPU counts nothing once the sleeper has left");
        EXPECT_TRUE(SchedulerTestAccess::standing(*thread).effective ==
                        task::BaseProfile{static_cast<i32>(RAISED_PRIORITY)}.weight,
                    "and the sleeper has its new weight");

        sleeper->queue.notify_one(Status::Ok);
        if (!join(*thread)) {
            FAIL("the sleeper wakes and ends; leaking the case");
        }
        EXPECT_TRUE(counts_nothing(SLEEPER_CPU), "nor after it has run at that weight");
        delete sleeper;
    }

    KTEST(BlockWeight, AWeightInheritedAsAThreadFallsAsleepIsCounted) {
        if (!Cpu::is_online(SLEEPER_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }
        OnTestCpu const pinned;
        ASSERT_TRUE(counts_nothing(SLEEPER_CPU), "the CPU counts right before the test");

        auto *const sleeper = new (mm::ALLOC_KERNEL) Sleeper{};
        ASSERT_NONNULL(sleeper, "allocate the sleeper");
        auto *const thread = spawn_on(SLEEPER_CPU, "block-weight", sleeper_routine, sleeper);
        ASSERT_NONNULL(thread, "spawn the sleeper");
        // Made before the sleeper holds its CPU: a thread's stack is mapped under a lock that
        // another CPU may hold while it waits for every CPU to answer a TLB shootdown.
        auto *const waiter = spawn_on(TEST_CPU, "block-weight-pi", waiter_routine, sleeper);
        ASSERT_NONNULL(waiter, "spawn the waiter");
        auto _ = thread->resume();
        if (!is_set(sleeper->asleep)) {
            FAIL("the sleeper gets to its park; leaking the case");
        }

        // It waits for the sleeper's mutex, and so lends it its weight.
        auto _ = waiter->resume();
        auto const inherits = [&] {
            return SchedulerTestAccess::standing(*thread).inherited != task::Weight{};
        };
        if (!eventually(inherits, CHANGED_WITHIN)) {
            FAIL("the sleeper inherits the waiter's weight; leaking the case");
        }
        EXPECT_FALSE(has_left_its_queue(*thread), "the change met it on its run queue");
        EXPECT_TRUE(leaves_no_weight_behind(*sleeper, *thread),
                    "the CPU counts nothing once the sleeper has left");

        sleeper->queue.notify_one(Status::Ok);
        if (!join(*thread) || !join(*waiter)) {
            FAIL("both end; leaking the case");
        }
        EXPECT_TRUE(counts_nothing(SLEEPER_CPU), "nor after it has run at that weight");
        delete sleeper;
    }

    KTEST(BlockWeight, AWeightThatChangesAsAThreadExitsIsCounted) {
        if (!Cpu::is_online(SLEEPER_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }
        OnTestCpu const pinned;
        ASSERT_TRUE(counts_nothing(SLEEPER_CPU), "the CPU counts right before the test");

        constexpr usize EXITS = 50;
        constexpr usize PRIORITIES[] = {LOWERED_PRIORITY, RAISED_PRIORITY};
        for (usize i = 0; i < EXITS; ++i) {
            auto *const thread =
                spawn_on(SLEEPER_CPU, "block-weight-exit", return_at_once, nullptr);
            ASSERT_NONNULL(thread, "spawn thread {}", i);
            auto _ = thread->resume();

            auto const give_up = time::SteadyClock::now() + STUCK_AFTER;
            for (usize change = 0; !has_left_its_queue(*thread); ++change) {
                auto const priority = PRIORITIES[change % 2];
                thread->override_base_profile(task::BaseProfile{static_cast<i32>(priority)});
                ASSERT_TRUE(time::SteadyClock::now() < give_up, "thread {} ends", i);
            }
            ASSERT_TRUE(join(*thread), "thread {} is joined", i);
            ASSERT_TRUE(counts_nothing(SLEEPER_CPU), "the CPU counts nothing after exit {}", i);
        }
    }
} // namespace
} // namespace ours
