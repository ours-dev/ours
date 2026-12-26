/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// DeadlineBalance.*: verifies SMP CPU selection, wakeup/affinity idle-peer notifications, and
// outer-locked ISchedule::Puller balancing for Discipline::Deadline across SchedDomain tiers.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/deadline.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <array>
#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <sched_domain/sched_domain.hpp>

namespace ours {
namespace {
    using task::BaseProfile;
    using task::DeadlineParams;
    using task::Scheduler;
    using task::SchedulerTestAccess;
    using task::StealPolicy;
    using task::Thread;
    using task::to_sched_duration;

    constexpr auto TIMEOUT = Seconds(8);
    constexpr usize MAX_WORKERS = 8;

    struct BalanceWorker {
        std::atomic<bool> *stop = nullptr;
        std::atomic<u32> cpus_seen{0};
        std::atomic<bool> started{false};
    };

    auto record_cpus_routine(void *const arg) -> i32 {
        auto &w = *static_cast<BalanceWorker *>(arg);
        w.started.store(true, std::memory_order_release);
        while (!w.stop->load(std::memory_order_acquire)) {
            w.cpus_seen.fetch_or(u32{1} << Cpu::id(), std::memory_order_relaxed);
            arch::spin_hint();
        }
        return 0;
    }

    template <typename Cond>
    auto spin_wait_until(Cond const &cond, Duration const limit) -> bool {
        auto const until = time::SteadyClock::now() + limit;
        while (!cond()) {
            if (time::SteadyClock::now() >= until) {
                return false;
            }
            arch::spin_hint();
        }
        return true;
    }

    auto min_runnable_between(CpuNum const from, CpuNum const peer) -> usize {
        for (auto const *sd = Scheduler::of(from).sched_domain(); sd != nullptr;
             sd = sd->parent()) {
            if (sd->span().test(peer)) {
                return StealPolicy::min_runnable(*sd);
            }
        }
        return 0;
    }

    KTEST(DeadlineBalance, WakeupPlacementSpreadsDeadlineThreadsAcrossActiveCpus) {
        auto const here = Cpu::id();
        CpuNum peers[3]{};
        usize num_peers = 0;
        Scheduler::peek_active_mask().for_each([&](CpuNum const cpu) {
            if (cpu != here && num_peers < 3) {
                peers[num_peers++] = cpu;
            }
        });
        if (num_peers < 2) {
            KTEST_SKIP("needs at least two peer active CPUs");
        }

        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        std::atomic<bool> stop{false};
        std::array<BalanceWorker, 3> state{};
        std::array<Thread *, 3> threads{};
        DeadlineParams const params{to_sched_duration(Milliseconds(2)),
                                    to_sched_duration(Milliseconds(10))};

        CpuMask allowed{};
        for (usize i = 0; i < num_peers; ++i) {
            allowed.set(peers[i]);
        }

        for (usize i = 0; i < num_peers; ++i) {
            state[i].stop = &stop;
            threads[i] =
                Thread::spawn("dlbal/spread", record_cpus_routine, &state[i], BaseProfile{params});
            ASSERT_NONNULL(threads[i], "spawned spread worker");
            threads[i]->set_cpu_affinity_hard(allowed);
            auto _ = threads[i]->resume();
        }

        auto const all_running = spin_wait_until(
            [&] {
                u32 combined = 0;
                for (usize i = 0; i < num_peers; ++i) {
                    if (!state[i].started.load(std::memory_order_acquire)) {
                        return false;
                    }
                    combined |= state[i].cpus_seen.load(std::memory_order_relaxed);
                }
                return static_cast<usize>(__builtin_popcount(combined)) >= num_peers;
            },
            Milliseconds(200));

        stop.store(true, std::memory_order_release);
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        for (usize i = 0; i < num_peers; ++i) {
            EXPECT_EQ(threads[i]->join(nullptr, join_dl), Status::Ok, "spread worker joined");
        }
        EXPECT_TRUE(all_running, "Deadline threads spread across all allowed active peer CPUs");
        self->set_cpu_affinity_hard(cpu_all_mask());
    }

    KTEST(DeadlineBalance, IdlePeerPullsWaitingDeadlineThreadWhenAffinityWidens) {
        CpuNum cpus[3]{};
        usize found = 0;
        Scheduler::peek_active_mask().for_each([&](CpuNum const cpu) {
            if (found < 3) {
                cpus[found++] = cpu;
            }
        });
        if (found < 3) {
            KTEST_SKIP("needs 3 active CPUs (driver, busy victim, idle thief)");
        }

        auto const here = cpus[0];
        auto const busy = cpus[1];
        auto const idle = cpus[2];
        auto const needed = min_runnable_between(busy, idle);
        if (needed == 0 || needed > MAX_WORKERS) {
            KTEST_SKIP("no shared domain with bounded min_runnable");
        }

        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        // Let |idle| settle into its idle loop.
        auto _ = Thread::Current::sleep_for(Milliseconds(20), task::Interruptible::No);

        std::atomic<bool> stop{false};
        std::array<BalanceWorker, MAX_WORKERS> workers{};
        std::array<Thread *, MAX_WORKERS> threads{};
        // Long capacity (60 ms / 100 ms) so the running thread on |busy| holds |busy| while the
        // remaining threads sit queued in |busy|'s DeadlineRunQueue waiting to be pulled.
        DeadlineParams const params{to_sched_duration(Milliseconds(60)),
                                    to_sched_duration(Milliseconds(100))};

        for (usize i = 0; i < needed; ++i) {
            workers[i].stop = &stop;
            threads[i] =
                Thread::spawn("dlbal/widen", record_cpus_routine, &workers[i], BaseProfile{params});
            ASSERT_NONNULL(threads[i], "spawned pinned deadline worker");
            threads[i]->set_cpu_affinity_hard(CpuMask::of(busy));
            _ = threads[i]->resume();
        }
        ASSERT_TRUE(spin_wait_until(
                        [&] { return SchedulerTestAccess::deadline_num_runnable(busy) >= needed; },
                        Milliseconds(100)),
                    "victim CPU holds running + waiting Deadline threads");

        // Widen every worker's affinity to {busy, idle}: on_thread_affinity_changed must kick
        // |idle|, whose idle balance pulls a waiting Deadline thread onto |idle| well before the
        // 60 ms slice on |busy| expires.
        auto pair_mask = CpuMask::of(busy);
        pair_mask.set(idle);
        for (usize i = 0; i < needed; ++i) {
            threads[i]->set_cpu_affinity_hard(pair_mask);
        }

        auto const pulled_to_idle = spin_wait_until(
            [&] {
                for (usize i = 0; i < needed; ++i) {
                    if ((workers[i].cpus_seen.load(std::memory_order_relaxed) & (u32{1} << idle)) !=
                        0) {
                        return true;
                    }
                }
                return false;
            },
            Milliseconds(40));

        stop.store(true, std::memory_order_release);
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        for (usize i = 0; i < needed; ++i) {
            EXPECT_EQ(threads[i]->join(nullptr, join_dl), Status::Ok, "worker joined");
        }
        EXPECT_TRUE(pulled_to_idle,
                    "idle peer CPU woke and pulled waiting Deadline thread within 40 ms");
        EXPECT_TRUE(SchedulerTestAccess::accounting_matches(busy) &&
                        SchedulerTestAccess::accounting_matches(idle),
                    "accounting clean on both victim and thief CPUs");
        self->set_cpu_affinity_hard(cpu_all_mask());
    }

    KTEST(DeadlineBalance, UnparkOnBusyCpuKicksIdlePeerToPullMovableDeadlineWaiter) {
        CpuNum cpus[3]{};
        usize found = 0;
        Scheduler::peek_active_mask().for_each([&](CpuNum const cpu) {
            if (found < 3) {
                cpus[found++] = cpu;
            }
        });
        if (found < 3) {
            KTEST_SKIP("needs 3 active CPUs (driver, busy victim, idle thief)");
        }

        auto const here = cpus[0];
        auto const busy = cpus[1];
        auto const idle = cpus[2];
        auto is_numa = false;
        auto has_domain = false;
        for (auto const *sd = Scheduler::of(busy).sched_domain(); sd != nullptr;
             sd = sd->parent()) {
            if (sd->span().test(idle)) {
                is_numa = sd->has_flag(sched_domain::DomainFlags::Numa);
                has_domain = true;
                break;
            }
        }
        if (!has_domain) {
            KTEST_SKIP("no shared domain between victim and thief");
        }

        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        // Temporarily require 3 runnable threads on |busy| before stealing so we can stage one
        // running pinned thread + one off-stack movable queued thread on |busy| while |idle| stays
        // halted, then trigger the steal solely via a third pinned unpark on |busy|.
        auto const knob = task::min_runnable_knob(is_numa);
        auto const saved_min = StealPolicy::get(knob);
        ASSERT_TRUE(StealPolicy::set(knob, 3), "set min_runnable to 3");

        std::atomic<bool> stop{false};
        std::array<BalanceWorker, 3> workers{};
        std::array<Thread *, 3> threads{};
        auto pair_mask = CpuMask::of(busy);
        pair_mask.set(idle);

        // Thread 0: tightest deadline, pinned to |busy|, stays running on |busy|'s stack.
        DeadlineParams const running_dl{to_sched_duration(Milliseconds(60)),
                                        to_sched_duration(Milliseconds(80))};
        workers[0].stop = &stop;
        threads[0] = Thread::spawn("dlbal/pinned-run", record_cpus_routine, &workers[0],
                                   BaseProfile{running_dl});
        ASSERT_NONNULL(threads[0], "spawned pinned runner");
        threads[0]->set_cpu_affinity_hard(CpuMask::of(busy));
        auto _ = threads[0]->resume();
        ASSERT_TRUE(
            spin_wait_until([&] { return workers[0].started.load(std::memory_order_acquire); },
                            Milliseconds(100)),
            "pinned runner active on busy");

        // Thread 1: looser deadline, queued off-stack behind Thread 0 on |busy|, then widened to
        // {busy, idle} while runnable count (2) is still below threshold (3).
        DeadlineParams const movable_dl{to_sched_duration(Milliseconds(60)),
                                        to_sched_duration(Milliseconds(200))};
        workers[1].stop = &stop;
        threads[1] = Thread::spawn("dlbal/queued-mov", record_cpus_routine, &workers[1],
                                   BaseProfile{movable_dl});
        ASSERT_NONNULL(threads[1], "spawned movable queued worker");
        threads[1]->set_cpu_affinity_hard(CpuMask::of(busy));
        _ = threads[1]->resume();
        threads[1]->set_cpu_affinity_hard(pair_mask);
        _ = Thread::Current::sleep_for(Milliseconds(15), task::Interruptible::No);

        // Thread 2: pinned to |busy| (cannot move itself), bringing runnable count to 3;
        // on_thread_unpark must spot off-stack movable Thread 1 and kick |idle| to pull it!
        DeadlineParams const trigger_dl{to_sched_duration(Milliseconds(60)),
                                        to_sched_duration(Milliseconds(150))};
        workers[2].stop = &stop;
        threads[2] = Thread::spawn("dlbal/pinned-trig", record_cpus_routine, &workers[2],
                                   BaseProfile{trigger_dl});
        ASSERT_NONNULL(threads[2], "spawned trigger worker");
        threads[2]->set_cpu_affinity_hard(CpuMask::of(busy));
        _ = threads[2]->resume();

        auto const pulled_to_idle = spin_wait_until(
            [&] {
                return (workers[1].cpus_seen.load(std::memory_order_relaxed) & (u32{1} << idle)) !=
                       0;
            },
            Milliseconds(40));

        stop.store(true, std::memory_order_release);
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        for (usize i = 0; i < 3; ++i) {
            EXPECT_EQ(threads[i]->join(nullptr, join_dl), Status::Ok, "worker joined");
        }
        EXPECT_TRUE(StealPolicy::set(knob, saved_min), "restored min_runnable");
        EXPECT_TRUE(pulled_to_idle,
                    "on_thread_unpark kicked idle peer to pull off-stack movable Deadline waiter");
        self->set_cpu_affinity_hard(cpu_all_mask());
    }

    KTEST(DeadlineBalance, BusyCpuPullsQueuedDeadlineThreadsDuringPeriodicBalance) {
        CpuNum cpus[3]{};
        usize found = 0;
        Scheduler::peek_active_mask().for_each([&](CpuNum const cpu) {
            if (found < 3) {
                cpus[found++] = cpu;
            }
        });
        if (found < 3) {
            KTEST_SKIP("needs 3 active CPUs (driver, crowded victim, busy thief)");
        }

        auto const here = cpus[0];
        auto const crowded = cpus[1];
        auto const quiet = cpus[2];
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        auto const saved_period = StealPolicy::get(task::Knob::BalancePeriodMs);
        ASSERT_TRUE(StealPolicy::set(task::Knob::BalancePeriodMs, 10),
                    "fast periodic balance interval");

        std::atomic<bool> stop{false};
        // Short 2 ms slices so both busy CPUs hit preemption boundaries every 2 ms and run
        // Scheduler::preempt() -> balance(BalanceMode::Periodic).
        DeadlineParams const slice_dl{to_sched_duration(Milliseconds(2)),
                                      to_sched_duration(Milliseconds(20))};

        BalanceWorker held_crowded{.stop = &stop};
        BalanceWorker held_quiet{.stop = &stop};
        auto *const t_crowded = Thread::spawn("dlbal/held-crowd", record_cpus_routine,
                                              &held_crowded, BaseProfile{slice_dl});
        auto *const t_quiet = Thread::spawn("dlbal/held-quiet", record_cpus_routine, &held_quiet,
                                            BaseProfile{slice_dl});
        ASSERT_TRUE(t_crowded != nullptr && t_quiet != nullptr, "spawned base spinners");
        t_crowded->set_cpu_affinity_hard(CpuMask::of(crowded));
        t_quiet->set_cpu_affinity_hard(CpuMask::of(quiet));
        auto _ = t_crowded->resume();
        _ = t_quiet->resume();

        std::array<BalanceWorker, 3> extras{};
        std::array<Thread *, 3> extra_threads{};
        for (usize i = 0; i < 3; ++i) {
            extras[i].stop = &stop;
            extra_threads[i] = Thread::spawn("dlbal/extra", record_cpus_routine, &extras[i],
                                             BaseProfile{slice_dl});
            ASSERT_NONNULL(extra_threads[i], "spawned extra deadline worker");
            extra_threads[i]->set_cpu_affinity_hard(CpuMask::of(crowded));
            _ = extra_threads[i]->resume();
        }

        auto pair_mask = CpuMask::of(crowded);
        pair_mask.set(quiet);
        for (usize i = 0; i < 3; ++i) {
            extra_threads[i]->set_cpu_affinity_hard(pair_mask);
        }

        auto const pulled_periodic = spin_wait_until(
            [&] {
                for (usize i = 0; i < 3; ++i) {
                    if ((extras[i].cpus_seen.load(std::memory_order_relaxed) & (u32{1} << quiet)) !=
                        0) {
                        return true;
                    }
                }
                return false;
            },
            Milliseconds(300));

        stop.store(true, std::memory_order_release);
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(t_crowded->join(nullptr, join_dl), Status::Ok, "crowded base joined");
        EXPECT_EQ(t_quiet->join(nullptr, join_dl), Status::Ok, "quiet base joined");
        for (usize i = 0; i < 3; ++i) {
            EXPECT_EQ(extra_threads[i]->join(nullptr, join_dl), Status::Ok, "extra joined");
        }
        EXPECT_TRUE(StealPolicy::set(task::Knob::BalancePeriodMs, saved_period),
                    "restored balance period");
        EXPECT_TRUE(pulled_periodic,
                    "busy CPU with lower deadline utilization pulled queued Deadline thread");
        self->set_cpu_affinity_hard(cpu_all_mask());
    }
} // namespace
} // namespace ours
