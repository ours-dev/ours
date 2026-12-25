/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Keep.*: a reschedule that picks the running thread again leaves it where it is.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer_queue.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::Scheduler;
    using task::SchedulerTestAccess;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto WINDOW = Milliseconds(200);
    constexpr usize RESCHEDULES = 20000;

    // Static, so that a thread a failed join() left behind has nothing freed to write to.
    std::atomic<bool> STOP{false};

    auto spin(void *) -> i32 {
        while (!STOP.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    KTEST(Scheduler, CurrentAndOfAgreeWhenPinned) {
        task::AutoPreemptDisabler const no_preemption;
        auto const here = Cpu::id();
        EXPECT_TRUE(&Scheduler::current() == &Scheduler::of(here),
                    "current() is this CPU's scheduler");
    }

    KTEST(Keep, ARescheduleThatPicksTheRunningThreadLeavesItThere) {
        auto *const self = Thread::Current::get();
        auto const here = Cpu::id();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        auto const kept_before = SchedulerTestAccess::num_kept(here);
        auto const start = time::SteadyClock::now();
        for (usize i = 0; i < RESCHEDULES; ++i) {
            Thread::Current::reschedule();
        }
        auto const took = Nanoseconds(time::SteadyClock::now() - start).count();
        auto const kept = SchedulerTestAccess::num_kept(here) - kept_before;
        self->set_cpu_affinity_hard(cpu_all_mask());

        log::info("keep: {} reschedules, {} kept the running thread, {} ns each", RESCHEDULES, kept,
                  took / static_cast<i64>(RESCHEDULES));
        // Not all of them: another thread of this CPU may wake and be given its turn.
        EXPECT_GE(kept, RESCHEDULES / 2, "a lone thread is picked again and stays");
    }

    KTEST(Keep, ALoneThreadIsInterruptedOnceASlice) {
        auto target = INVALID_CPU_NUM;
        Scheduler::peek_active_mask().for_each([&target](CpuNum const cpu) { target = cpu; });
        if (target == Cpu::id()) {
            KTEST_SKIP("one active CPU, none to give a thread to itself");
        }

        STOP.store(false, std::memory_order_relaxed);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(Cpu::id()));
        auto *const thread = Thread::spawn("keep/alone", spin, nullptr, task::DEFAULT_PRIORITY);
        u64 passed = 0;
        bool joined = false;
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(target));
            auto _ = thread->resume();
            // It runs alone for several slices, and then a change of its priority takes it off its
            // queue and places it again, which charges it for all of them.
            auto _ = Thread::Current::sleep_for(WINDOW, task::Interruptible::No);
            thread->override_base_profile(task::BaseProfile(task::DEFAULT_PRIORITY + 1));
            auto const before = time::TimerQueue::num_preemption_deadlines_passed(target);
            auto _ = Thread::Current::sleep_for(WINDOW, task::Interruptible::No);
            passed = time::TimerQueue::num_preemption_deadlines_passed(target) - before;
            STOP.store(true, std::memory_order_release);
            joined =
                thread->join(nullptr, time::Deadline::at(time::SteadyClock::now() + LOST_AFTER)) ==
                Status::Ok;
        }
        self->set_cpu_affinity_hard(cpu_all_mask());
        ASSERT_TRUE(thread != nullptr, "a thread to leave alone");

        auto const slices = static_cast<u64>(Nanoseconds(WINDOW).count() /
                                             Nanoseconds(task::scheduling_period().raw()).count());
        log::info("keep: {} deadlines in {} slices", passed, slices);
        EXPECT_TRUE(passed <= 4 * slices, "no more than a few for each slice");
        EXPECT_TRUE(joined, "and it finishes");
    }
} // namespace
} // namespace ours
