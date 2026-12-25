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
//   the CPU at that moment. The CPU's timer is set for it, and the CPU picks again when the timer
//   goes off, and not over and over until then. How late the timer goes off is the machine's
//   doing, and an emulated one is late by several milliseconds, so it is not judged. Nor is a
//   trial in which the running thread owes only as its request ends: the machine stood still as the
//   two threads started, and the timer could be set for either.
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
#include <type_traits>

#include "scheduler_test_access.hpp"
#include "timer_queue_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <ustl/option.hpp>

namespace ours {
namespace {
    using task::SchedDuration;
    using task::SchedulerTestAccess;
    using task::Thread;
    using time::SteadyClock;
    using time::TimerQueue;
    using time::TimerQueueTestAccess;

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

    /// For the new thread to have run and ended, if the CPU picked it.
    constexpr auto PICKED = Milliseconds(2);
    /// Far more than a wakeup or a switch takes, far less than what the running thread is owed.
    constexpr auto AT_ONCE = Milliseconds(4);
    /// One when the running thread owes, a few more when the new thread runs and ends.
    constexpr u64 MAX_PICKS = 8;
    /// How many trials a machine that stood still may spoil.
    constexpr usize SPOILT_TRIALS_ALLOWED = 1;
    /// How many trials are run at most to have TRIALS of them fit to be judged.
    constexpr usize ATTEMPTS = 2 * TRIALS;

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
        /// No new thread uses the case any more: it ended and was joined, or there was none.
        bool finished = true;
        /// Two milliseconds after the pick for the wakeup the thread that ran then runs, without a
        /// switch, and the new thread waits although it is owed service, behind a later deadline.
        bool kept = false;
        /// From the wakeup, or from the yield if there was one, to the new thread's first run.
        Duration waited{0};
        /// From the wakeup to the moment the CPU's timer is set for.
        Duration until_timer{0};
        /// From the wakeup to the look at the running thread, below.
        Duration until_look{0};
        /// By the arithmetic, how long until the running thread has had what it is owed, and until
        /// its request is over. Both count from when it was last charged, which is at some moment
        /// between the wakeup and the look: a machine that stands still puts it off.
        Duration until_it_owes{0};
        Duration until_request_ends{0};
        /// How long before the new thread ran the timer went off, if it did.
        ustl::Option<Duration> since_timer;
        /// How many times the CPU picked while the new thread waited, and until it was joined.
        u64 picks = 0;

        /// Whether the running thread owes well before its request is over, so that a timer set for
        /// the one cannot be taken for a timer set for the other.
        [[nodiscard]]
        auto owes_well_before_the_end() const -> bool {
            return until_it_owes + AT_ONCE < until_request_ends;
        }

        /// Whether the CPU's timer is set for the moment the running thread owes.
        [[nodiscard]]
        auto is_timer_set_for_it() const -> bool {
            return until_timer + AT_ONCE > until_it_owes &&
                   until_timer < until_look + until_it_owes + AT_ONCE;
        }
    };

    enum class Verdict {
        Right,
        Wrong,
        /// It did not start as the test needs, and says nothing. Another is run in its place.
        Unfit,
    };

    constexpr auto right_if(bool const right) -> Verdict {
        if (right) {
            return Verdict::Right;
        }
        return Verdict::Wrong;
    }

    /// Waits until the CPU has picked since |picks|, the count then, for JOIN_WITHIN at most.
    auto wait_for_a_pick(u64 const picks) -> void {
        auto const give_up = SteadyClock::now() + JOIN_WITHIN;
        while (TimerQueue::num_preemption_deadline_sets(WORKERS_CPU) == picks &&
               SteadyClock::now() < give_up) {
            arch::spin_hint();
        }
    }

    /// Follows the CPU's timer until the new thread has run, for JOIN_WITHIN at most.
    ///
    /// Returns: how long before that the timer went off. None if it did not, or if the new thread
    /// did not run.
    auto watch_the_timer(Case const &c) -> ustl::Option<Duration> {
        auto const give_up = SteadyClock::now() + JOIN_WITHIN;
        auto passed = TimerQueue::num_preemption_deadlines_passed(WORKERS_CPU);
        ustl::Option<i64> went_off_at;
        while (SteadyClock::now() < give_up) {
            auto const ran_at = c.newcomer_ran_at.load(std::memory_order_acquire);
            // Read after |ran_at|, so that the one that let the new thread run is not missed.
            auto const now_passed = TimerQueue::num_preemption_deadlines_passed(WORKERS_CPU);
            if (now_passed != passed) {
                passed = now_passed;
                went_off_at = now_ns();
            }
            if (ran_at != 0) {
                return went_off_at.map(
                    [ran_at](i64 const at) noexcept { return Duration(ran_at - at); });
            }
            arch::spin_hint();
        }
        return {};
    }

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

        auto const picks_before_wakeup = TimerQueue::num_preemption_deadline_sets(WORKERS_CPU);
        auto from = now_ns();
        auto _ = newcomer->resume();
        // An emulated CPU may stand still for longer than PICKED before it acts on the wakeup.
        wait_for_a_pick(picks_before_wakeup);
        spin_for(PICKED);

        // The wakeup charged the running thread, so what it is owed is as of then.
        auto const after = SchedulerTestAccess::running(WORKERS_CPU);
        trial.until_timer =
            Duration(TimerQueueTestAccess::preemption_deadline(WORKERS_CPU).time_since_epoch()) -
            Duration(from);
        trial.until_look = Duration(now_ns() - from);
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
        auto const picks_before = TimerQueue::num_preemption_deadline_sets(WORKERS_CPU);
        trial.since_timer = watch_the_timer(c);
        trial.finished = join(newcomer);
        trial.picks = TimerQueue::num_preemption_deadline_sets(WORKERS_CPU) - picks_before;
        trial.waited = Duration(c.newcomer_ran_at.load(std::memory_order_acquire) - from);
        return trial;
    }

    /// Runs trials until |judge| has found TRIALS of them fit and given each its verdict, ATTEMPTS
    /// at most.
    ///
    /// Returns: how many of TRIALS did not go right, the ones among them that were never judged: no
    /// more than ATTEMPTS are run, and none once a case could not be run or ended.
    template <typename Judge>
        requires std::is_invocable_r_v<Verdict, Judge const &, Trial const &>
    auto run_trials(Newcomer const kind, bool const yields, Judge const &judge) -> usize {
        usize judged = 0;
        usize right = 0;
        for (usize attempt = 0; attempt < ATTEMPTS && judged < TRIALS; ++attempt) {
            // Spinners of its own for each trial. A yield starts a request anew, so the requests
            // of two that go on would move against each other from trial to trial, until no turn
            // starts with as much owed as a trial needs.
            auto *const c = start();
            if (c == nullptr) {
                break;
            }
            Trial trial;
            if (c->num_spinners == SPINNERS) {
                trial = run_trial(*c, kind, yields);
                log::info("fairpick: kept {}, ran after {} us and {} picks, the timer was set for "
                          "{} us; as of a charge within {} us the running thread owes after {} us "
                          "and ends its request after {} us",
                          trial.kept, trial.waited.count() / 1000, trial.picks,
                          trial.until_timer.count() / 1000, trial.until_look.count() / 1000,
                          trial.until_it_owes.count() / 1000,
                          trial.until_request_ends.count() / 1000);
                if (trial.since_timer) {
                    log::info("fairpick: the timer went off {} us before it ran",
                              trial.since_timer->count() / 1000);
                }
            }
            // A thread that did not end still uses the case.
            if (!trial.finished || !finish(c)) {
                break;
            }
            auto verdict = Verdict::Wrong;
            if (trial.started) {
                verdict = judge(trial);
            }
            if (verdict != Verdict::Unfit) {
                judged += 1;
            }
            if (verdict == Verdict::Right) {
                right += 1;
            }
        }
        return TRIALS - right;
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
        auto const wrong = run_trials(Newcomer::SameWeight, false,
                                      [](Trial const &trial) { return right_if(trial.kept); });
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
            if (trial.kept && !trial.owes_well_before_the_end()) {
                return Verdict::Unfit;
            }
            return right_if(trial.kept && trial.is_timer_set_for_it() && trial.since_timer &&
                            *trial.since_timer < AT_ONCE && trial.picks <= MAX_PICKS);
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
        auto const wrong = run_trials(Newcomer::Heavier, false, [](Trial const &trial) {
            return right_if(trial.waited < AT_ONCE);
        });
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
            return right_if(trial.kept && trial.waited < AT_ONCE);
        });
        EXPECT_LE(wrong, SPOILT_TRIALS_ALLOWED,
                  "a thread that yields does not compete with one that is owed service");
    }
} // namespace
} // namespace ours
