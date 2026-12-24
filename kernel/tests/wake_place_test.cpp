/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// WakePlace.*: where a woken thread is queued when the CPU chosen for it has
// stopped taking threads by the time its run queue lock is held, as a CPU
// going offline does between the choice and the insert
// (Scheduler::Current::deactivate()).
//
// The window is a few instructions wide, so it is not raced for: the test
// clears its own CPU's Active bit and wakes a thread with
// UnparkOptions::ThisCpu, which fixes the choice on that CPU. Only the check
// made under the run queue lock can then keep the thread off it.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>
#include <utility>

#include <arch/auto_interrupt_disabler.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::Scheduler;
    using task::Thread;
    using task::UnparkOptions;

    constexpr auto LOST_AFTER = Seconds(5);

    /// Where the woken thread ran. Static, so that a thread a failed join()
    /// left behind has nothing freed to write to.
    std::atomic<CpuNum> RAN_ON{INVALID_CPU_NUM};

    auto record_cpu(void *) -> i32 {
        RAN_ON.store(Cpu::id(), std::memory_order_relaxed);
        return 0;
    }

    struct Woken {
        CpuNum here;
        CpuNum queued_on;
    };

    /// Wakes |thread|, which has not run yet, onto the calling CPU while that
    /// CPU is not Active. |pin| makes it the only CPU the thread may run on.
    auto wake_while_inactive(Thread &thread, bool const pin) -> Woken {
        // Preemption is let go last, with the CPU Active again, so a reschedule
        // the wake asks for is not taken inside the window.
        task::AutoPreemptDisabler const no_preemption;
        arch::AutoInterruptDisabler const no_interrupts;
        auto const here = Cpu::id();
        if (pin) {
            thread.set_cpu_affinity_hard(CpuMask::of(here));
        }

        Scheduler::Current::set_active(false);
        CpuNum queued_on = INVALID_CPU_NUM;
        {
            Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> const guard{
                thread.get_pi_lock()};
            queued_on = Scheduler::unpark_thread(&thread, UnparkOptions::ThisCpu);
        }
        Scheduler::Current::set_active(true);
        return {.here = here, .queued_on = queued_on};
    }

    auto spawn_unstarted(char const *const name) -> Thread * {
        RAN_ON.store(INVALID_CPU_NUM, std::memory_order_relaxed);
        return Thread::spawn(name, record_cpu, nullptr, task::DEFAULT_PRIORITY);
    }

    auto join(Thread *const thread) -> bool {
        auto const deadline = time::Deadline::at(time::SteadyClock::now() + LOST_AFTER);
        return thread->join(nullptr, deadline) == Status::Ok;
    }

    KTEST(WakePlace, AWakeLeavesACpuThatStoppedTakingThreads) {
        if (Scheduler::peek_active_mask().count() < 2) {
            KTEST_SKIP("one active CPU, nowhere else to queue the thread");
        }
        auto *const thread = spawn_unstarted("wake_place/moves");
        ASSERT_TRUE(thread != nullptr, "a thread to wake");

        auto const woken = wake_while_inactive(*thread, false);
        EXPECT_TRUE(woken.queued_on != woken.here,
                    "it is queued on a CPU that still takes threads");
        EXPECT_TRUE(join(thread), "and it runs");
    }

    KTEST(WakePlace, AThreadWithNowhereElseWaitsOnItsCpu) {
        auto *const thread = spawn_unstarted("wake_place/pinned");
        ASSERT_TRUE(thread != nullptr, "a thread to wake");

        auto const woken = wake_while_inactive(*thread, true);
        EXPECT_TRUE(woken.queued_on == woken.here,
                    "no other CPU may run it, so it waits for this one");
        EXPECT_TRUE(join(thread) && RAN_ON.load(std::memory_order_relaxed) == woken.here,
                    "and it runs there");
    }

    KTEST(WakePlace, BatchChecksAffinityForEachThread) {
        if (Scheduler::peek_active_mask().count() < 2) {
            KTEST_SKIP("one active CPU, nowhere else to queue the second thread");
        }
        auto *const pinned = spawn_unstarted("wake_place/pinned_batch");
        ASSERT_TRUE(pinned != nullptr, "a thread that must stay");
        auto *const movable = spawn_unstarted("wake_place/movable_batch");
        if (movable == nullptr) {
            auto _ = pinned->resume();
            EXPECT_TRUE(join(pinned), "release the first thread");
        }
        ASSERT_TRUE(movable != nullptr, "a thread that can move");

        Thread::UnparkList batch;
        batch.push_back(*pinned);
        batch.push_back(*movable);
        bool stayed = false;
        bool moved = false;
        {
            task::AutoPreemptDisabler const no_preemption;
            arch::AutoInterruptDisabler const no_interrupts;
            auto const here = Cpu::id();
            pinned->set_cpu_affinity_hard(CpuMask::of(here));
            Scheduler::Current::set_active(false);
            Scheduler::unpark_thread(std::move(batch), UnparkOptions::ThisCpu);
            // Read before the local CPU can take work again. Even a thread that
            // already finished retains its last CPU in its placement.
            stayed = pinned->curr_cpu() == here;
            moved = movable->curr_cpu() != here;
            Scheduler::Current::set_active(true);
        }
        EXPECT_TRUE(stayed, "the pinned thread waits here");
        EXPECT_TRUE(moved, "the next thread is queued elsewhere");
        EXPECT_TRUE(join(pinned), "the pinned thread finishes");
        EXPECT_TRUE(join(movable), "the movable thread finishes");
    }
} // namespace
} // namespace ours
