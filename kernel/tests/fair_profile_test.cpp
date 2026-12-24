/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Under Fair, a change of a thread's weight makes its CPU pick again if the change is what puts a
// waiting thread ahead of the running one, and otherwise leaves the CPU alone
// (Fair::profile_changed_preempt()). What everyone is owed is kept across the change, so only the
// thread's own deadline moves: nearer when it gets heavier, farther when it gets lighter.
//
// Two threads of the same weight that never stop share a CPU, and take turns of a whole request. A
// thread that starts its turn owed nothing owes from then on, and goes on all the same: the other
// one has had the CPU before and waits for its turn. A thread that starts owed half a request is
// owed until its turn ends, and the other one owes. In the middle of a turn of either kind one of
// the two gets another weight, from another CPU. What the running thread does then is judged by the
// CPU time it goes on for, not by the clock: a machine may let either CPU stand still for longer
// than a slice.
//
//   FairProfile.AWaitingThreadMadeHeavierRunsAtOnce: it is owed service. This is the owner of a
//   lock that a heavier thread has come to wait for on another CPU.
//
//   FairProfile.TheRunningThreadMadeLighterGivesWay: it owes. This is that owner once it has let
//   go of the lock.
//
//   FairProfile.TheRunningThreadMadeHeavierGoesOn: it owes, so a pick would take the CPU from it
//   just as it was to be hurried on.
//
//   FairProfile.AWaitingThreadMadeLighterWaits: it is owed service, and was before.
//
//   FairProfile.AWaitingThreadThatOwesWaits: heavier or not, it may not run yet.
//
//   FairProfile.TheTimeBeforeAChangeCountsAtTheOldWeight: the running thread has used up its share
//   of the turn so far at the weight it had, though nothing charged it for that before the change.
//
// Why an in-kernel test: the queue is a CPU's, and what a thread is owed is read under its run
// queue lock.
#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <atomic>

#include "scheduler_test_access.hpp"
#include "turn_log.hpp"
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
    using task::TurnLog;
    using time::SteadyClock;

    constexpr CpuNum WORKERS_CPU = 1;
    constexpr usize HEAVY_PRIORITY = task::DEFAULT_PRIORITY + 8;
    constexpr usize LIGHT_PRIORITY = task::DEFAULT_PRIORITY - 7;
    static_assert(HEAVY_PRIORITY <= task::HIGHEST_PRIORITY);
    static_assert(LIGHT_PRIORITY > task::IDLE_PRIORITY);

    constexpr usize SPINNERS = 2;
    constexpr usize TRIALS = 4;
    /// How many trials are run at most to have TRIALS of them fit to be judged.
    constexpr usize ATTEMPTS = 8 * TRIALS;
    constexpr auto WAIT_WITHIN = Seconds(20);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// Into a turn of 64 ms, so that the running thread has used a quarter of its request and the
    /// CPU does not pick by itself before the trial is over.
    constexpr auto INTO_THE_TURN = Milliseconds(16);
    /// CPU time for the running thread to go on for: far more than a reschedule takes, far less than
    /// what is left of the turn.
    constexpr auto AT_ONCE = Milliseconds(4);

    /// At equal weights half of what a thread runs is more than its share. At the heavier weight it
    /// would be a sixth, 2.6 ms.
    constexpr SchedDuration DEBT_AT_THE_OLD_WEIGHT{Nanoseconds(INTO_THE_TURN).count() * 7 / 16};

    constexpr SchedDuration REQUEST = task::to_virtual_time(
        SchedulerTestAccess::LONG_SLICE, task::priority_to_weight(task::DEFAULT_PRIORITY));

    /// What the running thread is owed when its turn starts.
    enum class Turn : u8 {
        Even,
        Owed,
    };

    enum class Who : u8 {
        Running,
        Waiting,
    };

    struct Case {
        std::atomic<bool> stop{false};
        TurnLog turns{WORKERS_CPU};
        Thread *spinners[SPINNERS]{};
        usize num_spinners = 0;
    };

    /// What a change of weight came to.
    struct Outcome {
        TurnLog::Response response = TurnLog::Response::Unclear;
        usize reschedules = 0;
        /// CPU time by which the running thread's debt grew from the start of its turn until just
        /// after the change.
        SchedDuration debt_added{};
    };

    auto spinner_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        while (!c.stop.load(std::memory_order_acquire)) {
            c.turns.look();
            arch::spin_hint();
        }
        return 0;
    }

    auto join(Thread *const thread) -> bool {
        return thread->join(nullptr, time::Deadline::at(SteadyClock::now() + WAIT_WITHIN)) ==
               Status::Ok;
    }

    /// The case with its spinners running, or null.
    auto start() -> Case * {
        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        while (c != nullptr && c->num_spinners < SPINNERS) {
            auto *const spinner =
                Thread::spawn("fair-profile", spinner_routine, c, task::DEFAULT_PRIORITY);
            if (spinner == nullptr) {
                break;
            }
            SchedulerTestAccess::set_slice(*spinner, SchedulerTestAccess::LONG_SLICE);
            spinner->set_cpu_affinity_hard(CpuMask::of(WORKERS_CPU));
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

    auto sleep_for(Duration const duration) -> void {
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
    }

    auto is_a_start_of(Turn const turn, SchedDuration const lag) -> bool {
        if (turn == Turn::Even) {
            return lag.absolute() <= REQUEST / 10;
        }
        return lag >= REQUEST / 3 && lag <= REQUEST * 11 / 20;
    }

    template <typename Condition>
    auto poll_until(Condition const &condition) -> bool {
        auto const deadline = SteadyClock::now() + WAIT_WITHIN;
        while (!condition()) {
            if (SteadyClock::now() >= deadline) {
                return false;
            }
            sleep_for(POLL_INTERVAL);
        }
        return true;
    }

    /// Waits for a turn of the kind |turn| to start, and answers which it is.
    auto wait_for_a_turn(TurnLog const &turns, Turn const turn) -> ustl::Option<usize> {
        return turns.spin_until_a_start(
            [turn](SchedDuration const lag) { return is_a_start_of(turn, lag); }, WAIT_WITHIN);
    }

    /// Gives |thread| the weight of |priority|, and waits for what the running thread does. Nothing
    /// if the turn |index| was over before, or no longer what |kind| has it: late in a turn that
    /// started owed, the running thread owes and the one that waits is owed.
    auto change(TurnLog const &turns, usize const index, Turn const kind, Thread &thread,
                usize const priority) -> ustl::Option<Outcome> {
        Outcome outcome;
        auto const sent = task::Scheduler::Current::num_profile_reschedules(WORKERS_CPU);
        auto const before = turns.mark();
        thread.override_base_profile(task::BaseProfile(static_cast<i32>(priority)));
        auto const changed = SchedulerTestAccess::running(WORKERS_CPU);
        auto const after = turns.mark();
        outcome.reschedules = task::Scheduler::Current::num_profile_reschedules(WORKERS_CPU) - sent;
        if (before.turn != index) {
            return ustl::NONE;
        }
        if (kind == Turn::Owed &&
            turns.owed_at({.turn = index, .at = after.at}) <= SchedDuration{0}) {
            return ustl::NONE;
        }

        auto const &turn = turns.turn(index);
        if (changed.thread == turn.thread) {
            outcome.debt_added =
                task::to_real_time(turn.lag, task::priority_to_weight(task::DEFAULT_PRIORITY)) -
                task::to_real_time(changed.lag, changed.weight);
        }
        auto _ = poll_until([&turns, &before, &after, &outcome] {
            auto const response = turns.response(before, after, AT_ONCE);
            if (response) {
                outcome.response = *response;
            }
            return static_cast<bool>(response);
        });
        return outcome;
    }

    /// Gives one of the two the weight of |priority| in the middle of a turn. Nothing if there was
    /// no such turn, or the change came too late in it.
    auto change_in_a_turn(Turn const turn, Who const who, usize const priority)
        -> ustl::Option<Outcome> {
        auto *const c = start();
        if (c == nullptr) {
            return ustl::NONE;
        }

        ustl::Option<Outcome> outcome;
        if (c->num_spinners == SPINNERS) {
            auto const index = wait_for_a_turn(c->turns, turn);
            if (index && c->turns.spin_into(*index, INTO_THE_TURN)) {
                auto const is_the_one = [c, who, index](Thread const *const spinner) {
                    return (spinner == c->turns.turn(*index).thread) == (who == Who::Running);
                };
                auto *const thread = *std::ranges::find_if(c->spinners, is_the_one);
                outcome = change(c->turns, *index, turn, *thread, priority);
            }
        }
        // One that does not end is reported as no outcome; its state is leaked.
        if (!finish(c)) {
            return ustl::NONE;
        }
        return outcome;
    }

    /// Makes the change until TRIALS trials were fit to be judged, ATTEMPTS times at most, and says
    /// whether the CPU did as |expected| in every one of them.
    auto judge(char const *const what, Turn const turn, Who const who, usize const priority,
               TurnLog::Response const expected) -> bool {
        auto const gives_way = expected == TurnLog::Response::GaveWay;
        usize judged = 0;
        usize right = 0;
        for (usize attempt = 0; attempt < ATTEMPTS && judged < TRIALS; ++attempt) {
            auto const outcome = change_in_a_turn(turn, who, priority);
            if (!outcome) {
                log::info("fairprofile: {}: the change came too late in the turn", what);
                continue;
            }
            log::info("fairprofile: {}: {} reschedules, the running thread {}", what,
                      outcome->reschedules, TurnLog::name_of(outcome->response));
            if (outcome->response == TurnLog::Response::Unclear) {
                continue;
            }
            judged += 1;
            if (outcome->response == expected &&
                outcome->reschedules == static_cast<usize>(gives_way)) {
                right += 1;
            }
        }
        log::info("fairprofile: {}: {} trials were fit to be judged, {} went right", what, judged,
                  right);
        return right == TRIALS;
    }

    auto can_run() -> bool {
        return Cpu::num_online_cpus() >= 2 && Cpu::is_online(WORKERS_CPU);
    }

    KTEST(FairProfile, AWaitingThreadMadeHeavierRunsAtOnce) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin reads no weight");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        EXPECT_TRUE(judge("waiting, owed, heavier", Turn::Even, Who::Waiting, HEAVY_PRIORITY,
                          TurnLog::Response::GaveWay),
                    "a thread that is owed service takes the CPU when it gets heavier");
    }

    KTEST(FairProfile, TheRunningThreadMadeLighterGivesWay) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin reads no weight");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        EXPECT_TRUE(judge("running, owing, lighter", Turn::Even, Who::Running, LIGHT_PRIORITY,
                          TurnLog::Response::GaveWay),
                    "a thread that owes service gives the CPU up when it gets lighter");
    }

    KTEST(FairProfile, TheRunningThreadMadeHeavierGoesOn) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin reads no weight");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        EXPECT_TRUE(judge("running, owing, heavier", Turn::Even, Who::Running, HEAVY_PRIORITY,
                          TurnLog::Response::WentOn),
                    "a thread keeps its turn when it gets heavier");
    }

    KTEST(FairProfile, AWaitingThreadMadeLighterWaits) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin reads no weight");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        EXPECT_TRUE(judge("waiting, owed, lighter", Turn::Even, Who::Waiting, LIGHT_PRIORITY,
                          TurnLog::Response::WentOn),
                    "a thread that gets lighter waits for its turn");
    }

    KTEST(FairProfile, AWaitingThreadThatOwesWaits) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin reads no weight");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        EXPECT_TRUE(judge("waiting, owing, heavier", Turn::Owed, Who::Waiting, HEAVY_PRIORITY,
                          TurnLog::Response::WentOn),
                    "a thread that owes service does not run by getting heavier");
    }

    KTEST(FairProfile, TheTimeBeforeAChangeCountsAtTheOldWeight) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin reads no weight");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        usize judged = 0;
        usize in_full = 0;
        for (usize attempt = 0; attempt < ATTEMPTS && judged < TRIALS; ++attempt) {
            auto const outcome = change_in_a_turn(Turn::Even, Who::Running, HEAVY_PRIORITY);
            if (!outcome || outcome->response != TurnLog::Response::WentOn) {
                continue;
            }
            log::info("fairprofile: the change found a debt of {} us",
                      outcome->debt_added.raw() / 1000);
            judged += 1;
            if (outcome->debt_added >= DEBT_AT_THE_OLD_WEIGHT) {
                in_full += 1;
            }
        }
        EXPECT_EQ(in_full, TRIALS,
                  "what the thread ran before the change is not charged at the new weight");
    }
} // namespace
} // namespace ours
