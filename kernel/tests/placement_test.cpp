/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Placement.*: what SchedulerState::placement() answers for a thread that has not started, waits in
// a queue, runs, sleeps, and has moved to another CPU.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::Placement;
    using task::Scheduler;
    using task::Thread;

    static_assert(
        [] {
            task::RunQueueState membership;
            auto const initial = membership.is_active();
            membership.on_enqueue();
            auto const enqueued = membership.is_active();
            membership.on_dequeue();
            auto const removed = membership.is_active();
            membership.on_enqueue();
            return !initial && enqueued && !removed && membership.is_active();
        }(),
        "a thread competes from enqueue to dequeue and competes again after restore");

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto NAP = Milliseconds(200);

    // Static, so that a thread a failed join() left behind has nothing freed to
    // write to.
    std::atomic<bool> STARTED{false};
    std::atomic<bool> STOP{false};

    auto placement_of(Thread *const thread) -> Placement::Value {
        return task::SchedulerTestAccess::placement(*thread);
    }

    auto is_at(Thread *const thread, Placement::State const state, CpuNum const cpu) -> bool {
        auto const at = placement_of(thread);
        return at.state == state && at.cpu == cpu;
    }

    template <typename Predicate>
    auto poll(Predicate const predicate) -> bool {
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!predicate()) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    auto spin(void *) -> i32 {
        STARTED.store(true, std::memory_order_release);
        while (!STOP.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    auto nap(void *) -> i32 {
        STARTED.store(true, std::memory_order_release);
        auto _ = Thread::Current::sleep_for(NAP, task::Interruptible::No);
        return 0;
    }

    auto two_active_cpus(CpuNum &first, CpuNum &second) -> bool {
        first = INVALID_CPU_NUM;
        second = INVALID_CPU_NUM;
        Scheduler::peek_active_mask().for_each([&first, &second](CpuNum const cpu) {
            if (first == INVALID_CPU_NUM) {
                first = cpu;
            } else if (second == INVALID_CPU_NUM) {
                second = cpu;
            }
        });
        return second != INVALID_CPU_NUM;
    }

    auto spawn_on(CpuNum const cpu, char const *const name, Thread::StartRoutine const routine)
        -> Thread * {
        STARTED.store(false, std::memory_order_relaxed);
        STOP.store(false, std::memory_order_relaxed);
        auto *const thread = Thread::spawn(name, routine, nullptr, task::DEFAULT_PRIORITY);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        }
        return thread;
    }

    auto finish(Thread *const thread) -> bool {
        STOP.store(true, std::memory_order_release);
        return thread->join(nullptr, time::Deadline::at(time::SteadyClock::now() + LOST_AFTER)) ==
               Status::Ok;
    }

    KTEST(Placement, FollowsAThreadIntoAQueueAndOntoItsCpu) {
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(Cpu::id()));
        auto const here = Cpu::id();
        EXPECT_TRUE(is_at(self, Placement::State::Running, here), "the caller runs here");

        bool was_off_queue = false;
        bool was_queued = false;
        Thread *thread = nullptr;
        {
            // Holding preemption off keeps the thread waiting in this CPU's queue.
            task::AutoPreemptDisabler const no_preemption;
            thread = spawn_on(here, "placement/queued", spin);
            if (thread != nullptr) {
                was_off_queue = placement_of(thread).state == Placement::State::OffQueue;
                auto _ = thread->resume();
                was_queued = is_at(thread, Placement::State::Queued, here);
            }
        }
        self->set_cpu_affinity_hard(cpu_all_mask());
        ASSERT_TRUE(thread != nullptr, "a thread to place");
        EXPECT_TRUE(was_off_queue, "in no queue before it starts");
        EXPECT_TRUE(was_queued, "queued here once resumed");
        EXPECT_TRUE(finish(thread), "and finishes");
    }

    KTEST(Placement, FollowsAThreadToAnotherCpu) {
        CpuNum first;
        CpuNum second;
        if (!two_active_cpus(first, second)) {
            KTEST_SKIP("one active CPU, nowhere to move a thread");
        }
        // Off |second|, so that the spinner has it to itself and is seen running.
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(first));
        auto *const thread = spawn_on(second, "placement/moved", spin);
        bool ran = false;
        bool moved = false;
        if (thread != nullptr) {
            auto _ = thread->resume();
            ran = poll([=] { return is_at(thread, Placement::State::Running, second); });
            thread->set_cpu_affinity_hard(CpuMask::of(first));
            // It shares |first| with the caller, so it may be seen waiting there.
            moved = poll([=] {
                return is_at(thread, Placement::State::Queued, first) ||
                       is_at(thread, Placement::State::Running, first);
            });
        }
        self->set_cpu_affinity_hard(cpu_all_mask());
        ASSERT_TRUE(thread != nullptr, "a thread to place");
        EXPECT_TRUE(ran, "running where it was pinned");
        EXPECT_TRUE(moved, "queued or running where it was moved to");
        EXPECT_TRUE(finish(thread), "and finishes");
    }

    KTEST(Placement, ASleeperIsOffEveryQueue) {
        auto *const thread = spawn_on(Cpu::id(), "placement/sleeper", nap);
        ASSERT_TRUE(thread != nullptr, "a thread to place");
        auto _ = thread->resume();

        EXPECT_TRUE(poll([=] {
                        return STARTED.load(std::memory_order_acquire) &&
                               placement_of(thread).state == Placement::State::OffQueue;
                    }),
                    "off every queue while it sleeps");
        EXPECT_TRUE(finish(thread), "and finishes");
    }
} // namespace
} // namespace ours
