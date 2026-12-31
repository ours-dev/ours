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
        auto const &ctx = *static_cast<WorkerCtx const *>(arg);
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
        auto *const arena = new (mm::ALLOC_KERNEL) StressArena{};
        ASSERT_NONNULL(arena, "allocated stress arena");

        std::array<WorkerCtx, NUM_WORKERS> contexts{};
        for (usize i = 0; i < NUM_WORKERS; ++i) {
            contexts[i] = {.arena = arena, .id = i};
            arena->workers[i] =
                Thread::spawn("dlpi/stress-w", stress_worker_routine, &contexts[i], profile_for(i));
            ASSERT_NONNULL(arena->workers[i], "spawned stress worker");
        }
        for (usize i = 0; i < NUM_WORKERS; ++i) {
            auto _ = arena->workers[i]->resume();
        }

        auto *const driver =
            Thread::spawn("dlpi/stress-drv", override_driver_routine, arena,
                          BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY + 4)});
        ASSERT_NONNULL(driver, "spawned override driver");
        auto _ = driver->resume();

        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(driver->join(nullptr, join_dl), Status::Ok,
                  "override driver completed all live Normal <-> Deadline transitions");
        EXPECT_EQ(arena->overrides.load(std::memory_order_acquire), OVERRIDE_ITERS,
                  "all profile overrides executed");

        arena->stop.store(true, std::memory_order_release);
        for (usize i = 0; i < NUM_WORKERS; ++i) {
            EXPECT_EQ(arena->workers[i]->join(nullptr, join_dl), Status::Ok,
                      "stress worker joined cleanly");
            auto const &inh = OwnedWaitQueueTestAccess::profile_of(*arena->workers[i]).inherited;
            EXPECT_TRUE(inh.inherited_weight == task::Weight{0} &&
                            inh.uncapped_utilization == task::Utilization{0},
                        "worker holds zero residual inherited profile on exit");
        }
        EXPECT_GT(arena->acquisitions.load(std::memory_order_relaxed), 0u,
                  "workers made mutex progress under concurrent overrides");

        Scheduler::peek_active_mask().for_each([](CpuNum const cpu) {
            EXPECT_TRUE(SchedulerTestAccess::accounting_matches(cpu),
                        "per-CPU Fair and Deadline accounting matches after stress");
        });

        delete arena;
    }
} // namespace
} // namespace ours
