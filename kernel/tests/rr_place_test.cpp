/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Under round-robin, a thread the scheduler takes out of its CPU's queue only
// to place it again goes back where it stood in the FIFO, not to the back. The
// scheduler does that for a change of the thread's profile
// (Scheduler::Pi::common()), under one hold of the run queue lock, with
// DequeueOptions::Save and EnqueueOptions::Restore. Before the FIFO kept the
// order of its stamps of arrival (RrRunQueue::restore()), a boost by priority
// inheritance sent a waiting owner behind every thread that waited.
//
// Four threads spin on one CPU, so one runs and three wait their turn. The
// tests read the queue under that CPU's run queue lock. A switch reorders the
// queue as well, so a trial in which the CPU's count of switches moved where
// it should not have is thrown away and made again.
//
// Why an in-kernel test: the queue is a CPU's, and the change is the
// scheduler's, under that CPU's run queue lock.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::SchedulerTestAccess;
    using task::Thread;

    constexpr CpuNum SPINNERS_CPU = 1;
    /// Where the test thread runs while a test holds a spinner's PI lock: not
    /// the spinners' CPU, whose reschedule it waits for.
    constexpr CpuNum TEST_CPU = 0;
    constexpr usize NUM_SPINNERS = 4;
    /// Trials until one sees the queue hold still where it should: a trial is
    /// well under one of the spinners' slices, so the first nearly always does.
    constexpr usize TRIALS = 20;
    constexpr usize RAISED_PRIORITY = task::DEFAULT_PRIORITY + 8;
    static_assert(RAISED_PRIORITY <= task::HIGHEST_PRIORITY);

    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto STUCK_AFTER = Seconds(20);

    struct Spinner {
        Thread *thread = nullptr;
        std::atomic<bool> ran{false};
        std::atomic<bool> stop{false};
        std::atomic<bool> done{false};
    };

    struct PlaceCase {
        Spinner spinner[NUM_SPINNERS];
    };

    auto spinner_routine(void *arg) -> i32 {
        auto &spinner = *static_cast<Spinner *>(arg);
        spinner.ran.store(true, std::memory_order_release);
        while (!spinner.stop.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        // Once the test sees |done| it may free |spinner|, so nothing after
        // this store reads it.
        spinner.done.store(true, std::memory_order_release);
        return 0;
    }

    auto until(std::atomic<bool> const &flag) -> bool {
        auto const give_up = time::SteadyClock::now() + STUCK_AFTER;
        while (!flag.load(std::memory_order_acquire)) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// Lets every spinner go, before a check fails and leaks the case, so
    /// that none is left spinning on its CPU for the rest of the boot.
    auto stop_spinners(PlaceCase &c) -> void {
        for (auto &spinner: c.spinner) {
            spinner.stop.store(true, std::memory_order_release);
        }
    }

    /// Starts the spinners of |c| on the spinners' CPU and waits until each
    /// has run. False, with them let go, if one did not start.
    auto start_spinners(PlaceCase &c) -> bool {
        for (auto &spinner: c.spinner) {
            spinner.thread =
                Thread::spawn("rr-place", spinner_routine, &spinner, task::DEFAULT_PRIORITY);
            if (spinner.thread == nullptr) {
                stop_spinners(c);
                return false;
            }
            SchedulerTestAccess::set_slice(*spinner.thread, SchedulerTestAccess::LONG_SLICE);
            spinner.thread->set_cpu_affinity_hard(CpuMask::of(SPINNERS_CPU));
            auto _ = spinner.thread->detach();
            auto _ = spinner.thread->resume();
        }
        for (auto const &spinner: c.spinner) {
            if (!until(spinner.ran)) {
                stop_spinners(c);
                return false;
            }
        }
        return true;
    }

    /// Stops the spinners and waits until each has, then frees the case.
    /// False, leaking the case, if one did not stop.
    auto finish(PlaceCase *const c) -> bool {
        stop_spinners(*c);
        for (auto const &spinner: c->spinner) {
            if (!until(spinner.done)) {
                return false;
            }
        }
        delete c;
        return true;
    }

    /// The spinners of |c| among the threads of |shot|, in the queue's order.
    struct Order {
        Thread *thread[NUM_SPINNERS]{};
        usize count = 0;
    };

    auto spinners_in(PlaceCase const &c, SchedulerTestAccess::Snapshot const &shot) -> Order {
        Order order;
        for (usize i = 0; i < shot.num_queued; ++i) {
            for (auto const &spinner: c.spinner) {
                if (shot.queued[i] == spinner.thread && order.count < NUM_SPINNERS) {
                    order.thread[order.count] = spinner.thread;
                    order.count += 1;
                }
            }
        }
        return order;
    }

    auto same(Order const &a, Order const &b) -> bool {
        if (a.count != b.count) {
            return false;
        }
        for (usize i = 0; i < a.count; ++i) {
            if (a.thread[i] != b.thread[i]) {
                return false;
            }
        }
        return true;
    }

    /// The test thread kept on one CPU for a scope.
    class Pinned {
      public:
        explicit Pinned(CpuNum const cpu) {
            Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(cpu));
            // The thread moves at its next reschedule, which the sleep is.
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        ~Pinned() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        }

        Pinned(Pinned const &) = delete;
        auto operator=(Pinned const &) -> Pinned & = delete;
    };

    auto can_run() -> bool {
        return Cpu::num_online_cpus() >= 2 && Cpu::is_online(SPINNERS_CPU) &&
               Cpu::is_online(TEST_CPU);
    }

    /// The head of the queue has its profile changed, and is still the head.
    KTEST(RrPlace, ARePlacedThreadKeepsItsPlace) {
        if constexpr (SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("round-robin only: Fair places a thread by its own measure");
        }
        if (!can_run()) {
            KTEST_SKIP("needs the spinners' CPU and the test's online");
        }

        auto *const c = new (mm::ALLOC_KERNEL) PlaceCase{};
        ASSERT_NONNULL(c, "allocate the case");
        if (!start_spinners(*c)) {
            FAIL("every spinner starts and runs; leaking the case");
        }

        auto judged = false;
        auto kept = false;
        for (usize trial = 0; trial < TRIALS && !judged; ++trial) {
            auto const before = SchedulerTestAccess::snapshot(SPINNERS_CPU);
            auto const order_before = spinners_in(*c, before);
            if (order_before.count < 2) {
                // Nothing to keep the place of: a thread alone at the head is
                // at the back as well.
                continue;
            }

            auto priority = task::DEFAULT_PRIORITY;
            if (trial % 2 == 0) {
                priority = RAISED_PRIORITY;
            }
            order_before.thread[0]->override_base_profile(
                task::BaseProfile(static_cast<i32>(priority)));

            auto const after = SchedulerTestAccess::snapshot(SPINNERS_CPU);
            auto const order_after = spinners_in(*c, after);
            // A switch reorders the queue; a reschedule of that CPU that is
            // between taking the head out and putting it back hides it, and
            // has not counted its switch yet. Neither is this trial's to judge.
            if (after.switches != before.switches || order_after.count != order_before.count) {
                continue;
            }
            judged = true;
            kept = same(order_before, order_after);
            auto outcome = "moved";
            if (kept) {
                outcome = "kept its place";
            }
            log::info("rrplace: trial {}: {} spinners waiting, the head {}", trial,
                      order_before.count, outcome);
        }

        EXPECT_TRUE(judged, "a trial saw the queue hold still between its two readings");
        EXPECT_TRUE(kept, "the head of the queue is still at the head after its profile changed");

        if (!finish(c)) {
            FAIL("every spinner stops; leaking the case");
        }
    }
} // namespace
} // namespace ours
