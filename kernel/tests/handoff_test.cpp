/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Handoff.*: a context switch waits for no thread's PI lock (Scheduler::switch_context()). What
// keeps a thread's stack from two CPUs is its on_cpu flag.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::Scheduler;
    using task::SchedulerTestAccess;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    /// How long the locks are held waiting for a switch: many slices.
    constexpr auto HELD_AT_MOST = Milliseconds(500);
    constexpr usize SPINNERS = 2;

    // Static, so that a thread a failed join() left behind has nothing freed to read.
    std::atomic<bool> STOP{false};
    std::atomic<usize> STARTED{0};

    auto spin(void *) -> i32 {
        STARTED.fetch_add(1, std::memory_order_acq_rel);
        while (!STOP.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    KTEST(Handoff, ACpuSwitchesWhileItsThreadsPiLocksAreHeld) {
        auto here = INVALID_CPU_NUM;
        auto there = INVALID_CPU_NUM;
        Scheduler::peek_active_mask().for_each([&here, &there](CpuNum const cpu) {
            if (here == INVALID_CPU_NUM) {
                here = cpu;
            } else if (there == INVALID_CPU_NUM) {
                there = cpu;
            }
        });
        if (there == INVALID_CPU_NUM) {
            KTEST_SKIP("one active CPU, nobody to hold the locks from");
        }
        Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(here));
        STOP.store(false, std::memory_order_relaxed);
        STARTED.store(0, std::memory_order_relaxed);

        Thread *spinner[SPINNERS]{};
        for (auto &thread: spinner) {
            thread = Thread::spawn("handoff/spinner", spin, nullptr, task::DEFAULT_PRIORITY);
            ASSERT_TRUE(thread != nullptr, "a spinner");
            thread->set_cpu_affinity_hard(CpuMask::of(there));
            auto _ = thread->resume();
        }
        auto const started_by = time::SteadyClock::now() + LOST_AFTER;
        while (STARTED.load(std::memory_order_acquire) < SPINNERS &&
               time::SteadyClock::now() < started_by) {
            auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }

        usize switches = 0;
        {
            // Taken as a chain walk takes them, past lockdep, which knows no order between two
            // PI locks. Nobody else takes both.
            arch::AutoInterruptDisabler const no_interrupts;
            kconcurrent::ChainLockTransaction transaction;
            spinner[0]->get_pi_lock().lock().acquire_first_in_chain();
            // Nobody else holds either, so the second is there to be had.
            ASSERT(spinner[1]->get_pi_lock().lock().acquire_or_backoff(), "a spinner's lock");
            auto const before = SchedulerTestAccess::snapshot(there).switches;
            auto const give_up = time::SteadyClock::now() + HELD_AT_MOST;
            while (switches < 2 && time::SteadyClock::now() < give_up) {
                SchedulerTestAccess::reschedule(there);
                switches = SchedulerTestAccess::snapshot(there).switches - before;
                arch::spin_hint();
            }
            spinner[1]->get_pi_lock().lock().release();
            spinner[0]->get_pi_lock().lock().release();
        }
        // Twice, so that each spinner has been switched out with its lock held.
        EXPECT_TRUE(switches >= 2, "the CPU switches from one to the other and back");

        STOP.store(true, std::memory_order_release);
        for (auto *const thread: spinner) {
            auto const deadline = time::Deadline::at(time::SteadyClock::now() + LOST_AFTER);
            EXPECT_TRUE(thread->join(nullptr, deadline) == Status::Ok, "a spinner finishes");
        }
        Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
    }
} // namespace
} // namespace ours
