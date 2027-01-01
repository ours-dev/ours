/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// DeadlinePiStress.*: concurrent multi-CPU stress of cross-discipline Mutex handoffs, multi-hop
// chains, and live BaseProfile overrides alternating between Normal and Deadline.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <array>
#include <atomic>

#include "owned_wait_queue_test_access.hpp"
#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <ktest/thread_group.hpp>
#include <ustl/box.hpp>

namespace ours {
namespace {
    using task::BaseProfile;
    using task::DeadlineParams;
    using task::OwnedWaitQueueTestAccess;
    using task::Scheduler;
    using task::SchedulerTestAccess;
    using task::Thread;
    using task::to_sched_duration;

    constexpr usize NUM_LOCKS = 3;
    constexpr usize NUM_WORKERS = 6;
    constexpr usize OVERRIDE_ITERS = 600;
    constexpr auto TIMEOUT = Seconds(15);

    struct StressArena {
        std::array<sync::Mutex, NUM_LOCKS> locks{};
        std::array<Thread *, NUM_WORKERS> workers{};
        std::atomic<bool> stop{false};
        std::atomic<usize> acquisitions{0};
        std::atomic<usize> overrides{0};
    };

    struct WorkerCtx {
        StressArena *arena = nullptr;
        usize id = 0;
        /// Whether the worker carried nobody's weight once it had let go of its last lock.
        bool ended_clean = false;
    };

    auto profile_for(usize const step) -> BaseProfile {
        switch (step % 4) {
            case 0:
                return BaseProfile{static_cast<i32>(task::LOWEST_PRIORITY + 4)};
            case 1:
                return BaseProfile{DeadlineParams{to_sched_duration(Microseconds(400)),
                                                  to_sched_duration(Milliseconds(8))}};
            case 2:
                return BaseProfile{static_cast<i32>(task::HIGHEST_PRIORITY - 2)};
            default:
                return BaseProfile{DeadlineParams{to_sched_duration(Microseconds(600)),
                                                  to_sched_duration(Milliseconds(16))}};
        }
    }

    // Locks two adjacent mutexes in index order (0 -> 1 or 1 -> 2) to form live two-hop PI chains
    // without lock-order cycles while another CPU overrides base profiles across Normal/Deadline.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto stress_worker_routine(void *const arg) -> i32 {
        auto &ctx = *static_cast<WorkerCtx *>(arg);
        auto &arena = *ctx.arena;
        usize iter = ctx.id;
        while (!arena.stop.load(std::memory_order_acquire)) {
            auto const first = iter % (NUM_LOCKS - 1);
            auto const second = first + 1;
            arena.locks[first].acquire();
            if ((iter & 1u) == 0u) {
                arena.locks[second].acquire();
                arch::spin_hint();
                arena.locks[second].release();
            } else {
                Thread::Current::yield();
            }
            arena.locks[first].release();
            arena.acquisitions.fetch_add(1, std::memory_order_relaxed);
            ++iter;
        }
        auto const &inherited =
            OwnedWaitQueueTestAccess::profile_of(*Thread::Current::get()).inherited;
        ctx.ended_clean = inherited.inherited_weight == task::Weight{0} &&
                          inherited.uncapped_utilization == task::Utilization{0};
        return 0;
    }

    auto override_driver_routine(void *const arg) -> i32 {
        auto &arena = *static_cast<StressArena *>(arg);
        for (usize i = 0; i < OVERRIDE_ITERS; ++i) {
            auto *const target = arena.workers[i % NUM_WORKERS];
            target->override_base_profile(profile_for(i / NUM_WORKERS + i));
            arena.overrides.store(i + 1, std::memory_order_release);
            if ((i & 15u) == 0u) {
                Thread::Current::yield();
            }
        }
        return 0;
    }

    KTEST(DeadlinePiStress, ConcurrentCrossDisciplineChainsAndProfileOverrides) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to run the Normal driver beside Deadline workers");
        }
        auto arena = ustl::Box<StressArena>::adopt(new (mm::ALLOC_KERNEL) StressArena{});
        ASSERT_TRUE(arena != nullptr, "allocated stress arena");

        std::array<WorkerCtx, NUM_WORKERS> contexts{};
        ktest::ThreadGroup workers{[&] { arena->stop.store(true, std::memory_order_release); }};
        for (usize i = 0; i < NUM_WORKERS; ++i) {
            contexts[i] = {.arena = arena.as_ptr_mut(), .id = i};
            arena->workers[i] =
                workers.spawn("dlpi/stress-w", stress_worker_routine, &contexts[i], profile_for(i));
            ASSERT_NONNULL(arena->workers[i], "spawned stress worker");
        }
        for (usize i = 0; i < NUM_WORKERS; ++i) {
            auto _ = arena->workers[i]->resume();
        }

        // Apart from the workers, which it goes on changing until it is done.
        ktest::ThreadGroup drivers;
        auto *const driver =
            drivers.spawn("dlpi/stress-drv", override_driver_routine, arena.as_ptr_mut(),
                          BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY + 4)});
        ASSERT_NONNULL(driver, "spawned override driver");
        auto _ = driver->resume();

        EXPECT_EQ(drivers.join(driver, nullptr, TIMEOUT), Status::Ok,
                  "override driver completed all live Normal <-> Deadline transitions");
        EXPECT_EQ(arena->overrides.load(std::memory_order_acquire), OVERRIDE_ITERS,
                  "all profile overrides executed");

        workers.finish();
        for (auto const &context: contexts) {
            EXPECT_TRUE(context.ended_clean,
                        "worker holds zero residual inherited profile on exit");
        }
        EXPECT_GT(arena->acquisitions.load(std::memory_order_relaxed), 0u,
                  "workers made mutex progress under concurrent overrides");

        Scheduler::peek_active_mask().for_each([](CpuNum const cpu) {
            EXPECT_TRUE(SchedulerTestAccess::accounting_matches(cpu),
                        "per-CPU Fair and Deadline accounting matches after stress");
        });
    }
} // namespace
} // namespace ours
