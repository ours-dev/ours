/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// ISchedule.*: verifies per-discipline ISchedule queue autonomy (Fair-owned yield_to nomination
// preserved across PI Save/Restore and cleared on migration, plus unified next_event horizons on
// active and idle CPUs).
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::ISchedule;
    using task::Scheduler;
    using task::SchedulerTestAccess;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);

    std::atomic<u32> TURN_SEQ{0};
    std::atomic<u32> FIRST_TURN{0};
    std::atomic<u32> NAMED_TURN{0};
    std::atomic<bool> STOP_SPINNER{false};
    std::atomic<bool> SPINNER_RUNNING{false};

    auto record_first(void *) -> i32 {
        FIRST_TURN.store(TURN_SEQ.fetch_add(1, std::memory_order_relaxed) + 1,
                         std::memory_order_release);
        return 0;
    }

    auto record_named(void *) -> i32 {
        NAMED_TURN.store(TURN_SEQ.fetch_add(1, std::memory_order_relaxed) + 1,
                         std::memory_order_release);
        return 0;
    }

    auto spin_worker(void *) -> i32 {
        SPINNER_RUNNING.store(true, std::memory_order_release);
        while (!STOP_SPINNER.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    KTEST(ISchedule, NominationSurvivesProfileChangeAndClearsOnDetach) {
        auto const here = Cpu::id();
        auto other = INVALID_CPU_NUM;
        Scheduler::peek_active_mask().for_each([here, &other](CpuNum const cpu) {
            if (cpu != here && other == INVALID_CPU_NUM) {
                other = cpu;
            }
        });
        if (other == INVALID_CPU_NUM) {
            KTEST_SKIP("needs two active CPUs to test migration clearing nomination");
        }

        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        TURN_SEQ.store(0, std::memory_order_relaxed);
        FIRST_TURN.store(0, std::memory_order_relaxed);
        NAMED_TURN.store(0, std::memory_order_relaxed);

        auto *const first =
            Thread::spawn("isched/first", record_first, nullptr, task::DEFAULT_PRIORITY);
        auto *const named =
            Thread::spawn("isched/named", record_named, nullptr, task::DEFAULT_PRIORITY);
        ASSERT_TRUE(first != nullptr && named != nullptr, "spawned test threads");

        first->set_cpu_affinity_hard(CpuMask::of(here));
        named->set_cpu_affinity_hard(CpuMask::of(here));
        {
            task::AutoPreemptDisabler const no_preemption;
            auto _ = first->resume();
            _ = named->resume();

            // Nominate |named| inside FairScheduler while preemption is held off, then trigger a
            // profile_changed Save/Restore on |named| before the reschedule executes.
            ASSERT_TRUE(SchedulerTestAccess::nominate_fair(here, *self, *named),
                        "FairScheduler accepts queued Normal nominee");
            EXPECT_TRUE(SchedulerTestAccess::fair_nominee(here) == named,
                        "nominee is stored inside FairScheduler");
            named->override_base_profile(task::BaseProfile(task::DEFAULT_PRIORITY + 1));
            EXPECT_TRUE(SchedulerTestAccess::fair_nominee(here) == named,
                        "Save/Restore + profile_changed preserves FairScheduler nomination");
        }

        auto const join_deadline = time::Deadline::at(time::SteadyClock::now() + LOST_AFTER);
        EXPECT_EQ(first->join(nullptr, join_deadline), Status::Ok, "first finishes");
        EXPECT_EQ(named->join(nullptr, join_deadline), Status::Ok, "named finishes");
        EXPECT_EQ(NAMED_TURN.load(std::memory_order_acquire), 1u,
                  "nominated thread still wins the upcoming pick after reweight");
        EXPECT_EQ(FIRST_TURN.load(std::memory_order_acquire), 2u, "other waiter runs second");

        // Now nominate a waiting thread and move it off |here| via affinity exclusion before any
        // local pick runs: detach_thread -> dequeue_thread(None) must clear FairScheduler's
        // m_nominated slot.
        auto *const migrant =
            Thread::spawn("isched/migrant", record_named, nullptr, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(migrant, "spawned migrant");
        migrant->set_cpu_affinity_hard(CpuMask::of(here));
        {
            task::AutoPreemptDisabler const no_preemption;
            auto _ = migrant->resume();
            ASSERT_TRUE(SchedulerTestAccess::nominate_fair(here, *self, *migrant),
                        "FairScheduler records migrant nominee");
            migrant->set_cpu_affinity_hard(CpuMask::of(other));
            EXPECT_TRUE(SchedulerTestAccess::fair_nominee(here) == nullptr,
                        "detaching nominated thread clears FairScheduler nomination");
        }
        EXPECT_EQ(migrant->join(nullptr, join_deadline), Status::Ok, "migrant finishes on peer");
        self->set_cpu_affinity_hard(cpu_all_mask());
    }

    KTEST(ISchedule, NextEventIsNoneWhenIdleAndMatchesSliceWhenRunning) {
        auto const here = Cpu::id();
        auto remote = INVALID_CPU_NUM;
        Scheduler::peek_active_mask().for_each([here, &remote](CpuNum const cpu) {
            if (cpu != here && remote == INVALID_CPU_NUM) {
                remote = cpu;
            }
        });
        if (remote == INVALID_CPU_NUM) {
            KTEST_SKIP("needs an idle remote CPU");
        }

        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));
        auto _ = Thread::Current::sleep_for(Milliseconds(5), task::Interruptible::No);

        if (Scheduler::of(remote).num_runnable() == 0) {
            auto const idle_event = SchedulerTestAccess::fair_next_event(remote);
            EXPECT_TRUE(idle_event.is_none(),
                        "FairScheduler reports no next_event when no Normal thread runs");
        }

        STOP_SPINNER.store(false, std::memory_order_relaxed);
        SPINNER_RUNNING.store(false, std::memory_order_relaxed);
        auto *const worker =
            Thread::spawn("isched/slice", spin_worker, nullptr, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(worker, "spawned worker");
        SchedulerTestAccess::set_slice(*worker, SchedulerTestAccess::LONG_SLICE);
        worker->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = worker->resume();

        auto const wait_until = time::SteadyClock::now() + LOST_AFTER;
        while (!SPINNER_RUNNING.load(std::memory_order_acquire) &&
               time::SteadyClock::now() < wait_until) {
            arch::spin_hint();
        }
        ASSERT_TRUE(SPINNER_RUNNING.load(std::memory_order_acquire), "worker runs on remote CPU");

        auto const active_horizon = SchedulerTestAccess::fair_next_event_delta(remote);
        STOP_SPINNER.store(true, std::memory_order_release);
        EXPECT_EQ(worker->join(nullptr, time::Deadline::at(time::SteadyClock::now() + LOST_AFTER)),
                  Status::Ok, "worker joins");
        self->set_cpu_affinity_hard(cpu_all_mask());

        ASSERT_TRUE(active_horizon.is_some(), "running Fair thread reports a next_event deadline");
        EXPECT_TRUE(*active_horizon > task::SchedDuration{0} &&
                        *active_horizon <= SchedulerTestAccess::LONG_SLICE,
                    "next_event lies within the thread's configured request slice");
    }
} // namespace
} // namespace ours
