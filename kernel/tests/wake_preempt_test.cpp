/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// WakePreempt.*: a reschedule that becomes due is carried out, wherever it was asked for.
//
// Most of these run on one CPU, with the test's own thread as the waker: what it reads on the line
// after a wake tells whether the woken thread has run by then.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/ipi_service.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/semaphore.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/clock.hpp>

#include <array>
#include <atomic>
#include <concepts>

#include "scheduler_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>
#include <ktest/thread_group.hpp>

namespace ours {
namespace {
    using task::SchedulerTestAccess;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr usize ROUNDS = 20;

    /// Outranks the test's own thread, and has far more time than a round takes.
    auto urgent() -> task::BaseProfile {
        return task::BaseProfile{task::DeadlineParams{task::to_sched_duration(Milliseconds(5)),
                                                      task::to_sched_duration(Milliseconds(50))}};
    }

    auto spin_for(Duration const duration) -> void {
        auto const until = time::SteadyClock::now() + duration;
        while (time::SteadyClock::now() < until) {
            arch::spin_hint();
        }
    }

    template <std::predicate Done>
    auto sleep_until_true(Done const &done) -> bool {
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!done()) {
            if (time::SteadyClock::now() > give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }
        return true;
    }

    auto is_parked(Thread &thread) -> bool {
        return SchedulerTestAccess::standing(thread).parked;
    }

    /// A thread that counts how often it has been woken.
    template <typename Wake>
    struct Sleeper {
        Wake wake;
        std::atomic<usize> wakes{0};
        std::atomic<bool> stop{false};

        static auto run(void *const arg) -> i32 {
            auto &self = *static_cast<Sleeper *>(arg);
            while (!self.stop.load(std::memory_order_acquire)) {
                auto _ = self.wake.wait();
                self.wakes.fetch_add(1, std::memory_order_acq_rel);
            }
            return 0;
        }
    };

    /// How many of ROUNDS wakes by |give| had run the sleeper by the time they returned.
    template <typename Wake, std::invocable<Wake &> Give>
    auto count_immediate_wakes(Sleeper<Wake> &sleeper, Give const &give) -> usize {
        auto const here = CpuMask::of(Cpu::id());
        Thread::Current::get()->set_cpu_affinity_hard(here);
        ktest::ThreadGroup threads{[&] {
            sleeper.stop.store(true, std::memory_order_release);
            give(sleeper.wake);
        }};
        auto *const thread = threads.spawn("wake/sleeper", &Sleeper<Wake>::run, &sleeper, urgent());
        if (thread == nullptr) {
            return 0;
        }
        thread->set_cpu_affinity_hard(here);
        auto _ = thread->resume();

        usize immediate = 0;
        for (usize round = 0; round < ROUNDS; ++round) {
            if (!sleep_until_true([&] { return is_parked(*thread); })) {
                return immediate;
            }
            auto const before = sleeper.wakes.load(std::memory_order_acquire);
            give(sleeper.wake);
            immediate += sleeper.wakes.load(std::memory_order_acquire) == before + 1 ? 1 : 0;
        }
        return immediate;
    }

    KTEST(WakePreempt, ASignalRunsAHigherThreadBeforeItReturns) {
        Sleeper<sync::Event> sleeper{.wake = sync::Event{sync::Event::Options::AutoUnsignal}};
        EXPECT_EQ(count_immediate_wakes(sleeper, [](sync::Event &event) { event.signal(); }),
                  ROUNDS, "the woken thread ran inside each signal");
    }

    KTEST(WakePreempt, APostRunsAHigherThreadBeforeItReturns) {
        Sleeper<sync::Semaphore> sleeper{};
        EXPECT_EQ(count_immediate_wakes(sleeper, [](sync::Semaphore &units) { units.post(); }),
                  ROUNDS, "the woken thread ran inside each post");
    }

    struct Crowd {
        static constexpr usize SIZE = 4;

        task::WaitQueue queue;
        /// How many still waited when the first woken thread ran; SIZE until one has.
        std::atomic<usize> left_behind{SIZE};

        static auto run(void *const arg) -> i32 {
            auto &self = *static_cast<Crowd *>(arg);
            auto _ = self.queue.park_thread(Thread::Current::get(), time::Deadline::infinite(),
                                            task::ThreadSignals::None, task::Interruptible::No);
            auto unset = SIZE;
            auto _ = self.left_behind.compare_exchange_strong(unset, self.size());
            return 0;
        }

        auto size() -> usize {
            Guard const guard{queue.get_lock(), IrqSave};
            return queue.size();
        }
    };

    KTEST(WakePreempt, NotifyAllWakesEveryWaiterBeforeAnyRuns) {
        auto const here = CpuMask::of(Cpu::id());
        Thread::Current::get()->set_cpu_affinity_hard(here);
        Crowd crowd;
        ktest::ThreadGroup threads{[&] { crowd.queue.notify_all(Status::Ok); }};
        for (usize i = 0; i < Crowd::SIZE; ++i) {
            auto *const thread = threads.spawn("wake/crowd", Crowd::run, &crowd, urgent());
            ASSERT_NONNULL(thread, "a waiter");
            thread->set_cpu_affinity_hard(here);
            auto _ = thread->resume();
        }
        ASSERT_TRUE(sleep_until_true([&] { return crowd.size() == Crowd::SIZE; }),
                    "all of them wait");

        crowd.queue.notify_all(Status::Ok);
        EXPECT_EQ(crowd.left_behind.load(std::memory_order_acquire), usize{0},
                  "a waiter ran before notify_all() returned, and found none still waiting");
    }

    /// Runs past its slice with interrupts off, so that its own CPU cannot notice.
    struct DeafRunner {
        static constexpr auto SLICE = Milliseconds(2);

        std::atomic<bool> is_past_its_slice{false};
        std::atomic<bool> stop{false};

        static auto run(void *const arg) -> i32 {
            auto &self = *static_cast<DeafRunner *>(arg);
            arch::AutoInterruptDisabler const no_interrupts;
            spin_for(5 * SLICE);
            self.is_past_its_slice.store(true, std::memory_order_release);
            auto const give_up = time::SteadyClock::now() + LOST_AFTER;
            while (!self.stop.load(std::memory_order_acquire) &&
                   time::SteadyClock::now() < give_up) {
                arch::spin_hint();
            }
            return 0;
        }
    };

    KTEST(WakePreempt, AChargeThatEndsASliceOnAnotherCpuAsksItToReschedule) {
        auto const here = Cpu::id();
        auto there = INVALID_CPU_NUM;
        Cpu::online_mask().for_each([&](CpuNum const cpu) {
            if (cpu != here) {
                there = cpu;
            }
        });
        if (there == INVALID_CPU_NUM) {
            KTEST_SKIP("needs a second CPU");
        }
        Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(here));

        DeafRunner runner;
        ktest::ThreadGroup threads{[&] { runner.stop.store(true, std::memory_order_release); }};
        auto *const thread =
            threads.spawn("wake/deaf", DeafRunner::run, &runner, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread, "a thread to charge");
        thread->set_cpu_affinity_hard(CpuMask::of(there));
        SchedulerTestAccess::set_slice(*thread, task::to_sched_duration(DeafRunner::SLICE));
        auto _ = thread->resume();
        ASSERT_TRUE(sleep_until_true(
                        [&] { return runner.is_past_its_slice.load(std::memory_order_acquire); }),
                    "the thread runs past its slice");

        u64 sends = 0;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            auto const before = IpiService::num_resched_sends(here);
            SchedulerTestAccess::charge_cpu(there);
            sends = IpiService::num_resched_sends(here) - before;
        }
        EXPECT_EQ(sends, u64{1}, "the CPU whose slice the charge ended is asked to reschedule");
    }

    struct Extended {
        bool ran_at_once = false;
        bool ran_later = false;
        Duration held_for{};
    };

    /// Wakes an urgent thread while preemption is held off for |extension|, and runs on for up to
    /// |patience|, or until it has run.
    auto wake_while_extended(Duration const extension, Duration const patience) -> Extended {
        Sleeper<sync::Semaphore> sleeper{};
        auto const here = CpuMask::of(Cpu::id());
        Thread::Current::get()->set_cpu_affinity_hard(here);
        ktest::ThreadGroup threads{[&] {
            sleeper.stop.store(true, std::memory_order_release);
            sleeper.wake.post();
        }};
        Extended seen;
        auto *const thread =
            threads.spawn("wake/extended", &Sleeper<sync::Semaphore>::run, &sleeper, urgent());
        if (thread == nullptr) {
            return seen;
        }
        thread->set_cpu_affinity_hard(here);
        auto _ = thread->resume();
        if (!sleep_until_true([&] { return is_parked(*thread); })) {
            return seen;
        }

        auto const has_run = [&] { return sleeper.wakes.load(std::memory_order_acquire) != 0; };
        auto &preemption = Thread::Current::preemption_state();
        auto _ = preemption.set_timeslice_extension(extension);
        auto const woken_at = time::SteadyClock::now();
        sleeper.wake.post();
        seen.ran_at_once = has_run();
        while (!has_run() && time::SteadyClock::now() < woken_at + patience) {
            arch::spin_hint();
        }
        seen.held_for = time::SteadyClock::now() - woken_at;
        preemption.cancel_timeslice_extension();
        seen.ran_later = has_run();
        return seen;
    }

    /// A request can stand with preemption on: a charge ended the slice under the run queue lock
    /// alone. The way back to user mode is then the last place on this CPU that looks.
    KTEST(WakePreempt, TheReturnToUserModeCarriesOutARequest) {
        arch::AutoInterruptDisabler const no_interrupts;
        task::RescheduleRequest::raise();
        Thread::Current::process_pending_work();
        EXPECT_FALSE(task::RescheduleRequest::is_raised(),
                     "a request that stood is answered before the return to user mode");
    }

    KTEST(WakePreempt, ATimesliceExtensionEndsByItself) {
        constexpr auto EXTENSION = Milliseconds(5);
        constexpr auto PATIENCE = Milliseconds(500);
        auto const seen = wake_while_extended(EXTENSION, PATIENCE);
        EXPECT_FALSE(seen.ran_at_once, "the extension holds the woken thread off");
        EXPECT_TRUE(seen.held_for >= EXTENSION, "for as long as it was given");
        EXPECT_TRUE(seen.held_for < PATIENCE, "and then the woken thread runs");
    }

    KTEST(WakePreempt, CancellingATimesliceExtensionTakesWhatItHeldOff) {
        auto const seen = wake_while_extended(Seconds(60), Milliseconds(20));
        EXPECT_FALSE(seen.ran_at_once, "the extension holds the woken thread off");
        EXPECT_TRUE(seen.held_for >= Milliseconds(20), "until it is cancelled");
        EXPECT_TRUE(seen.ran_later, "and the woken thread runs inside the cancel");
    }

    /// Waking an urgent thread while interrupts are off (without an explicit preemption scope)
    /// must not preempt until interrupts are back on.
    KTEST(WakePreempt, AWakeWithInterruptsOffDoesNotPreemptInsideTheSection) {
        Sleeper<sync::Semaphore> sleeper{};
        auto const here = CpuMask::of(Cpu::id());
        Thread::Current::get()->set_cpu_affinity_hard(here);
        ktest::ThreadGroup threads{[&] {
            sleeper.stop.store(true, std::memory_order_release);
            sleeper.wake.post();
        }};
        auto *const thread =
            threads.spawn("wake/irqoff", &Sleeper<sync::Semaphore>::run, &sleeper, urgent());
        ASSERT_NONNULL(thread);
        thread->set_cpu_affinity_hard(here);
        auto _ = thread->resume();
        ASSERT_TRUE(sleep_until_true([&] { return is_parked(*thread); }), "waiter parked");

        auto ran_inside = true;
        auto irqs_stayed_off = false;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            sleeper.wake.post();
            ran_inside = sleeper.wakes.load(std::memory_order_acquire) != 0;
            irqs_stayed_off = arch::irqs_disabled();
        }
        Thread::Current::reschedule();
        EXPECT_FALSE(ran_inside, "a wake with interrupts off must not switch away mid-section");
        EXPECT_TRUE(irqs_stayed_off, "interrupts stay disabled until the scope ends");
        EXPECT_TRUE(
            sleep_until_true([&] { return sleeper.wakes.load(std::memory_order_acquire) != 0; }),
            "the woken thread runs once interrupts are back on");
    }

    /// Calling Thread::Current::reschedule() while a timeslice extension is active arms its
    /// deadline so the extension expires and yields cleanly rather than stranding the request.
    KTEST(WakePreempt, ExplicitRescheduleArmsAnActiveTimesliceExtension) {
        Sleeper<sync::Semaphore> sleeper{};
        auto const here = CpuMask::of(Cpu::id());
        Thread::Current::get()->set_cpu_affinity_hard(here);
        ktest::ThreadGroup threads{[&] {
            sleeper.stop.store(true, std::memory_order_release);
            sleeper.wake.post();
        }};
        auto *const thread =
            threads.spawn("wake/ext-resched", &Sleeper<sync::Semaphore>::run, &sleeper, urgent());
        ASSERT_NONNULL(thread);
        thread->set_cpu_affinity_hard(here);
        auto _ = thread->resume();
        ASSERT_TRUE(sleep_until_true([&] { return is_parked(*thread); }), "waiter parked");

        auto &preemption = Thread::Current::preemption_state();
        constexpr auto EXTENSION = Milliseconds(5);
        constexpr auto PATIENCE = Milliseconds(500);
        auto _ = preemption.set_timeslice_extension(EXTENSION);
        auto const start = time::SteadyClock::now();
        {
            task::AutoPreemptDisabler const hold;
            sleeper.wake.post();
        }
        // Explicitly invoke reschedule() while the extension is still active.
        Thread::Current::reschedule();
        auto const ran_before_expiry = sleeper.wakes.load(std::memory_order_acquire) != 0;
        while (sleeper.wakes.load(std::memory_order_acquire) == 0 &&
               time::SteadyClock::now() < start + PATIENCE) {
            arch::spin_hint();
        }
        auto const ran_after_expiry = sleeper.wakes.load(std::memory_order_acquire) != 0;
        preemption.cancel_timeslice_extension();
        EXPECT_FALSE(ran_before_expiry, "extension still holds through explicit reschedule()");
        EXPECT_TRUE(ran_after_expiry, "extension expires after reschedule() armed its deadline");
    }
} // namespace
} // namespace ours
