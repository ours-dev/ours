/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
// Thread::Current::yield_to(): the thread named runs next if it is queued on
// the caller's CPU, and the call is refused for any other thread. A thread of
// another CPU taken for one of this CPU's would be switched to while its own
// run queue still holds it.
//
// The calls are made by a driver confined to the last CPU, so that the boot
// CPU, which runs the test, is another one.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/semaphore.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/clock_source.hpp>

#include <atomic>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::Thread;

    constexpr auto SETTLE_WITHIN = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr usize NUM_SPINNERS = 2;

    /// The test's state, on the heap and freed once every thread is joined.
    struct State {
        CpuNum here = 0;
        CpuNum there = 0;

        std::atomic<bool> stop{false};
        std::atomic<usize> spinning{0};
        /// Never posted while a thread is meant to be waiting on it.
        sync::Semaphore gate;
        Thread *spinners[NUM_SPINNERS]{};

        /// The order in which the two queued threads ran, from 1.
        std::atomic<u32> turns{0};
        u32 first_queued_turn = 0;
        u32 named_turn = 0;

        Status self = Status::Ok;
        Status parked = Status::Ok;
        Status elsewhere[NUM_SPINNERS] = {Status::Ok, Status::Ok};
        Status queued_here = Status::BadState;
        bool spawned = true;
    };

    auto spawn_pinned(char const *name, Thread::StartRoutine const routine, void *const arg,
                      CpuNum const cpu) -> Thread * {
        auto *const thread = Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        }
        return thread;
    }

    auto spinner_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        state.spinning.fetch_add(1, std::memory_order_release);
        while (!state.stop.load(std::memory_order_acquire)) {
        }
        return 0;
    }

    auto waiting_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        auto _ = state.gate.wait();
        return 0;
    }

    auto first_queued_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        state.first_queued_turn = state.turns.fetch_add(1, std::memory_order_relaxed) + 1;
        return 0;
    }

    auto named_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        state.named_turn = state.turns.fetch_add(1, std::memory_order_relaxed) + 1;
        return 0;
    }

    /// Yields to the second of two threads queued here. Preemption is off from
    /// before they are made runnable, so that neither has run by the call.
    auto yield_to_queued(State &state) -> void {
        auto *const first =
            spawn_pinned("yield-to-first", first_queued_routine, &state, state.here);
        auto *const named = spawn_pinned("yield-to-named", named_routine, &state, state.here);
        state.spawned = state.spawned && first != nullptr && named != nullptr;
        if (first == nullptr || named == nullptr) {
            return;
        }
        {
            task::AutoPreemptDisabler const no_preemption;
            auto _ = first->resume();
            auto _ = named->resume();
            state.queued_here = Thread::Current::yield_to(named);
        }
        auto _ = first->join(nullptr, time::Deadline::infinite());
        auto _ = named->join(nullptr, time::Deadline::infinite());
    }

    auto driver_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        state.self = Thread::Current::yield_to(Thread::Current::get());

        auto *const waiter = spawn_pinned("yield-to-waiter", waiting_routine, &state, state.here);
        if (waiter == nullptr) {
            state.spawned = false;
        } else {
            auto _ = waiter->resume();
            while (!waiter->is_state_parked()) {
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            state.parked = Thread::Current::yield_to(waiter);
            state.gate.post();
            auto _ = waiter->join(nullptr, time::Deadline::infinite());
        }

        // Two spinners on the other CPU: one of them runs while the other is
        // queued there, whichever it is at the moment of each call.
        if (state.there != state.here) {
            for (usize i = 0; i < NUM_SPINNERS; ++i) {
                if (state.spinners[i] != nullptr) {
                    state.elsewhere[i] = Thread::Current::yield_to(state.spinners[i]);
                }
            }
        }

        yield_to_queued(state);
        return 0;
    }

    KTEST(YieldTo, RunsOnlyAThreadQueuedHere) {
        auto *const state = new (mm::ALLOC_KERNEL) State;
        ASSERT_TRUE(state != nullptr, "allocate the test state");

        auto const boot = time::ClockSource::Default::cpunum();
        state->here = boot;
        Cpu::online_mask().for_each([state](CpuNum const cpu) { state->here = cpu; });
        state->there = boot;

        if (state->here != boot) {
            for (usize i = 0; i < NUM_SPINNERS; ++i) {
                state->spinners[i] =
                    spawn_pinned("yield-to-spinner", spinner_routine, state, state->there);
                ASSERT_TRUE(state->spinners[i] != nullptr, "spawn a spinner");
                auto _ = state->spinners[i]->resume();
            }
            auto const deadline = time::SteadyClock::now() + SETTLE_WITHIN;
            while (state->spinning.load(std::memory_order_acquire) < NUM_SPINNERS &&
                   time::SteadyClock::now() < deadline) {
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
        }

        auto *const driver = spawn_pinned("yield-to-driver", driver_routine, state, state->here);
        ASSERT_TRUE(driver != nullptr, "spawn the driver");
        auto _ = driver->resume();
        auto const joined =
            driver->join(nullptr, time::Deadline::at(time::SteadyClock::now() + SETTLE_WITHIN)) ==
            Status::Ok;
        state->stop.store(true, std::memory_order_release);
        for (auto *const spinner: state->spinners) {
            if (spinner != nullptr) {
                auto _ = spinner->join(nullptr, time::Deadline::infinite());
            }
        }
        // A driver that did not end still uses the state, which is then leaked.
        ASSERT_TRUE(joined, "the driver ends in time");

        EXPECT_TRUE(state->spawned, "every thread was made");
        EXPECT_EQ(Status::BadState, state->self, "the caller is not queued");
        EXPECT_EQ(Status::BadState, state->parked, "a parked thread is not queued");
        if (state->there != state->here) {
            for (auto const status: state->elsewhere) {
                EXPECT_EQ(Status::BadState, status, "a thread of another CPU is refused");
            }
        }
        EXPECT_EQ(Status::Ok, state->queued_here, "a thread queued here is accepted");
        EXPECT_EQ(1u, state->named_turn, "the thread named runs next");
        EXPECT_EQ(2u, state->first_queued_turn, "the other queued thread runs after it");
        delete state;
    }
} // namespace
} // namespace ours
