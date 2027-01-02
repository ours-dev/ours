/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// DeadlineSched.*: verifies non-throttling CBS/EDF scheduling for DisciplineKind::Deadline — strict
// rank precedence over Normal, earliest-deadline queue ordering, wakeup preemption by absolute
// finish_time, tickless slice-exhaustion period rollover, CBS wakeup anti-amplification, and
// single-period bounded yield().
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/deadline.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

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
    using task::SchedDuration;
    using task::Scheduler;
    using task::SchedulerTestAccess;
    using task::Thread;
    using task::to_sched_duration;
    using task::to_sched_time;

    constexpr auto TIMEOUT = Seconds(10);

    auto pick_test_cpu(CpuNum const avoid) -> CpuNum {
        auto chosen = INVALID_CPU_NUM;
        Scheduler::peek_active_mask().for_each([avoid, &chosen](CpuNum const cpu) {
            if (cpu != avoid && chosen == INVALID_CPU_NUM) {
                chosen = cpu;
            }
        });
        return chosen != INVALID_CPU_NUM ? chosen : avoid;
    }

    struct OrderSlot {
        std::atomic<u32> *counter = nullptr;
        std::atomic<u32> turn{0};
    };

    auto record_turn(void *const arg) -> i32 {
        auto &slot = *static_cast<OrderSlot *>(arg);
        slot.turn.store(slot.counter->fetch_add(1, std::memory_order_acq_rel) + 1,
                        std::memory_order_release);
        return 0;
    }

    struct SpinState {
        std::atomic<bool> started{false};
        std::atomic<bool> stop{false};
    };

    auto spin_until_stopped(void *const arg) -> i32 {
        auto &state = *static_cast<SpinState *>(arg);
        state.started.store(true, std::memory_order_release);
        while (!state.stop.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    struct CbsWakeProbe {
        SchedDuration capacity{};
        SchedDuration initial_slice{};
        SchedDuration after_short_sleep_slice{};
        SchedDuration after_long_sleep_slice{};
        task::SchedTime initial_finish{};
        task::SchedTime after_short_sleep_finish{};
        task::SchedTime after_long_sleep_finish{};
    };

    auto cbs_wake_routine(void *const arg) -> i32 {
        auto &probe = *static_cast<CbsWakeProbe *>(arg);
        auto *const self = Thread::Current::get();

        SchedulerTestAccess::charge_cpu(Cpu::id());
        auto const first = SchedulerTestAccess::deadline_state(*self);
        probe.initial_finish = first.finish_time;
        probe.initial_slice = first.time_slice_ns;

        // Burn roughly half of the 10 ms capacity before sleeping briefly.
        auto const burn_until = time::SteadyClock::now() + Milliseconds(4);
        while (time::SteadyClock::now() < burn_until) {
            arch::spin_hint();
        }

        auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        SchedulerTestAccess::charge_cpu(Cpu::id());
        auto const second = SchedulerTestAccess::deadline_state(*self);
        probe.after_short_sleep_finish = second.finish_time;
        probe.after_short_sleep_slice = second.time_slice_ns;

        // Sleep past the entire 80 ms relative deadline to earn a fresh period.
        _ = Thread::Current::sleep_for(Milliseconds(90), task::Interruptible::No);
        SchedulerTestAccess::charge_cpu(Cpu::id());
        auto const third = SchedulerTestAccess::deadline_state(*self);
        probe.after_long_sleep_finish = third.finish_time;
        probe.after_long_sleep_slice = third.time_slice_ns;
        return 0;
    }

    struct YieldCase {
        std::atomic<u32> seq{0};
        std::atomic<u32> peer_ran_at{0};
        u32 yielder_after_peer = 0;
        task::SchedTime finish_after_burst{};
        task::SchedTime clock_after_burst{};
    };

    auto yield_peer_routine(void *const arg) -> i32 {
        auto &state = *static_cast<YieldCase *>(arg);
        state.peer_ran_at.store(state.seq.fetch_add(1, std::memory_order_acq_rel) + 1,
                                std::memory_order_release);
        return 0;
    }

    auto yield_leader_routine(void *const arg) -> i32 {
        auto &state = *static_cast<YieldCase *>(arg);
        auto *const self = Thread::Current::get();

        // First yield forfeits the initial period so the waiting peer runs ahead of us.
        Thread::Current::yield();
        state.yielder_after_peer = state.seq.fetch_add(1, std::memory_order_acq_rel) + 1;

        // Repeated yields while alone must advance finish_time by at most one extra period ahead of
        // the clock rather than drifting arbitrarily into the future.
        for (usize i = 0; i < 32; ++i) {
            Thread::Current::yield();
        }
        SchedulerTestAccess::charge_cpu(Cpu::id());
        state.finish_after_burst = SchedulerTestAccess::deadline_state(*self).finish_time;
        state.clock_after_burst = to_sched_time(time::SteadyClock::now());
        return 0;
    }

    KTEST(DeadlineSched, OutranksHeaviestNormalThreadOnSameCpu) {
        auto const here = Cpu::id();
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        std::atomic<u32> seq{0};
        OrderSlot normal_slot{.counter = &seq};
        OrderSlot deadline_slot{.counter = &seq};
        ktest::ThreadGroup threads;

        auto *const heavy_normal =
            threads.spawn("dl/heavy-norm", record_turn, &normal_slot,
                          BaseProfile{static_cast<i32>(task::HIGHEST_PRIORITY)});
        DeadlineParams const dl_params{to_sched_duration(Milliseconds(2)),
                                       to_sched_duration(Milliseconds(20))};
        auto *const deadline_worker =
            threads.spawn("dl/worker", record_turn, &deadline_slot, BaseProfile{dl_params});
        ASSERT_TRUE(heavy_normal != nullptr && deadline_worker != nullptr, "spawned workers");

        heavy_normal->set_cpu_affinity_hard(CpuMask::of(here));
        deadline_worker->set_cpu_affinity_hard(CpuMask::of(here));

        {
            // Holding preemption off queues both here before the CPU chooses between them.
            task::AutoPreemptDisabler const no_preemption;
            auto _ = heavy_normal->resume();
            _ = deadline_worker->resume();
            EXPECT_TRUE(SchedulerTestAccess::accounting_matches(here),
                        "mixed Normal + Deadline accounting matches while both are queued");
        }

        threads.finish();

        EXPECT_EQ(deadline_slot.turn.load(std::memory_order_acquire), 1u,
                  "Deadline thread runs ahead of HIGHEST_PRIORITY Normal");
        EXPECT_EQ(normal_slot.turn.load(std::memory_order_acquire), 2u,
                  "Normal thread runs after Deadline finishes");
    }

    KTEST(DeadlineSched, ExecutesQueuedThreadsInEarliestDeadlineOrder) {
        auto const here = Cpu::id();
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        std::atomic<u32> seq{0};
        OrderSlot slow_slot{.counter = &seq};
        OrderSlot mid_slot{.counter = &seq};
        OrderSlot fast_slot{.counter = &seq};
        ktest::ThreadGroup threads;

        auto *const slow =
            threads.spawn("dl/edf-60", record_turn, &slow_slot,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(60))}});
        auto *const mid =
            threads.spawn("dl/edf-30", record_turn, &mid_slot,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(30))}});
        auto *const fast =
            threads.spawn("dl/edf-10", record_turn, &fast_slot,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(10))}});
        ASSERT_TRUE(slow != nullptr && mid != nullptr && fast != nullptr, "spawned EDF trio");

        slow->set_cpu_affinity_hard(CpuMask::of(here));
        mid->set_cpu_affinity_hard(CpuMask::of(here));
        fast->set_cpu_affinity_hard(CpuMask::of(here));

        {
            // Holding preemption off queues all three here, slowest first, before the CPU chooses.
            task::AutoPreemptDisabler const no_preemption;
            auto _ = slow->resume();
            _ = mid->resume();
            _ = fast->resume();
        }

        threads.finish();

        EXPECT_EQ(fast_slot.turn.load(std::memory_order_acquire), 1u,
                  "earliest finish_time runs first");
        EXPECT_EQ(mid_slot.turn.load(std::memory_order_acquire), 2u,
                  "middle finish_time runs second");
        EXPECT_EQ(slow_slot.turn.load(std::memory_order_acquire), 3u,
                  "latest finish_time runs third");
    }

    KTEST(DeadlineSched, EarlierDeadlineWakeupPreemptsRunningDeadlineThread) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to observe live remote wakeup preemption");
        }
        auto const here = Cpu::id();
        auto const remote = pick_test_cpu(here);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        std::atomic<u32> seq{0};
        OrderSlot later_slot{.counter = &seq};
        OrderSlot urgent_slot{.counter = &seq};
        SpinState long_spin{};
        ktest::ThreadGroup threads{[&] { long_spin.stop.store(true, std::memory_order_release); }};

        auto *const runner =
            threads.spawn("dl/long-runner", spin_until_stopped, &long_spin,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(40)),
                                                     to_sched_duration(Milliseconds(120))}});
        ASSERT_NONNULL(runner, "spawned long runner");
        runner->set_cpu_affinity_hard(CpuMask::of(remote));
        auto _ = runner->resume();

        auto const wait_limit = time::SteadyClock::now() + TIMEOUT;
        while (!long_spin.started.load(std::memory_order_acquire) &&
               time::SteadyClock::now() < wait_limit) {
            arch::spin_hint();
        }
        ASSERT_TRUE(long_spin.started.load(std::memory_order_acquire), "long runner active");

        auto const delta = SchedulerTestAccess::deadline_next_event_delta(remote);
        EXPECT_TRUE(delta.is_some() && *delta <= to_sched_duration(Milliseconds(40)),
                    "remote CPU arms preemption event within remaining deadline slice");

        auto *const later =
            threads.spawn("dl/later-wake", record_turn, &later_slot,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(240))}});
        ASSERT_NONNULL(later, "spawned later-deadline thread");
        later->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = later->resume();
        _ = Thread::Current::sleep_for(Milliseconds(4), task::Interruptible::No);
        EXPECT_EQ(later_slot.turn.load(std::memory_order_acquire), 0u,
                  "later finish_time does not preempt running earlier-deadline slice");

        auto *const urgent =
            threads.spawn("dl/urgent-wake", record_turn, &urgent_slot,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(8))}});
        ASSERT_NONNULL(urgent, "spawned urgent thread");
        urgent->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = urgent->resume();

        // Observe |urgent|'s completion directly rather than via join() before stopping |runner|,
        // because join() waits for remote's Normal DPC worker, which |runner| outranks.
        auto const preempt_limit = time::SteadyClock::now() + Milliseconds(20);
        while (urgent_slot.turn.load(std::memory_order_acquire) == 0u &&
               time::SteadyClock::now() < preempt_limit) {
            arch::spin_hint();
        }
        EXPECT_EQ(urgent_slot.turn.load(std::memory_order_acquire), 1u,
                  "earlier finish_time preempts 40 ms slice immediately");

        threads.finish();
        EXPECT_EQ(later_slot.turn.load(std::memory_order_acquire), 2u,
                  "later-deadline thread ran after runner yielded CPU");
    }

    KTEST(DeadlineSched, SliceExhaustionRollsPeriodForwardAndSharesCpuByCapacity) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to measure uninterrupted two-thread CBS rollover");
        }
        auto const here = Cpu::id();
        auto const remote = pick_test_cpu(here);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        SpinState heavy_spin{};
        SpinState light_spin{};
        ktest::ThreadGroup threads{[&] {
            heavy_spin.stop.store(true, std::memory_order_release);
            light_spin.stop.store(true, std::memory_order_release);
        }};

        auto *const heavy =
            threads.spawn("dl/rollover-4ms", spin_until_stopped, &heavy_spin,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(4)),
                                                     to_sched_duration(Milliseconds(12))}});
        auto *const light =
            threads.spawn("dl/rollover-2ms", spin_until_stopped, &light_spin,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(12))}});
        ASSERT_TRUE(heavy != nullptr && light != nullptr, "spawned rollover pair");

        heavy->set_cpu_affinity_hard(CpuMask::of(remote));
        light->set_cpu_affinity_hard(CpuMask::of(remote));
        auto _ = heavy->resume();
        _ = light->resume();

        auto const wait_limit = time::SteadyClock::now() + TIMEOUT;
        while ((!heavy_spin.started.load(std::memory_order_acquire) ||
                !light_spin.started.load(std::memory_order_acquire)) &&
               time::SteadyClock::now() < wait_limit) {
            arch::spin_hint();
        }
        ASSERT_TRUE(heavy_spin.started.load(std::memory_order_acquire) &&
                        light_spin.started.load(std::memory_order_acquire),
                    "both deadline spinners got turns via non-throttling period rollover");

        _ = Thread::Current::sleep_for(Milliseconds(80), task::Interruptible::No);

        // Both are still there: a joined thread is gone, and its account with it.
        auto const heavy_exec = SchedulerTestAccess::exec_runtime(*heavy);
        auto const light_exec = SchedulerTestAccess::exec_runtime(*light);
        threads.finish();

        EXPECT_GT(heavy_exec.raw(), to_sched_duration(Milliseconds(20)).raw(),
                  "4ms/12ms thread accumulated multi-period runtime");
        EXPECT_GT(light_exec.raw(), to_sched_duration(Milliseconds(10)).raw(),
                  "2ms/12ms thread accumulated multi-period runtime");
        EXPECT_GT(heavy_exec.raw(), light_exec.raw(),
                  "larger capacity reservation received more CPU time over shared periods");
    }

    KTEST(DeadlineSched, CbsWakeupPreservesSpentSliceAcrossShortSleepAndResetsAfterPeriod) {
        auto const here = Cpu::id();
        auto const target = pick_test_cpu(here);

        CbsWakeProbe probe{.capacity = to_sched_duration(Milliseconds(10))};
        ktest::ThreadGroup threads;
        auto *const worker = threads.spawn(
            "dl/cbs-wake", cbs_wake_routine, &probe,
            BaseProfile{DeadlineParams{probe.capacity, to_sched_duration(Milliseconds(80))}});
        ASSERT_NONNULL(worker, "spawned CBS wake worker");
        worker->set_cpu_affinity_hard(CpuMask::of(target));
        auto _ = worker->resume();

        threads.finish();

        EXPECT_EQ(probe.after_short_sleep_finish, probe.initial_finish,
                  "short sleep before CBS virtual time retains active period finish_time");
        EXPECT_LT(probe.after_short_sleep_slice.raw(), probe.capacity.raw() - 1'000'000,
                  "short sleep does not replenish spent capacity");
        EXPECT_GT(probe.after_long_sleep_finish.raw(), probe.initial_finish.raw(),
                  "sleeping past finish_time starts a new period");
        // Allow small runtime elapsed between wakeup and charge_cpu() read.
        EXPECT_GT(probe.after_long_sleep_slice.raw(), to_sched_duration(Milliseconds(8)).raw(),
                  "new period replenishes capacity");
    }

    KTEST(DeadlineSched, YieldForfeitsCurrentPeriodOnceAndBoundsFutureDrift) {
        auto const here = Cpu::id();
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        auto state = ustl::Box<YieldCase>::adopt(new (mm::ALLOC_KERNEL) YieldCase{});
        ASSERT_TRUE(state != nullptr, "allocated yield state");
        ktest::ThreadGroup threads;

        auto const rel_dl = to_sched_duration(Milliseconds(40));
        DeadlineParams const pair_params{to_sched_duration(Milliseconds(10)), rel_dl};
        auto *const leader = threads.spawn("dl/yield-leader", yield_leader_routine,
                                           state.as_ptr_mut(), BaseProfile{pair_params});
        auto *const peer = threads.spawn("dl/yield-peer", yield_peer_routine, state.as_ptr_mut(),
                                         BaseProfile{pair_params});
        ASSERT_TRUE(leader != nullptr && peer != nullptr, "spawned yield pair");

        leader->set_cpu_affinity_hard(CpuMask::of(here));
        peer->set_cpu_affinity_hard(CpuMask::of(here));
        {
            // Holding preemption off queues the peer here before the leader runs and yields to it.
            task::AutoPreemptDisabler const no_preemption;
            auto _ = leader->resume();
            _ = peer->resume();
        }

        threads.finish();

        EXPECT_EQ(state->peer_ran_at.load(std::memory_order_acquire), 1u,
                  "yield() pushes leader's deadline past peer so peer runs first");
        EXPECT_EQ(state->yielder_after_peer, 2u, "leader resumes after peer finishes");
        EXPECT_LE((state->finish_after_burst - state->clock_after_burst).raw(),
                  (rel_dl * i64{2}).raw(),
                  "32 consecutive yields advance finish_time by at most one future period");
    }
} // namespace
} // namespace ours
