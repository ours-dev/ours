/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Under Fair, a pick is among the threads that wait and the one that runs: of those that are owed
// service, the one with the earliest virtual deadline has the CPU. A wakeup makes the CPU pick
// again, so it takes the CPU from the running thread only if the running thread loses.
//
// Each trial has two threads that never stop share a CPU. They take turns of a whole request, so
// one of them is owed half a request when its turn starts, and its deadline is a whole one ahead. A
// new thread is then woken there. It starts at the queue's mean, where it is owed nothing and owes
// nothing, so it may run, with a deadline a request of its own ahead of the mean.
//
//   FairPick.TheRunningThreadKeepsTheCpuFromALaterDeadline: a new thread of the same weight has the
//   later deadline. The running thread goes on, and no switch is made.
//
//   FairPick.AThreadThatWaitsRunsOnceTheRunningOneOwes: that thread then waits until the running
//   one has had what it was owed, and not for the rest of its request, though nothing happens on
//   the CPU at that moment. The CPU picks again then, and not over and over until then.
//
//   FairPick.AnEarlierDeadlineTakesTheCpu: a heavier new thread has a shorter request, so its
//   deadline is the earlier one, and it runs at once.
//
//   FairPick.AYieldGivesTheCpuUp: the running thread, still owed the most, yields. The thread that
//   waits runs at once: a thread that yields does not compete with the others.
//
// Why an in-kernel test: the queue is a CPU's, and the virtual times are read under its run queue
// lock.
#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer_queue.hpp>

#include <algorithm>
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

    constexpr usize SPINNERS = 2;
    constexpr usize TRIALS = 6;
    constexpr auto JOIN_WITHIN = Seconds(20);

    constexpr auto BETWEEN_SAMPLES = Milliseconds(1);
    /// Many turns of a slice each. A turn whose thread is owed enough comes every other one.
    constexpr usize SAMPLES_FOR_A_TURN = 2000;

    /// What a request comes to in the virtual time of the threads that never stop.
    constexpr SchedDuration REQUEST = task::to_virtual_time(
        SchedulerTestAccess::LONG_SLICE, task::priority_to_weight(task::DEFAULT_PRIORITY));
    /// The running thread is owed half a request at the start of its turn. The least is far more
    /// than a trial's steps take, and with the most it owes well before its request is over.
    constexpr SchedDuration OWED_AT_LEAST = REQUEST / 3;
    constexpr SchedDuration OWED_AT_MOST = REQUEST * 11 / 20;

    /// For the woken thread's CPU to have picked again.
    constexpr auto PICKED = Milliseconds(2);
    /// Far more than a wakeup or a timer's latency, far less than what the running thread is owed.
    constexpr auto AT_ONCE = Milliseconds(4);
    /// One when the running thread owes, a few more when the new thread runs and ends.
    constexpr u64 MAX_PICKS = 8;
    /// How many trials a machine that stood still may spoil.
    constexpr usize SPOILT_TRIALS_ALLOWED = 1;

    struct Case {
        std::atomic<bool> stop{false};
        /// The next thread to see it yields once.
        std::atomic<bool> yield{false};
        Thread *spinners[SPINNERS]{};
        usize num_spinners = 0;
        /// When the trial's new thread first ran, zero before that.
        std::atomic<i64> newcomer_ran_at{0};
    };

    auto now_ns() -> i64 {
        return SteadyClock::now().time_since_epoch().count();
    }

    auto spinner_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        while (!c.stop.load(std::memory_order_acquire)) {
            if (c.yield.load(std::memory_order_acquire) &&
                c.yield.exchange(false, std::memory_order_acq_rel)) {
                Thread::Current::yield();
            }
            arch::spin_hint();
        }
        return 0;
    }

    auto newcomer_routine(void *const arg) -> i32 {
        static_cast<Case *>(arg)->newcomer_ran_at.store(now_ns(), std::memory_order_release);
        return 0;
    }

    auto spin_for(Duration const duration) -> void {
        auto const until = SteadyClock::now() + duration;
        while (SteadyClock::now() < until) {
            arch::spin_hint();
        }
    }

    auto spawn_pinned(char const *const name, Thread::StartRoutine const entry, Case &c,
                      usize const priority) -> Thread * {
        auto *const thread = Thread::spawn(name, entry, &c, priority);
        if (thread != nullptr) {
            SchedulerTestAccess::set_slice(*thread, SchedulerTestAccess::LONG_SLICE);
            thread->set_cpu_affinity_hard(CpuMask::of(WORKERS_CPU));
        }
        return thread;
    }

    auto join(Thread *const thread) -> bool {
        return thread->join(nullptr, time::Deadline::at(SteadyClock::now() + JOIN_WITHIN)) ==
               Status::Ok;
    }

    /// The case with its spinners running, or null.
    auto start() -> Case * {
        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        while (c != nullptr && c->num_spinners < SPINNERS) {
            auto *const spinner =
                spawn_pinned("fair-pick", spinner_routine, *c, task::DEFAULT_PRIORITY);
            if (spinner == nullptr) {
                break;
            }
            c->spinners[c->num_spinners] = spinner;
            c->num_spinners += 1;
            auto _ = spinner->resume();
        }
        return c;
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

    /// Waits for a turn to start whose thread is owed what a trial needs. |thread| is null if none came.
    auto wait_for_a_turn() -> SchedulerTestAccess::Running {
        auto last = SchedulerTestAccess::running(WORKERS_CPU);
        for (usize sample = 0; sample < SAMPLES_FOR_A_TURN; ++sample) {
            auto _ = Thread::Current::sleep_for(BETWEEN_SAMPLES, task::Interruptible::No);
            auto const now = SchedulerTestAccess::running(WORKERS_CPU);
            if (now.thread != nullptr && now.switches != last.switches &&
                now.lag >= OWED_AT_LEAST && now.lag <= OWED_AT_MOST) {
                return now;
            }
            last = now;
        }
        return {};
    }

    enum class Newcomer {
        SameWeight,
        Heavier,
    };

    struct Trial {
        bool started = false;
        /// The new thread ended and was joined.
        bool finished = false;
        /// Two milliseconds after the wakeup the thread that ran then runs, without a switch, and
        /// the new thread waits although it is owed service, behind a later deadline.
        bool kept = false;
        /// From the wakeup, or from the yield if there was one, to the new thread's first run.
        Duration waited{0};
        /// The same, by the arithmetic: until the running thread has had what it is owed, and until
        /// its request is over.
        Duration until_it_owes{0};
        Duration until_request_ends{0};
        /// How many times the CPU picked while the new thread waited, and until it was joined.
        u64 picks = 0;
    };

    /// Wakes a new thread at the start of a turn, and has the running thread yield afterwards if
    /// |yields|.
    auto run_trial(Case &c, Newcomer const kind, bool const yields) -> Trial {
        Trial trial;
        auto priority = task::DEFAULT_PRIORITY;
        if (kind == Newcomer::Heavier) {
            priority = HEAVY_PRIORITY;
        }
        auto *const newcomer = spawn_pinned("fair-newcomer", newcomer_routine, c, priority);
        if (newcomer == nullptr) {
            return trial;
        }
        c.newcomer_ran_at.store(0, std::memory_order_release);
        auto const before = wait_for_a_turn();
        trial.started = before.thread != nullptr;

        auto from = now_ns();
        auto _ = newcomer->resume();
        spin_for(PICKED);

        // The wakeup charged the running thread, so what it is owed is as of then.
        auto const after = SchedulerTestAccess::running(WORKERS_CPU);
        auto const waiting = SchedulerTestAccess::waiting_requests(WORKERS_CPU);
        for (usize i = 0; i < waiting.count; ++i) {
            auto const &entry = waiting.entries[i];
            if (entry.thread == newcomer && after.thread == before.thread &&
                after.switches == before.switches) {
                trial.kept = entry.lag >= SchedDuration{0} && entry.deadline > after.deadline;
            }
        }
        if (after.thread != nullptr && after.total_weight > after.weight) {
            // The mean follows the running thread at its share of the weights, so the distance
            // between them closes at the share of the others.
            auto const lag = task::WeightedTime(after.lag) * after.total_weight /
                             (after.total_weight - after.weight);
            trial.until_it_owes =
                Duration(task::to_real_time(SchedDuration(lag.ceiling()), after.weight).raw());
            trial.until_request_ends =
                Duration(task::to_real_time(after.request_left, after.weight).raw());
        }

        if (yields) {
            from = now_ns();
            c.yield.store(true, std::memory_order_release);
        }
        auto const picks_before = time::TimerQueue::num_preemption_deadline_sets(WORKERS_CPU);
        trial.finished = join(newcomer);
        trial.picks = time::TimerQueue::num_preemption_deadline_sets(WORKERS_CPU) - picks_before;
        trial.waited = Duration(c.newcomer_ran_at.load(std::memory_order_acquire) - from);
        return trial;
    }

    /// Runs TRIALS trials and shows each to |judge|, which answers whether it went as it should.
    /// How many did not: all of them if the case could not be run.
    template <typename Judge>
    auto run_trials(Newcomer const kind, bool const yields, Judge &&judge) -> usize {
        auto *const c = start();
        auto wrong = TRIALS;
        auto finished = true;
        if (c != nullptr && c->num_spinners == SPINNERS) {
            for (usize i = 0; i < TRIALS && finished; ++i) {
                auto const trial = run_trial(*c, kind, yields);
                finished = trial.finished;
                auto const right = trial.started && trial.finished && judge(trial);
                if (right) {
                    --wrong;
                }
                log::info("fairpick: kept {}, ran after {} us and {} picks, the running thread "
                          "owes after {} us "
                          "and ends its request after {} us",
                          trial.kept, trial.waited.count() / 1000, trial.picks,
                          trial.until_it_owes.count() / 1000,
                          trial.until_request_ends.count() / 1000);
            }
        }
        // A thread that did not end still uses the case.
        if (c != nullptr && finished) {
            auto _ = finish(c);
        }
        return wrong;
    }

    auto can_run() -> bool {
        return Cpu::num_online_cpus() >= 2 && Cpu::is_online(WORKERS_CPU);
    }

    KTEST(FairPick, TheRunningThreadKeepsTheCpuFromALaterDeadline) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin has no virtual deadline");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        auto const wrong =
            run_trials(Newcomer::SameWeight, false, [](Trial const &trial) { return trial.kept; });
        EXPECT_LE(wrong, SPOILT_TRIALS_ALLOWED,
                  "a wakeup takes the CPU only for an earlier deadline");
    }

    KTEST(FairPick, AThreadThatWaitsRunsOnceTheRunningOneOwes) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no lag");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        auto const wrong = run_trials(Newcomer::SameWeight, false, [](Trial const &trial) {
            return trial.kept && trial.until_it_owes + AT_ONCE < trial.until_request_ends &&
                   trial.waited + AT_ONCE > trial.until_it_owes &&
                   trial.waited < trial.until_it_owes + AT_ONCE && trial.picks <= MAX_PICKS;
        });
        EXPECT_LE(wrong, SPOILT_TRIALS_ALLOWED,
                  "the CPU picks again when the running thread has had what it was owed");
    }

    KTEST(FairPick, AnEarlierDeadlineTakesTheCpu) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin has no virtual deadline");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        auto const wrong = run_trials(Newcomer::Heavier, false,
                                      [](Trial const &trial) { return trial.waited < AT_ONCE; });
        EXPECT_LE(wrong, SPOILT_TRIALS_ALLOWED, "an earlier deadline takes the CPU at the wakeup");
    }

    KTEST(FairPick, AYieldGivesTheCpuUp) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: under round-robin a yield is a rotation");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        auto const wrong = run_trials(Newcomer::SameWeight, true, [](Trial const &trial) {
            return trial.kept && trial.waited < AT_ONCE;
        });
        EXPECT_LE(wrong, SPOILT_TRIALS_ALLOWED,
                  "a thread that yields does not compete with one that is owed service");
    }
} // namespace
} // namespace ours
