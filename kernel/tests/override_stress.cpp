/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// OverrideStress.NoDeadlockWhileTheTargetsSwitch: change the base profile of
// two threads over and over, from another CPU, while those two hand their CPU
// to each other as fast as they can, and check the changing never wedges.
//
// It exists for one bug class: two paths that take the same two locks in
// opposite orders. Changing a thread's profile holds the thread's PI lock and
// then takes the run queue lock of the CPU the thread is on, to put it back in
// the queue at its new weight (Scheduler::on_thread_base_profile_overrided()).
// A reschedule holds the run queue lock and then takes the PI lock of the
// thread it switches to (Scheduler::switch_context()). If the profile of the
// thread that is about to be switched to is being changed, each waits for the
// lock the other holds, with interrupts off on both CPUs, and neither ever
// comes back.
//
// Two threads pinned to one CPU (the victim) call yield() in a loop, so every
// pass of the loop is a reschedule whose next thread is the other one. A third
// thread on another CPU (the driver) alternates between them, giving each a
// new priority, so that it is the thread waiting in the queue, the one the
// victim is about to pick, whose PI lock it takes. The verdict is that the
// driver finishes all its changes; a stall of its progress is the deadlock.
//
// The test itself runs pinned to the first CPU, and the two others are the
// ones that wedge. It watches by spinning, not by sleeping. It was first put
// on a third CPU and told to sleep between looks, and never saw the stall: a
// wedged CPU holds its run queue lock, and every other CPU that goes idle
// looks for work to steal on it, with interrupts off, and waits for that lock
// too, so a test that slept let its own CPU idle and wedged with the rest.
// A CPU that always has the test to run never goes looking. The test leaves
// the wedged CPUs, and the state they hold, as they are when it fails, and
// stays pinned, so that the tests after it do not run on one that does not
// answer.
//
// Why an in-kernel test: the two orders are in the scheduler and the thread,
// and a host test cannot reach a second CPU's reschedule.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::Thread;

    /// How many profiles the driver changes. Each change is a few microseconds
    /// when nothing waits, and the deadlock, which needs the change to meet a
    /// reschedule of the victim, shows within the first few thousand.
    constexpr usize OVERRIDES = 50'000;

    /// A priority change that is a real change of weight (1.225^16 apart),
    /// not a rewrite of the same value.
    constexpr usize LOW_PRIORITY = 8;
    constexpr usize HIGH_PRIORITY = 24;
    constexpr usize PRIORITIES[] = {LOW_PRIORITY, HIGH_PRIORITY};

    /// No progress for this long is a deadlock. A change takes microseconds
    /// even on the emulator, and the test thread's own wake-up, a timer, is on
    /// a CPU nothing here holds.
    constexpr auto STALLED_FOR = Seconds(3);
    constexpr auto POLL_INTERVAL = Milliseconds(10);
    /// The most the whole run may take, whether it moves or not.
    constexpr auto GIVE_UP_AFTER = Seconds(60);
    /// For the two yielders to see the stop flag and finish.
    constexpr auto STOP_WITHIN = Seconds(10);

    struct StressState {
        /// Set by the test once the driver has finished, and read by the
        /// yielders.
        std::atomic<bool> stop{false};
        /// The driver's progress: how many changes it has made.
        std::atomic<usize> overrides{0};
        /// How many threads are done with this state. The test frees it only
        /// once all three have said so.
        std::atomic<usize> finished{0};
        /// How many times each yielder came back from yield(): a check that the
        /// two ran, and so that the changes met reschedules.
        std::atomic<u64> switches[2]{};
        /// Written before the driver starts and never after.
        Thread *targets[2]{};
    };

    struct Yielder {
        StressState *state;
        usize index;
    };

    auto yield_routine(void *const arg) -> i32 {
        auto const &yielder = *static_cast<Yielder const *>(arg);
        auto &state = *yielder.state;
        while (!state.stop.load(std::memory_order_acquire)) {
            Thread::Current::yield();
            state.switches[yielder.index].fetch_add(1, std::memory_order_relaxed);
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto driver_routine(void *const arg) -> i32 {
        auto &state = *static_cast<StressState *>(arg);
        for (usize i = 0; i < OVERRIDES; ++i) {
            // The two threads in turn, each given the other priority than the
            // time before, so the one changed is the one waiting in the queue
            // about as often as the one that is running.
            auto *const target = state.targets[i % 2];
            auto const priority = PRIORITIES[(i / 2) % 2];
            target->override_base_profile(task::BaseProfile(static_cast<i32>(priority)));
            state.overrides.store(i + 1, std::memory_order_release);
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    /// Starts |routine| pinned to |cpu|, detached. Null if it could not be made.
    [[nodiscard]]
    auto start_on(CpuNum const cpu, char const *const name, Thread::StartRoutine const routine,
                  void *const arg) -> Thread * {
        auto *const thread = Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            return nullptr;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        // detach() and resume() separately: detach_and_resume() is declared
        // but has no definition yet.
        auto _ = thread->detach();
        auto _ = thread->resume();
        return thread;
    }

    KTEST(OverrideStress, NoDeadlockWhileTheTargetsSwitch) {
        CpuNum cpus[3];
        usize found = 0;
        Cpu::online_mask().for_each([&cpus, &found](CpuNum const cpu) {
            if (found < 3) {
                cpus[found++] = cpu;
            }
        });
        if (found < 3) {
            KTEST_SKIP("needs three online CPUs: the driver's, the victim's and the test's");
        }
        // The test on the first CPU, and the two that may wedge on the
        // others.
        auto const test_cpu = cpus[0];
        auto const driver_cpu = cpus[1];
        auto const victim_cpu = cpus[2];

        // Heap, not the stack: on the failure path the wedged threads still
        // point at it after the test returns, so it is leaked, not popped.
        auto *const state = new (mm::ALLOC_KERNEL) StressState{};
        auto *const yielders = new (mm::ALLOC_KERNEL) Yielder[2]{{nullptr, 0}, {nullptr, 1}};
        ASSERT_NONNULL(state, "allocate the stress state");
        ASSERT_NONNULL(yielders, "allocate the yielders' arguments");
        yielders[0].state = state;
        yielders[1].state = state;

        // Off the two CPUs that may wedge. The thread moves at its next
        // reschedule, which the sleep is. Left pinned if the test fails.
        Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(test_cpu));
        auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);

        auto const started = time::SteadyClock::now();
        for (usize i = 0; i < 2; ++i) {
            state->targets[i] =
                start_on(victim_cpu, "override-stress/yield", yield_routine, &yielders[i]);
            ASSERT_NONNULL(state->targets[i], "spawn yielder {}", i);
        }
        auto *const driver = start_on(driver_cpu, "override-stress/driver", driver_routine, state);
        ASSERT_NONNULL(driver, "spawn the driver");

        auto last_overrides = usize{0};
        auto last_moved = started;
        while (state->finished.load(std::memory_order_acquire) < 1) {
            // Spinning, not sleeping: see the note at the top.
            arch::spin_hint();
            auto const now = time::SteadyClock::now();
            auto const done = state->overrides.load(std::memory_order_acquire);
            if (done != last_overrides) {
                last_overrides = done;
                last_moved = now;
            }
            if (now - last_moved > STALLED_FOR || now - started > GIVE_UP_AFTER) {
                log::error("overridestress: STUCK -- the driver made {} of {} changes in {} ms, "
                           "and has been still for {} ms; the yielders came back {} and {} times",
                           done, OVERRIDES, duration_cast<Milliseconds>(now - started).count(),
                           duration_cast<Milliseconds>(now - last_moved).count(),
                           state->switches[0].load(std::memory_order_relaxed),
                           state->switches[1].load(std::memory_order_relaxed));
                FAIL("the driver finishes its changes; leaking the state");
            }
        }
        auto const elapsed = time::SteadyClock::now() - started;

        state->stop.store(true, std::memory_order_release);
        auto const stop_by = time::SteadyClock::now() + STOP_WITHIN;
        while (state->finished.load(std::memory_order_acquire) < 3 &&
               time::SteadyClock::now() < stop_by) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        if (state->finished.load(std::memory_order_acquire) < 3) {
            FAIL("both yielders finish once told to stop; leaking the state");
        }

        auto const first = state->switches[0].load(std::memory_order_relaxed);
        auto const second = state->switches[1].load(std::memory_order_relaxed);
        auto const done = state->overrides.load(std::memory_order_relaxed);
        delete[] yielders;
        delete state;
        Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());

        EXPECT_EQ(done, OVERRIDES, "every change was made");
        EXPECT_TRUE(first > 0 && second > 0, "both yielders ran, so the changes met reschedules");
        log::info("overridestress: {} changes in {} ms, the yielders came back {} and {} times",
                  done, duration_cast<Milliseconds>(elapsed).count(), first, second);
    }
} // namespace
} // namespace ours
