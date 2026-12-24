/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Balancer.*: the CPU a thread is placed on when it wakes, the idle CPU told of a thread that
// waits, and a busy CPU taking from a busier one. What one look takes is Steal.*'s.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/balancer.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::Scheduler;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto SETTLE = Milliseconds(100);
    constexpr auto TAKEN_WITHIN = Milliseconds(5);
    constexpr auto WINDOW = Milliseconds(500);
    constexpr usize NUM_LOADERS = 3;
    constexpr usize NUM_EXTRA = 4;
    constexpr usize MAX_SHARERS = 8;

    // Static, so that a thread a failed join() left behind has nothing freed to write to.
    std::atomic<bool> STOP{false};

    auto spin(void *) -> i32 {
        while (!STOP.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    auto spawn_with(CpuMask const &affinity) -> Thread * {
        auto *const thread = Thread::spawn("balancer", spin, nullptr, task::DEFAULT_PRIORITY);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(affinity);
        }
        return thread;
    }

    auto finish(Thread *const thread) -> bool {
        return thread == nullptr ||
               thread->join(nullptr, time::Deadline::at(time::SteadyClock::now() + LOST_AFTER)) ==
                   Status::Ok;
    }

    KTEST(Balancer, RemoteAccountingIncludesPinnedWork) {
        CpuNum cpus[2]{};
        usize num = 0;
        Scheduler::peek_active_mask().for_each([&](CpuNum const cpu) {
            if (num < 2) {
                cpus[num++] = cpu;
            }
        });
        if (num < 2) {
            KTEST_SKIP("needs a remote run queue");
        }
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(cpus[0]));
        auto const remote = cpus[1];
        STOP.store(false, std::memory_order_relaxed);
        Thread *workers[2]{};
        bool started = true;
        for (auto *&worker: workers) {
            worker = spawn_with(CpuMask::of(remote));
            started &= worker != nullptr && worker->resume() == Status::Ok;
        }

        // Both spinners stay runnable until STOP. Other work can come and go between reads.
        auto const &scheduler = Scheduler::Current::get(remote);
        auto const count = scheduler.num_runnable();
        auto const load = scheduler.load();
        auto const loaded = task::SchedulerTestAccess::accounting_matches(remote);
        STOP.store(true, std::memory_order_release);
        bool joined = true;
        for (auto *const worker: workers) {
            joined &= finish(worker);
        }
        auto const drained = task::SchedulerTestAccess::accounting_matches(remote);
        self->set_cpu_affinity_hard(cpu_all_mask());

        ASSERT_TRUE(started && joined, "both pinned threads ran and finished");
        EXPECT_GE(count, 2u, "both threads count even when one runs");
        constexpr auto WEIGHT = task::priority_to_weight(task::DEFAULT_PRIORITY);
        EXPECT_TRUE(load >= WEIGHT + WEIGHT, "both weights visible to a remote reader");
        EXPECT_TRUE(loaded && drained, "locked totals match membership before and after exit");
    }

    KTEST(Balancer, AThreadLetOntoAnIdleCpuIsTakenWithoutBeingProdded) {
        CpuNum cpu[3]{};
        usize num = 0;
        Scheduler::peek_active_mask().for_each([&cpu, &num](CpuNum const c) {
            if (num < 3) {
                cpu[num++] = c;
            }
        });
        if (num < 3) {
            KTEST_SKIP("needs a CPU for this thread, a busy one and an idle one");
        }
        auto const here = cpu[0];
        auto const busy = cpu[1];
        auto const idle = cpu[2];

        // As many as the tier between the two asks a CPU to hold before one is taken from it: one
        // runs and the rest wait. Across nodes that is more than within one.
        usize num_sharers = 0;
        for (auto const &domain: task::Scheduler::Balancer::Current::get(busy).domains().view()) {
            if (domain.span.test(idle)) {
                num_sharers = task::StealPolicy::min_runnable(domain.kind);
                break;
            }
        }
        if (num_sharers == 0 || num_sharers > MAX_SHARERS) {
            KTEST_SKIP(
                "no tier joins the two, or one set to ask for more threads than this starts");
        }

        STOP.store(false, std::memory_order_relaxed);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        // All held to |busy|.
        Thread *threads[MAX_SHARERS]{};
        auto spawned = true;
        for (usize i = 0; i < num_sharers; ++i) {
            threads[i] = spawn_with(CpuMask::of(busy));
            spawned &= threads[i] != nullptr;
            if (threads[i] != nullptr) {
                auto _ = threads[i]->resume();
            }
        }
        // Long enough for |idle| to have found nothing and halted.
        auto _ = Thread::Current::sleep_for(SETTLE, task::Interruptible::No);

        auto either = CpuMask::of(busy);
        either.set(idle);
        auto const steals = task::Scheduler::Balancer::num_steals(idle);
        for (auto *const thread: threads) {
            if (thread != nullptr) {
                thread->set_cpu_affinity_hard(either);
            }
        }
        // Nothing but the change of affinity tells |idle|. Short, as a timer may wake it later.
        _ = Thread::Current::sleep_for(TAKEN_WITHIN, task::Interruptible::No);
        auto const taken = task::Scheduler::Balancer::num_steals(idle) - steals;

        STOP.store(true, std::memory_order_release);
        bool joined = true;
        for (auto *const thread: threads) {
            joined &= finish(thread);
        }
        self->set_cpu_affinity_hard(cpu_all_mask());

        ASSERT_TRUE(spawned, "enough threads to share a CPU");
        EXPECT_EQ(taken, 1u, "the idle CPU took one of those waiting");
        EXPECT_TRUE(joined, "all finish");
    }

    KTEST(Balancer, ABusyCpuTakesFromABusierOne) {
        CpuNum cpus[MAX_CPU];
        usize num = 0;
        Scheduler::peek_active_mask().for_each([&cpus, &num](CpuNum const c) { cpus[num++] = c; });
        if (num < 2) {
            KTEST_SKIP("one active CPU, nothing to balance");
        }
        auto const crowded = cpus[0];
        auto const other = cpus[1];

        STOP.store(false, std::memory_order_relaxed);
        // One held to each CPU, so that none is idle, and more that wait on |crowded|.
        Thread *held[MAX_CPU]{};
        Thread *extra[NUM_EXTRA]{};
        auto spawned = true;
        for (usize i = 0; i < num; ++i) {
            held[i] = spawn_with(CpuMask::of(cpus[i]));
            spawned &= held[i] != nullptr;
            if (held[i] != nullptr) {
                auto _ = held[i]->resume();
            }
        }
        for (auto *&thread: extra) {
            thread = spawn_with(CpuMask::of(crowded));
            spawned &= thread != nullptr;
            if (thread != nullptr) {
                auto _ = thread->resume();
            }
        }

        auto const steals = task::Scheduler::Balancer::num_steals(other);
        auto either = CpuMask::of(crowded);
        either.set(other);
        for (auto *const thread: extra) {
            if (thread != nullptr) {
                thread->set_cpu_affinity_hard(either);
            }
        }
        // Both CPUs stay busy throughout, so no idle loop looks for them.
        auto _ = Thread::Current::sleep_for(WINDOW, task::Interruptible::No);
        auto const taken = task::Scheduler::Balancer::num_steals(other) - steals;

        STOP.store(true, std::memory_order_release);
        bool joined = true;
        for (usize i = 0; i < num; ++i) {
            joined &= finish(held[i]);
        }
        for (auto *const thread: extra) {
            joined &= finish(thread);
        }

        ASSERT_TRUE(spawned, "a spinner for each CPU and some to spare");
        EXPECT_GE(taken, 1u, "the CPU with less takes from the one with more");
        EXPECT_TRUE(taken <= NUM_EXTRA / 2 + 1, "and they do not pass threads to and fro");
        EXPECT_TRUE(joined, "all finish");
    }

    KTEST(Balancer, BusyCpusEvenOutADifferenceOfTwoThreads) {
        CpuNum cpus[MAX_CPU];
        usize num = 0;
        Scheduler::peek_active_mask().for_each([&cpus, &num](CpuNum const c) { cpus[num++] = c; });
        if (num < 3) {
            KTEST_SKIP("with two CPUs the difference is a whole thread short of the mean");
        }
        auto const crowded = cpus[0];

        STOP.store(false, std::memory_order_relaxed);
        // Three threads on |crowded| and one on every other CPU: each of those is short of the
        // mean by less than a thread, and none is idle.
        Thread *held[MAX_CPU]{};
        Thread *extra[2]{};
        auto spawned = true;
        for (usize i = 0; i < num; ++i) {
            held[i] = spawn_with(CpuMask::of(cpus[i]));
            spawned &= held[i] != nullptr;
            if (held[i] != nullptr) {
                auto _ = held[i]->resume();
            }
        }
        for (auto *&thread: extra) {
            thread = spawn_with(CpuMask::of(crowded));
            spawned &= thread != nullptr;
            if (thread != nullptr) {
                auto _ = thread->resume();
            }
        }
        for (auto *const thread: extra) {
            if (thread != nullptr) {
                thread->set_cpu_affinity_hard(cpu_all_mask());
            }
        }

        auto _ = Thread::Current::sleep_for(WINDOW, task::Interruptible::No);
        auto const left = Scheduler::Current::get(crowded).num_runnable();

        STOP.store(true, std::memory_order_release);
        bool joined = true;
        for (usize i = 0; i < num; ++i) {
            joined &= finish(held[i]);
        }
        for (auto *const thread: extra) {
            joined &= finish(thread);
        }

        ASSERT_TRUE(spawned, "a spinner for each CPU and two to spare");
        EXPECT_TRUE(left <= 2, "another CPU took one of the two to spare");
        EXPECT_TRUE(joined, "all finish");
    }

    KTEST(Balancer, AWokenThreadGoesToTheLeastLoadedCpuItMayUse) {
        // |busy| is the lower number, so a choice of the first CPU allowed is caught.
        auto busy = INVALID_CPU_NUM;
        auto quiet = INVALID_CPU_NUM;
        Scheduler::peek_active_mask().for_each([&busy, &quiet](CpuNum const cpu) {
            if (busy == INVALID_CPU_NUM) {
                busy = cpu;
            } else if (quiet == INVALID_CPU_NUM) {
                quiet = cpu;
            }
        });
        if (quiet == INVALID_CPU_NUM) {
            KTEST_SKIP("one active CPU, nothing to choose between");
        }

        STOP.store(false, std::memory_order_relaxed);
        // Off, so that |quiet| cannot take the thread from |busy| before it is looked at.
        auto const stealing = task::StealPolicy::get(sched_domain::Knob::Enabled);
        ASSERT_TRUE(task::StealPolicy::set(sched_domain::Knob::Enabled, 0), "stealing off");
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(busy));

        Thread *loaders[NUM_LOADERS]{};
        for (auto *&loader: loaders) {
            loader = spawn_with(CpuMask::of(busy));
            if (loader != nullptr) {
                auto _ = loader->resume();
            }
        }

        auto either = CpuMask::of(busy);
        either.set(quiet);
        auto *const thread = spawn_with(either);
        auto placed = INVALID_CPU_NUM;
        if (thread != nullptr) {
            auto _ = thread->resume();
            placed = task::SchedulerTestAccess::placement(*thread).cpu;
        }

        STOP.store(true, std::memory_order_release);
        auto joined = finish(thread);
        for (auto *const loader: loaders) {
            joined &= finish(loader);
        }
        self->set_cpu_affinity_hard(cpu_all_mask());
        EXPECT_TRUE(task::StealPolicy::set(sched_domain::Knob::Enabled, stealing), "restored");

        ASSERT_TRUE(thread != nullptr, "a thread to place");
        EXPECT_EQ(placed, quiet, "placed on the CPU that holds less");
        EXPECT_TRUE(joined, "all finish");
    }
} // namespace
} // namespace ours
