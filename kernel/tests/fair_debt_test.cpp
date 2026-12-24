/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Under Fair, a thread that has had more of the CPU than its share owes service, and waits until the
// others have caught up. A thread that owes and holds a Mutex somebody waits for is not asked for it
// then: the waiter would wait for the debt too, and it is not the waiter's. What the owner owes is
// set aside for as long as it carries a waiter's weight, and is added again to what it owes when it
// lets go.
//
// Two threads of the same weight that never stop share a CPU, and each holds a Mutex of its own.
// They take turns of a whole request, and one of the two starts its turn owed half a request, so
// the other one has to wait. A heavier thread on another CPU then asks for a Mutex.
//
//   FairDebt.AnOwnerThatOwesRunsAtOnce: the Mutex of the one that waits, just as the other's turn
//   starts and it owes the most.
//
//   FairDebt.TheOwnerPaysOnceItLetsGo: what that one owes after its release is what it owed before,
//   and the other thread has the CPU again at once.
//
//   FairDebt.TheOwnerPaysAWaiterOfItsCpu: the one that runs, and is owed, asks for the Mutex of the
//   other. The owner has the CPU to itself then, and its waiter is not back in the queue when it
//   lets go, but only right after. The waiter runs at once.
//
//   FairDebt.AnOwnerThatWakesOwingRunsAtOnce: the Mutex of a thread that sleeps, owing. It is in no
//   queue when it is made heavier, and is placed as one that owes nothing when it wakes.
//
// How soon a thread gives way is judged by the CPU time it goes on for, not by the clock: a machine
// may let either CPU stand still for longer than a slice.
//
// Why an in-kernel test: the queue is a CPU's, and what a thread is owed is read under its run
// queue lock.
#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <atomic>
#include <type_traits>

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

    constexpr CpuNum WAITERS_CPU = 0;
    constexpr CpuNum WORKERS_CPU = 1;
    constexpr usize HEAVY_PRIORITY = task::DEFAULT_PRIORITY + 8;
    static_assert(HEAVY_PRIORITY <= task::HIGHEST_PRIORITY);

    constexpr usize WORKERS = 2;
    constexpr usize TRIALS = 4;
    /// How many trials are run at most to have TRIALS of them fit to be judged.
    constexpr usize ATTEMPTS = 8 * TRIALS;
    constexpr auto WAIT_WITHIN = Seconds(20);
    constexpr auto POLL_INTERVAL = Milliseconds(1);

    /// CPU time for the running thread to go on for: far more than the waiter's spin and a
    /// reschedule take, far less than any debt here takes to pay off.
    constexpr auto AT_ONCE = Milliseconds(4);
    /// The same for an owner after its release: more than a wakeup and a reschedule take, less than
    /// a thread that goes on by mistake keeps the CPU for.
    constexpr auto RIGHT_AFTER = Microseconds(700);
    /// Half a turn, more than half of which is over the thread's share.
    constexpr auto INTO_THE_TURN = Milliseconds(32);
    /// What an owner owes at least when it is asked, for the trial to be about its debt. A turn
    /// starts with about 32 ms owed, and less is left of it the later the owner is asked.
    constexpr SchedDuration OWED_AT_LEAST{Nanoseconds(Milliseconds(10)).count()};

    constexpr SchedDuration REQUEST = task::to_virtual_time(
        SchedulerTestAccess::LONG_SLICE, task::priority_to_weight(task::DEFAULT_PRIORITY));

    /// What the running thread is owed when its turn starts.
    enum class Turn : u8 {
        Even,
        Owed,
    };

    /// Not the index of any turn.
    constexpr auto NO_TURN = static_cast<usize>(-1);

    /// A thread that takes its Mutex, and spins until it is to let go or to sleep.
    struct Worker {
        sync::Mutex mutex;
        sync::Event wake{sync::Event::Options::AutoUnsignal};
        Thread *thread = nullptr;
        std::atomic<bool> has_mutex{false};
        /// Whom it is to let go to, set by that thread just before it asks. The worker lets go as
        /// soon as it runs and that one sleeps: before, nobody waits for the Mutex yet.
        std::atomic<Thread const *> lets_go_to{nullptr};
        std::atomic<bool> sleep{false};
        /// A worker whose Mutex this one is to ask for.
        std::atomic<Worker *> asks_for{nullptr};
        /// The turn in which it went to sleep.
        std::atomic<usize> slept_in{NO_TURN};
        /// Just before it asks, once the other one |has_let_go|.
        TurnLog::Mark asked_at;
        /// Just before it lets go of its Mutex, once |has_let_go|.
        TurnLog::Mark let_go_at;
        std::atomic<bool> has_let_go{false};
    };

    struct Case {
        std::atomic<bool> stop{false};
        TurnLog turns{WORKERS_CPU};
        Worker workers[WORKERS];
        usize num_workers = 0;
        /// The one whose Mutex the waiter asks for.
        Worker *owner = nullptr;
        Thread *waiter = nullptr;
        /// Just before the waiter asks, once |has_asked|.
        TurnLog::Mark asked_at;
        std::atomic<bool> has_asked{false};
    };

    auto stop_requested(Case const &c) -> bool {
        return c.stop.load(std::memory_order_acquire);
    }

    auto is_to_let_go(Worker const &worker) -> bool {
        auto const *const waiter = worker.lets_go_to.load(std::memory_order_acquire);
        return waiter != nullptr && waiter->is_state_parked();
    }

    auto worker_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        auto *worker = &c.workers[0];
        if (Thread::Current::get() != worker->thread) {
            worker = &c.workers[1];
        }

        worker->mutex.acquire();
        worker->has_mutex.store(true, std::memory_order_release);
        while (!stop_requested(c) && !is_to_let_go(*worker)) {
            c.turns.look();
            if (auto *const other = worker->asks_for.exchange(nullptr, std::memory_order_acq_rel)) {
                worker->asked_at = c.turns.mark();
                other->lets_go_to.store(worker->thread, std::memory_order_release);
                other->mutex.acquire();
                other->mutex.release();
            }
            if (worker->sleep.exchange(false, std::memory_order_acq_rel)) {
                worker->slept_in.store(c.turns.mark().turn, std::memory_order_release);
                auto _ = worker->wake.wait();
            }
            arch::spin_hint();
        }
        // Its turn has begun, however soon it lets go.
        c.turns.look();
        worker->let_go_at = c.turns.mark();
        worker->has_let_go.store(true, std::memory_order_release);
        worker->mutex.release();
        while (!stop_requested(c)) {
            c.turns.look();
            arch::spin_hint();
        }
        return 0;
    }

    auto waiter_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        c.asked_at = c.turns.mark();
        c.has_asked.store(true, std::memory_order_release);
        c.owner->lets_go_to.store(c.waiter, std::memory_order_release);
        c.owner->mutex.acquire();
        c.owner->mutex.release();
        return 0;
    }

    auto sleep_for(Duration const duration) -> void {
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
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

    auto join(Thread *const thread) -> bool {
        return thread->join(nullptr, time::Deadline::at(SteadyClock::now() + WAIT_WITHIN)) ==
               Status::Ok;
    }

    /// The case with its workers running, each with its Mutex, or null.
    auto start() -> Case * {
        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        if (c == nullptr) {
            return nullptr;
        }
        for (auto &worker: c->workers) {
            worker.thread = Thread::spawn("fair-debt", worker_routine, c, task::DEFAULT_PRIORITY);
            if (worker.thread == nullptr) {
                return c;
            }
            SchedulerTestAccess::set_slice(*worker.thread, SchedulerTestAccess::LONG_SLICE);
            worker.thread->set_cpu_affinity_hard(CpuMask::of(WORKERS_CPU));
            c->num_workers += 1;
        }
        // Started once both are known, as each looks for itself among them.
        for (auto &worker: c->workers) {
            auto _ = worker.thread->resume();
        }
        return c;
    }

    /// Lets every thread go, joins them and frees |c|. False, leaking |c|, if one did not end.
    auto finish(Case *const c) -> bool {
        c->stop.store(true, std::memory_order_release);
        if (c->num_workers < WORKERS) {
            // None was started.
            return false;
        }
        for (auto &worker: c->workers) {
            worker.wake.signal();
        }
        if (c->waiter != nullptr && !join(c->waiter)) {
            return false;
        }
        for (auto &worker: c->workers) {
            if (!join(worker.thread)) {
                return false;
            }
        }
        delete c;
        return true;
    }

    auto is_a_start_of(Turn const turn, SchedDuration const lag) -> bool {
        if (turn == Turn::Even) {
            return lag.absolute() <= REQUEST / 10;
        }
        return lag >= REQUEST / 3 && lag <= REQUEST * 11 / 20;
    }

    /// Waits for a turn of the kind |turn| to start, and answers which it is.
    auto wait_for_a_turn(TurnLog const &turns, Turn const turn) -> ustl::Option<usize> {
        return turns.spin_until_a_start(
            [turn](SchedDuration const lag) { return is_a_start_of(turn, lag); }, WAIT_WITHIN);
    }

    /// The worker whose turn |index| is.
    auto runner_of(Case &c, usize const index) -> Worker & {
        return *std::ranges::find(c.workers, c.turns.turn(index).thread, &Worker::thread);
    }

    /// The other one.
    auto waiter_of(Case &c, usize const index) -> Worker & {
        auto const &runner = runner_of(c, index);
        return *std::ranges::find_if(
            c.workers, [&runner](Worker const &worker) { return &worker != &runner; });
    }

    /// CPU time that the worker that waits owed when the turn |index| started; negative if it was
    /// owed, zero if it did not wait.
    auto debt_at_the_start_of(Case &c, usize const index) -> SchedDuration {
        auto const &turn = c.turns.turn(index);
        if (turn.waiting != waiter_of(c, index).thread) {
            return SchedDuration{0};
        }
        return task::to_real_time(SchedDuration{0} - turn.waiting_lag,
                                  task::priority_to_weight(task::DEFAULT_PRIORITY));
    }

    auto ask_for_the_mutex_of(Case &c, Worker &owner) -> bool {
        c.owner = &owner;
        auto *const waiter = Thread::spawn("fair-debt-waiter", waiter_routine, &c, HEAVY_PRIORITY);
        if (waiter == nullptr) {
            return false;
        }
        waiter->set_cpu_affinity_hard(CpuMask::of(WAITERS_CPU));
        c.waiter = waiter;
        auto _ = waiter->resume();
        return true;
    }

    /// Waits for what the running thread does about a request made between |before| and |after|.
    auto response(TurnLog const &turns, TurnLog::Mark const &before, TurnLog::Mark const &after,
                  Duration const limit) -> TurnLog::Response {
        auto answer = TurnLog::Response::Unclear;
        auto _ = poll_until([&turns, &before, &after, limit, &answer] {
            auto const known = turns.response(before, after, limit);
            if (known) {
                answer = *known;
            }
            return static_cast<bool>(known);
        });
        return answer;
    }

    /// The same for |owner|, asked to give way by its own release.
    auto response_to_release(TurnLog const &turns, Worker const &owner, Duration const limit)
        -> TurnLog::Response {
        if (!poll_until([&owner] { return owner.has_let_go.load(std::memory_order_acquire); })) {
            return TurnLog::Response::Unclear;
        }
        return response(turns, owner.let_go_at, owner.let_go_at, limit);
    }

    auto have_mutexes(Case &c) -> bool {
        return c.num_workers == WORKERS && poll_until([&c] {
                   return c.workers[0].has_mutex.load(std::memory_order_acquire) &&
                          c.workers[1].has_mutex.load(std::memory_order_acquire);
               });
    }

    /// Runs |trial| on a case with its workers running, each with its Mutex. Nothing if there was no
    /// such case, or it did not end.
    template <typename Trial>
    auto in_a_case(Trial const &trial) -> std::invoke_result_t<Trial const &, Case &> {
        auto *const c = start();
        if (c == nullptr) {
            return ustl::NONE;
        }
        std::invoke_result_t<Trial const &, Case &> outcome;
        if (have_mutexes(*c)) {
            outcome = trial(*c);
        }
        if (!finish(c)) {
            return ustl::NONE;
        }
        return outcome;
    }

    /// What came of asking an owner that owed service for its Mutex.
    struct Outcome {
        /// What the thread that ran did when the owner was asked, and the owner when it let go.
        TurnLog::Response to_the_waiter = TurnLog::Response::Unclear;
        TurnLog::Response to_the_release = TurnLog::Response::Unclear;
        /// What the owner owed at least when it was asked and when it came to run, and at most once
        /// it had let go.
        SchedDuration debt_when_asked{0};
        SchedDuration debt_as_it_ran{0};
        SchedDuration debt_after{0};
    };

    /// Nothing if the owner did not owe enough any more when it was asked.
    auto ask_an_owner_that_owes(Case &c) -> ustl::Option<Outcome> {
        auto const index = wait_for_a_turn(c.turns, Turn::Owed);
        if (!index) {
            return ustl::NONE;
        }
        auto &owner = waiter_of(c, *index);
        auto const sent = task::Scheduler::Current::num_profile_reschedules(WORKERS_CPU);
        if (!ask_for_the_mutex_of(c, owner)) {
            return ustl::NONE;
        }
        // The CPU is asked to give way once the waiter's weight has reached the owner, some time
        // after the waiter sleeps, or not at all if the owner has come to run by itself.
        auto const has_asked = poll_until([&c, index, sent] {
            return c.has_asked.load(std::memory_order_acquire) &&
                   (task::Scheduler::Current::num_profile_reschedules(WORKERS_CPU) != sent ||
                    c.turns.num_turns() > *index + 1);
        });
        auto const after = c.turns.mark();
        if (!has_asked || c.asked_at.turn != *index) {
            return ustl::NONE;
        }

        Outcome outcome;
        outcome.to_the_waiter = response(c.turns, c.asked_at, after, AT_ONCE);
        // What it owes was set aside some time after it was asked, and it paid until then.
        auto at_the_latest = after.at;
        if (c.turns.num_turns() > *index + 1) {
            at_the_latest = std::min(at_the_latest, c.turns.turn(*index + 1).began);
        }
        outcome.debt_when_asked = c.turns.owed_at({.turn = *index, .at = at_the_latest});
        if (outcome.debt_when_asked < OWED_AT_LEAST) {
            return ustl::NONE;
        }

        // An owner that came to run by itself has set nothing aside.
        if (outcome.to_the_waiter != TurnLog::Response::GaveWay) {
            return outcome;
        }
        // On a CPU that stands still before it gives way, the owner is paid at the waiter's weight,
        // which is nearly all of that time.
        auto const until_it_ran = c.turns.turn(*index + 1).began - c.asked_at.at;
        outcome.debt_as_it_ran =
            c.turns.owed_at(c.asked_at) - task::to_sched_duration(until_it_ran);
        if (outcome.debt_as_it_ran < OWED_AT_LEAST) {
            return outcome;
        }
        outcome.to_the_release = response_to_release(c.turns, owner, AT_ONCE);
        if (outcome.to_the_release == TurnLog::Response::GaveWay) {
            // The other thread may have had the CPU for a while before it first wrote, and was paid
            // meanwhile.
            auto const next = owner.let_go_at.turn + 1;
            auto const since = c.turns.turn(next).began - owner.let_go_at.at;
            outcome.debt_after = debt_at_the_start_of(c, next) + task::to_sched_duration(since) / 2;
        }
        return outcome;
    }

    /// What the running thread does when an owner that went to sleep owing is woken, with a thread
    /// waiting for its Mutex. Nothing if the owner did not go to sleep in the turn it was to.
    auto wake_an_owner_that_owes(Case &c) -> ustl::Option<TurnLog::Response> {
        auto const index = wait_for_a_turn(c.turns, Turn::Even);
        if (!index || !c.turns.spin_into(*index, INTO_THE_TURN)) {
            return ustl::NONE;
        }
        auto &owner = runner_of(c, *index);
        owner.sleep.store(true, std::memory_order_release);
        auto const sleeps = poll_until([&c, &owner] {
            return owner.slept_in.load(std::memory_order_acquire) != NO_TURN &&
                   owner.thread->is_state_parked() &&
                   c.turns.turn(c.turns.num_turns() - 1).thread != owner.thread;
        });
        if (!sleeps || owner.slept_in.load(std::memory_order_acquire) != *index) {
            return ustl::NONE;
        }
        if (!ask_for_the_mutex_of(c, owner) ||
            !poll_until([&c] { return c.waiter->is_state_parked(); })) {
            return ustl::NONE;
        }
        auto const before = c.turns.mark();
        owner.wake.signal();
        auto const after = c.turns.mark();
        return response(c.turns, before, after, AT_ONCE);
    }

    /// What an owner that owes does when it lets go of a Mutex that the other thread of its CPU
    /// waits for. Nothing if that one was not owed any more when it asked.
    auto release_to_a_waiter_that_is_owed(Case &c) -> ustl::Option<TurnLog::Response> {
        auto const index = wait_for_a_turn(c.turns, Turn::Owed);
        if (!index) {
            return ustl::NONE;
        }
        auto &waiter = runner_of(c, *index);
        auto &owner = waiter_of(c, *index);
        waiter.asks_for.store(&owner, std::memory_order_release);
        auto const answer = response_to_release(c.turns, owner, RIGHT_AFTER);
        if (!owner.has_let_go.load(std::memory_order_acquire) || waiter.asked_at.turn != *index ||
            c.turns.owed_at(waiter.asked_at) < OWED_AT_LEAST) {
            return ustl::NONE;
        }
        return answer;
    }

    enum class Verdict : u8 {
        Right,
        Wrong,
        /// It did not start as the test needs, or the machine stood still where that hides what
        /// came of it. Another is run in its place.
        Unfit,
    };

    constexpr auto right_if(bool const right) -> Verdict {
        if (right) {
            return Verdict::Right;
        }
        return Verdict::Wrong;
    }

    auto verdict_on(TurnLog::Response const response) -> Verdict {
        if (response == TurnLog::Response::Unclear) {
            return Verdict::Unfit;
        }
        return right_if(response == TurnLog::Response::GaveWay);
    }

    /// Runs |trial| until TRIALS of them were fit to be judged by |judge|, ATTEMPTS times at most.
    ///
    /// Returns: how many went right.
    template <typename Trial, typename Judge>
    auto count_right(Trial const &trial, Judge const &judge) -> usize {
        usize judged = 0;
        usize right = 0;
        for (usize attempt = 0; attempt < ATTEMPTS && judged < TRIALS; ++attempt) {
            auto verdict = Verdict::Unfit;
            if (auto const outcome = in_a_case(trial)) {
                verdict = judge(*outcome);
            }
            judged += static_cast<usize>(verdict != Verdict::Unfit);
            right += static_cast<usize>(verdict == Verdict::Right);
        }
        log::info("fairdebt: {} trials were fit to be judged, {} went right", judged, right);
        return right;
    }

    auto can_run() -> bool {
        return Cpu::is_online(WAITERS_CPU) && Cpu::is_online(WORKERS_CPU);
    }

    KTEST(FairDebt, AnOwnerThatOwesRunsAtOnce) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no debt");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        auto const right = count_right(ask_an_owner_that_owes, [](Outcome const &outcome) {
            log::info("fairdebt: an owner that owed {} us was asked, and the running thread {}",
                      outcome.debt_when_asked.raw() / 1000,
                      TurnLog::name_of(outcome.to_the_waiter));
            return verdict_on(outcome.to_the_waiter);
        });
        EXPECT_EQ(right, TRIALS,
                  "a thread that waits for a Mutex does not wait for its owner's debt");
    }

    KTEST(FairDebt, TheOwnerPaysOnceItLetsGo) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no debt");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        auto const right = count_right(ask_an_owner_that_owes, [](Outcome const &outcome) {
            log::info("fairdebt: the owner owed {} us before and {} us after its release, and {}",
                      outcome.debt_as_it_ran.raw() / 1000, outcome.debt_after.raw() / 1000,
                      TurnLog::name_of(outcome.to_the_release));
            if (outcome.to_the_release == TurnLog::Response::GaveWay) {
                return right_if(outcome.debt_after >= outcome.debt_as_it_ran * 3 / 4);
            }
            return verdict_on(outcome.to_the_release);
        });
        EXPECT_EQ(right, TRIALS, "what an owner owed is still owed once nobody waits for it");
    }

    KTEST(FairDebt, TheOwnerPaysAWaiterOfItsCpu) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no debt");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        auto const right =
            count_right(release_to_a_waiter_that_is_owed, [](TurnLog::Response const response) {
                log::info("fairdebt: an owner let go to a waiter that was owed, and {}",
                          TurnLog::name_of(response));
                return verdict_on(response);
            });
        EXPECT_EQ(right, TRIALS,
                  "an owner that owes gives the CPU to the thread that waited for it");
    }

    KTEST(FairDebt, AnOwnerThatWakesOwingRunsAtOnce) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no debt");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        auto const right =
            count_right(wake_an_owner_that_owes, [](TurnLog::Response const response) {
                log::info(
                    "fairdebt: an owner that slept owing was woken, and the running thread {}",
                    TurnLog::name_of(response));
                return verdict_on(response);
            });
        EXPECT_EQ(right, TRIALS,
                  "an owner that wakes with a waiter behind it does not wait to pay its debt");
    }
} // namespace
} // namespace ours
