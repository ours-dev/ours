/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Affinity.*: a thread whose hard affinity is narrowed to another CPU leaves
// the one it is on, whether it waits in that CPU's queue, runs there, or is
// the caller itself (Scheduler::set_cpu_affinity()).
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::Scheduler;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// How long a moved spinner is watched for a return to the CPU it left.
    constexpr auto WATCH_FOR = Milliseconds(50);

    // Static, so that a thread a failed join() left behind has nothing freed to
    // write to.
    std::atomic<CpuNum> RAN_ON{INVALID_CPU_NUM};
    std::atomic<CpuNum> NEW_CPU{INVALID_CPU_NUM};
    std::atomic<bool> CAME_BACK{false};
    std::atomic<bool> STOP{false};

    /// Whether |thread| waits in |cpu|'s queue.
    auto is_queued_on(CpuNum const cpu, Thread const *const thread) -> bool {
        auto const shot = task::SchedulerTestAccess::snapshot(cpu);
        for (usize i = 0; i < shot.num_queued; ++i) {
            if (shot.queued[i] == thread) {
                return true;
            }
        }
        return false;
    }

    auto deadline_after(Duration const delta) -> time::Deadline {
        return time::Deadline::at(time::SteadyClock::now() + delta);
    }

    auto sleep(Duration const duration) -> void {
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
    }

    auto join(Thread *const thread) -> bool {
        return thread->join(nullptr, deadline_after(LOST_AFTER)) == Status::Ok;
    }

    auto record_cpu(void *) -> i32 {
        RAN_ON.store(Cpu::id(), std::memory_order_relaxed);
        return 0;
    }

    /// Records where it is, and whether it was seen off NEW_CPU after it had
    /// been seen on it. The CPU is read with interrupts off, so that the two
    /// loads and the store are of one moment on one CPU.
    auto spin_and_record(void *) -> i32 {
        bool arrived = false;
        while (!STOP.load(std::memory_order_acquire)) {
            {
                arch::AutoInterruptDisabler const no_interrupts;
                auto const here = Cpu::id();
                if (here == NEW_CPU.load(std::memory_order_acquire)) {
                    arrived = true;
                } else if (arrived) {
                    CAME_BACK.store(true, std::memory_order_relaxed);
                }
                RAN_ON.store(here, std::memory_order_release);
            }
            arch::spin_hint();
        }
        return 0;
    }

    auto move_itself(void *const arg) -> i32 {
        auto const destination = static_cast<CpuNum>(reinterpret_cast<usize>(arg));
        Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(destination));
        RAN_ON.store(Cpu::id(), std::memory_order_relaxed);
        return 0;
    }

    struct TwoCpus {
        CpuNum first = INVALID_CPU_NUM;
        CpuNum second = INVALID_CPU_NUM;
    };

    auto two_active_cpus() -> TwoCpus {
        TwoCpus cpus;
        Scheduler::peek_active_mask().for_each([&cpus](CpuNum const cpu) {
            if (cpus.first == INVALID_CPU_NUM) {
                cpus.first = cpu;
            } else if (cpus.second == INVALID_CPU_NUM) {
                cpus.second = cpu;
            }
        });
        return cpus;
    }

    auto spawn_on(CpuNum const cpu, char const *const name, Thread::StartRoutine const routine,
                  void *const arg) -> Thread * {
        RAN_ON.store(INVALID_CPU_NUM, std::memory_order_relaxed);
        auto *const thread = Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        }
        return thread;
    }

    KTEST(Affinity, AQueuedThreadLeavesItsCpu) {
        auto const cpus = two_active_cpus();
        if (cpus.second == INVALID_CPU_NUM) {
            KTEST_SKIP("one active CPU, nowhere to move a thread");
        }
        Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(cpus.first));
        sleep(POLL_INTERVAL);

        bool was_queued = false;
        bool still_queued = false;
        bool ran_elsewhere = false;
        Thread *thread = nullptr;
        {
            // Holding preemption off keeps the thread waiting in this CPU's queue: it can run
            // only if it is moved.
            task::AutoPreemptDisabler const no_preemption;
            thread = spawn_on(cpus.first, "affinity/queued", record_cpu, nullptr);
            if (thread != nullptr) {
                auto _ = thread->resume();
                was_queued = is_queued_on(cpus.first, thread);
                thread->set_cpu_affinity_hard(CpuMask::of(cpus.second));
                // Asked at once: a CPU that goes looking for work may take the thread later,
                // moved or not.
                still_queued = is_queued_on(cpus.first, thread);
                auto const give_up = time::SteadyClock::now() + LOST_AFTER;
                while (RAN_ON.load(std::memory_order_relaxed) == INVALID_CPU_NUM &&
                       time::SteadyClock::now() < give_up) {
                    arch::spin_hint();
                }
                ran_elsewhere = RAN_ON.load(std::memory_order_relaxed) == cpus.second;
            }
        }
        Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        ASSERT_TRUE(thread != nullptr, "a thread to move");
        EXPECT_TRUE(was_queued, "it waited on the CPU it was pinned to");
        EXPECT_TRUE(!still_queued, "and left that queue as its affinity was narrowed");
        EXPECT_TRUE(ran_elsewhere, "it ran on the CPU it was moved to");
        EXPECT_TRUE(join(thread), "and finished");
    }

    KTEST(Affinity, ARunningThreadLeavesItsCpu) {
        auto const cpus = two_active_cpus();
        if (cpus.second == INVALID_CPU_NUM) {
            KTEST_SKIP("one active CPU, nowhere to move a thread");
        }
        NEW_CPU.store(INVALID_CPU_NUM, std::memory_order_relaxed);
        CAME_BACK.store(false, std::memory_order_relaxed);
        STOP.store(false, std::memory_order_relaxed);
        auto *const thread = spawn_on(cpus.second, "affinity/running", spin_and_record, nullptr);
        ASSERT_TRUE(thread != nullptr, "a thread to move");
        auto _ = thread->resume();

        auto const poll_until_on = [](CpuNum const cpu) {
            auto const give_up = time::SteadyClock::now() + LOST_AFTER;
            while (RAN_ON.load(std::memory_order_acquire) != cpu) {
                if (time::SteadyClock::now() >= give_up) {
                    return false;
                }
                sleep(POLL_INTERVAL);
            }
            return true;
        };
        EXPECT_TRUE(poll_until_on(cpus.second), "it spins where it was pinned");

        NEW_CPU.store(cpus.first, std::memory_order_release);
        thread->set_cpu_affinity_hard(CpuMask::of(cpus.first));
        EXPECT_TRUE(poll_until_on(cpus.first), "it moves to the CPU it was narrowed to");
        sleep(WATCH_FOR);
        EXPECT_TRUE(!CAME_BACK.load(std::memory_order_relaxed), "and never runs on the old one");

        STOP.store(true, std::memory_order_release);
        EXPECT_TRUE(join(thread), "and finishes");
    }

    KTEST(Affinity, AThreadThatNarrowsItsOwnMovesAtOnce) {
        auto const cpus = two_active_cpus();
        if (cpus.second == INVALID_CPU_NUM) {
            KTEST_SKIP("one active CPU, nowhere to move a thread");
        }
        auto *const destination = reinterpret_cast<void *>(static_cast<usize>(cpus.second));
        auto *const thread = spawn_on(cpus.first, "affinity/self", move_itself, destination);
        ASSERT_TRUE(thread != nullptr, "a thread to move");
        auto _ = thread->resume();
        EXPECT_TRUE(join(thread), "it finishes");
        EXPECT_TRUE(RAN_ON.load(std::memory_order_relaxed) == cpus.second,
                    "running on the CPU it moved itself to");
    }
} // namespace
} // namespace ours
