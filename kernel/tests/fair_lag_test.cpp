/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Under Fair, a thread that leaves its CPU's queue and comes back is owed what it was owed when it
// left: its lag, how far the queue's mean virtual time is ahead of the thread's own. The thread is
// part of that mean once it is back, and moves it toward itself, so placing it at the mean less the
// lag it left with gives it only a part of that lag (placement_lag()).
//
//   FairLag.AThreadPlacedAgainIsOwedTheSame: every waiting thread of a CPU, of two weights, is
//   taken out of the queue and placed in it again under one hold of the run queue lock, with
//   nothing charged in between.
//
//   FairLag.AShortSleeperDoesNotWaitOutASlice: what it is for. A thread that sleeps and works a
//   little beside one that never stops uses far less than its half of the CPU, so it is owed
//   service nearly all the time and runs when it wakes. When a part of the lag was lost at every
//   wake it ran out in about nine of them, and the thread waited for the other's whole slice, over
//   and over.
//
// Why an in-kernel test: the queue is a CPU's, and the placement is made under its run queue lock.
#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/scheduler_common.hpp>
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
    using task::SchedDuration;
    using task::SchedulerTestAccess;
    using task::Thread;
    using time::SteadyClock;

    constexpr CpuNum WORKERS_CPU = 1;
    constexpr usize HEAVY_PRIORITY = task::DEFAULT_PRIORITY + 8;
    static_assert(HEAVY_PRIORITY <= task::HIGHEST_PRIORITY);

    constexpr usize MAX_SPINNERS = 4;
    constexpr auto JOIN_WITHIN = Seconds(20);

    /// Trials until one finds a thread owed enough for the loss of a part of it to show. A slice
    /// is 64 ms and the threads take turns, so the lags are tens of milliseconds after a few.
    constexpr usize TRIALS = 50;
    constexpr auto BETWEEN_TRIALS = Milliseconds(20);
    constexpr SchedDuration ENOUGH = task::to_sched_duration(Milliseconds(1));
    /// The mean and the lag placed with are each rounded down to a nanosecond, and the lag is read
    /// against the rounded mean.
    constexpr SchedDuration ROUNDING{4};

    constexpr usize WAKES = 60;
    constexpr auto NAP = Milliseconds(5);
    constexpr auto WORK = Microseconds(200);
    /// A wake this late waited for the other thread's slice, not for a timer.
    constexpr auto LATE = Duration(task::scheduling_period().raw() / 2);
    /// The thread starts with no lag and owes a little after its first work, so one wait is its
    /// due. A second is allowed for a machine that stood still.
    constexpr usize LATE_WAKES_ALLOWED = 2;

    struct Case {
        std::atomic<bool> stop{false};
        Thread *spinners[MAX_SPINNERS]{};
        usize num_spinners = 0;
        /// Written by the sleeper, read once it is joined.
        usize late_wakes = 0;
        Duration latest{0};
    };

    auto spinner_routine(void *const arg) -> i32 {
        auto const &c = *static_cast<Case const *>(arg);
        while (!c.stop.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    auto sleeper_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        for (usize i = 0; i < WAKES; ++i) {
            auto const due = SteadyClock::now() + NAP;
            auto _ = Thread::Current::sleep_for(NAP, task::Interruptible::No);
            auto const woke = SteadyClock::now();
            auto const late = Duration(woke - due);
            if (late > c.latest) {
                c.latest = late;
            }
            if (late > LATE) {
                c.late_wakes += 1;
            }
            while (SteadyClock::now() - woke < WORK) {
                arch::spin_hint();
            }
        }
        return 0;
    }

    auto start(char const *const name, Thread::StartRoutine const entry, Case &c,
               usize const priority) -> Thread * {
        auto *const thread = Thread::spawn(name, entry, &c, priority);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(WORKERS_CPU));
            auto _ = thread->resume();
        }
        return thread;
    }

    auto start_spinner(Case &c, usize const priority) -> bool {
        auto *const thread = start("fair-lag", spinner_routine, c, priority);
        if (thread == nullptr) {
            return false;
        }
        c.spinners[c.num_spinners] = thread;
        c.num_spinners += 1;
        return true;
    }

    auto join(Thread *const thread) -> bool {
        return thread->join(nullptr, time::Deadline::at(SteadyClock::now() + JOIN_WITHIN)) ==
               Status::Ok;
    }

    /// Lets the spinners go, joins them and frees |c|. False, leaking |c|, if one did not end.
    auto finish(Case *const c) -> bool {
        c->stop.store(true, std::memory_order_release);
        for (usize i = 0; i < c->num_spinners; ++i) {
            if (!join(c->spinners[i])) {
                return false;
            }
        }
        delete c;
        return true;
    }

    auto can_run() -> bool {
        return Cpu::num_online_cpus() >= 2 && Cpu::is_online(WORKERS_CPU);
    }

    KTEST(FairLag, AThreadPlacedAgainIsOwedTheSame) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no lag");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        auto started = true;
        for (auto const priority: {task::DEFAULT_PRIORITY, task::DEFAULT_PRIORITY,
                                   task::DEFAULT_PRIORITY, HEAVY_PRIORITY}) {
            started = started && start_spinner(*c, priority);
        }

        // Both signs have to be seen: a thread owed service and one that owes it.
        auto saw_owed = false;
        auto saw_owing = false;
        usize judged = 0;
        usize changed = 0;
        for (usize trial = 0; started && trial < TRIALS && !(saw_owed && saw_owing); ++trial) {
            auto _ = Thread::Current::sleep_for(BETWEEN_TRIALS, task::Interruptible::No);
            auto const placements = SchedulerTestAccess::place_waiting_again(WORKERS_CPU);
            for (usize i = 0; i < placements.count; ++i) {
                auto const before = placements.before[i];
                auto const after = placements.after[i];
                if (before.absolute() < ENOUGH) {
                    continue;
                }
                judged += 1;
                saw_owed = saw_owed || before > SchedDuration{0};
                saw_owing = saw_owing || before < SchedDuration{0};
                if ((after - before).absolute() > ROUNDING) {
                    changed += 1;
                    log::info("fairlag: owed {} ns, and {} ns once placed again", before.raw(),
                              after.raw());
                }
            }
        }
        log::info("fairlag: {} threads placed again, {} owed something else", judged, changed);

        auto const finished = finish(c);
        ASSERT_TRUE(started, "every spinner starts");
        EXPECT_TRUE(saw_owed, "a waiting thread was owed service");
        EXPECT_TRUE(saw_owing, "a waiting thread owed service");
        EXPECT_EQ(changed, usize{0}, "a thread placed again is owed what it was");
        ASSERT_TRUE(finished, "every spinner stops; leaking the case");
    }

    KTEST(FairLag, AShortSleeperDoesNotWaitOutASlice) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin runs a woken thread by its place in the queue");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        auto const spinning = start_spinner(*c, task::DEFAULT_PRIORITY);
        auto *const sleeper = start("fair-lag-nap", sleeper_routine, *c, task::DEFAULT_PRIORITY);
        if (sleeper != nullptr && !join(sleeper)) {
            c->stop.store(true, std::memory_order_release);
            FAIL("the sleeper ends; leaking the case");
        }
        auto const late_wakes = c->late_wakes;
        log::info("fairlag: {} of {} wakes over half a slice late, the latest {} us", late_wakes,
                  WAKES, c->latest.count() / 1000);

        auto const finished = finish(c);
        ASSERT_TRUE(spinning && sleeper != nullptr, "the threads start");
        EXPECT_LE(late_wakes, LATE_WAKES_ALLOWED, "a thread owed service runs when it wakes");
        ASSERT_TRUE(finished, "the spinner stops; leaking the case");
    }
} // namespace
} // namespace ours
