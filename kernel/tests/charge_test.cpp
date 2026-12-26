/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Charge.*: the time a thread runs is charged to it, whatever the run queue was told meanwhile.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::SchedulerTestAccess;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto SLICE = Milliseconds(10);
    /// Past the slice, so that a reschedule is owed by the time the other thread is woken.
    constexpr auto BEFORE_THE_WAKE = 3 * SLICE;
    /// Short: anything else that reads this CPU's clock meanwhile would hide a skipped reading.
    constexpr auto AFTER_THE_WAKE = Milliseconds(5);

    // Static, so that a thread a failed join() left behind has nothing freed to write to.
    std::atomic<i64> CHARGED_NS{0};
    std::atomic<Thread *> TO_WAKE{nullptr};

    auto spin_for(Duration const duration) -> void {
        auto const until = time::SteadyClock::now() + duration;
        while (time::SteadyClock::now() < until) {
            arch::spin_hint();
        }
    }

    auto do_nothing(void *) -> i32 {
        return 0;
    }

    KTEST(Charge, SwitchesCountAgainstTheThreadThatLeavesTheCpu) {
        auto *const next =
            Thread::spawn("charge/next", do_nothing, nullptr, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(next, "a thread to yield to");
        bool counted_yield = false;
        {
            // Keep the target queued here until the directed yield picks it.
            task::AutoPreemptDisabler const no_preemption;
            next->set_cpu_affinity_hard(CpuMask::of(Cpu::id()));
            auto _ = next->resume();
            auto const before = SchedulerTestAccess::current_switches();
            auto const status = Thread::Current::yield_to(next);
            auto const after = SchedulerTestAccess::current_switches();
            counted_yield = status == Status::Ok && after.blocking == before.blocking &&
                            after.nonblocking == before.nonblocking + 1;
        }
        auto const deadline = time::Deadline::at(time::SteadyClock::now() + LOST_AFTER);
        EXPECT_TRUE(next->join(nullptr, deadline) == Status::Ok, "the target finishes");
        EXPECT_TRUE(counted_yield, "yielding keeps the caller runnable and counts one switch");

        auto const before = SchedulerTestAccess::current_switches();
        auto const status = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        auto const after = SchedulerTestAccess::current_switches();
        EXPECT_EQ(status, Status::Ok, "the caller wakes");
        EXPECT_EQ(after.blocking, before.blocking + 1, "sleeping counts one blocking switch");
    }

    /// Wakes TO_WAKE with preemption off and a reschedule owed, runs on, and records what it was
    /// charged from before the wake until it was switched back in.
    auto wake_and_run_on(void *) -> i32 {
        auto &self = *Thread::Current::get();
        auto const before = SchedulerTestAccess::exec_runtime(self);
        {
            task::AutoPreemptDisabler const no_preemption;
            spin_for(BEFORE_THE_WAKE);
            auto _ = TO_WAKE.load(std::memory_order_acquire)->resume();
            spin_for(AFTER_THE_WAKE);
        }
        auto const charged = SchedulerTestAccess::exec_runtime(self) - before;
        CHARGED_NS.store(charged.raw(), std::memory_order_release);
        return 0;
    }

    KTEST(Charge, TimeRunWithAReschedulePendingIsChargedToTheRunner) {
        auto const cpu = CpuMask::of(Cpu::id());
        auto *const waker =
            Thread::spawn("charge/waker", wake_and_run_on, nullptr, task::DEFAULT_PRIORITY);
        auto *const woken =
            Thread::spawn("charge/woken", do_nothing, nullptr, task::DEFAULT_PRIORITY);
        ASSERT_TRUE(waker != nullptr && woken != nullptr, "two threads on one CPU");
        waker->set_cpu_affinity_hard(cpu);
        woken->set_cpu_affinity_hard(cpu);
        SchedulerTestAccess::set_slice(*waker, task::to_sched_duration(SLICE));
        TO_WAKE.store(woken, std::memory_order_release);
        CHARGED_NS.store(0, std::memory_order_relaxed);

        auto _ = waker->resume();
        auto const deadline = time::Deadline::at(time::SteadyClock::now() + LOST_AFTER);
        EXPECT_TRUE(waker->join(nullptr, deadline) == Status::Ok, "the waker finishes");
        EXPECT_TRUE(woken->join(nullptr, deadline) == Status::Ok, "and the woken thread");

        auto const charged = task::SchedDuration{CHARGED_NS.load(std::memory_order_acquire)};
        EXPECT_TRUE(charged >= task::to_sched_duration(BEFORE_THE_WAKE + AFTER_THE_WAKE),
                    "the time it ran after the wake is charged to it");
    }

    KTEST(Charge, IdleThreadStaysOutOfFairAccounting) {
        auto const here = Cpu::id();
        auto &local_idle = task::IdlePowerThread::Current::get(here).thread();
        EXPECT_EQ(SchedulerTestAccess::vruntime(local_idle), task::SchedDuration{0},
                  "local idle thread accrues no Fair virtual runtime");
        EXPECT_EQ(SchedulerTestAccess::virtual_deadline(local_idle), task::SchedTime{0},
                  "local idle thread receives no Fair virtual deadline");

        Cpu::online_mask().for_each([here](CpuNum const cpu) {
            if (cpu == here) {
                return;
            }
            auto &idle = task::IdlePowerThread::Current::get(cpu).thread();
            auto const before = SchedulerTestAccess::exec_runtime(idle);
            spin_for(Milliseconds(1));
            SchedulerTestAccess::charge_cpu(cpu);
            auto const after = SchedulerTestAccess::exec_runtime(idle);

            EXPECT_TRUE(after > before, "idle CPU still accrues real execution runtime");
            EXPECT_EQ(SchedulerTestAccess::vruntime(idle), task::SchedDuration{0},
                      "remote charge of an idle CPU accrues no Fair virtual runtime");
            EXPECT_FALSE(idle.preemption_state().has_pending(cpu),
                         "charging an idle CPU does not mark its idle thread preempt-pending");
        });
    }

    struct RemotePreemptProbe {
        std::atomic<bool> running{false};
        std::atomic<bool> marked{false};
        std::atomic<bool> visible{false};
    };

    auto remote_preempt_worker(void *const arg) -> i32 {
        auto &probe = *static_cast<RemotePreemptProbe *>(arg);
        auto &self = *Thread::Current::get();
        {
            task::AutoPreemptDisabler const no_preemption;
            probe.running.store(true, std::memory_order_release);
            auto const until = time::SteadyClock::now() + LOST_AFTER;
            while (!probe.marked.load(std::memory_order_acquire) &&
                   time::SteadyClock::now() < until) {
                arch::spin_hint();
            }
            probe.visible.store(self.preemption_state().has_preempt_request(),
                                std::memory_order_release);
        }
        return 0;
    }

    KTEST(Charge, RemotePreemptMarkIsVisibleToRunningThread) {
        auto const here = Cpu::id();
        auto target = INVALID_CPU_NUM;
        Cpu::online_mask().for_each([here, &target](CpuNum const cpu) {
            if (cpu != here && target == INVALID_CPU_NUM) {
                target = cpu;
            }
        });
        if (target == INVALID_CPU_NUM) {
            KTEST_SKIP("needs a second online CPU");
        }

        RemotePreemptProbe probe{};
        auto *const worker = Thread::spawn("charge/remote-preempt", remote_preempt_worker, &probe,
                                           task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(worker, "spawn remote worker");
        worker->set_cpu_affinity_hard(CpuMask::of(target));
        auto _ = worker->resume();

        auto const wait_until = time::SteadyClock::now() + LOST_AFTER;
        while (!probe.running.load(std::memory_order_acquire) &&
               time::SteadyClock::now() < wait_until) {
            arch::spin_hint();
        }
        ASSERT_TRUE(probe.running.load(std::memory_order_acquire), "worker is running on target");

        SchedulerTestAccess::mark_preempt_pending(target);
        probe.marked.store(true, std::memory_order_release);

        auto const deadline = time::Deadline::at(time::SteadyClock::now() + LOST_AFTER);
        EXPECT_EQ(worker->join(nullptr, deadline), Status::Ok, "worker finishes");
        EXPECT_TRUE(probe.visible.load(std::memory_order_acquire),
                    "remote mark_preempt_pending makes has_preempt_request() true on target CPU");
    }
} // namespace
} // namespace ours
