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
// Why an in-kernel test: the queue is a CPU's, and what a thread is owed is read under its run
// queue lock.
#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/mutex.hpp>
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

    constexpr CpuNum WAITERS_CPU = 0;
    constexpr CpuNum WORKERS_CPU = 1;
    constexpr usize HEAVY_PRIORITY = task::DEFAULT_PRIORITY + 8;
    static_assert(HEAVY_PRIORITY <= task::HIGHEST_PRIORITY);

    constexpr usize WORKERS = 2;
    constexpr usize TRIALS = 4;
    /// How many trials a machine that stood still may spoil.
    constexpr usize SPOILT_TRIALS_ALLOWED = 1;
    constexpr auto WAIT_WITHIN = Seconds(20);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// Many turns of a slice each.
    constexpr usize SAMPLES_FOR_A_TURN = 2000;

    /// Far more than the waiter's spin and a reschedule take, far less than any debt here takes to
    /// pay off.
    constexpr auto AT_ONCE = Milliseconds(4);
    /// More than a wakeup and a reschedule take, less than a thread that goes on by mistake keeps
    /// the CPU for.
    constexpr auto RIGHT_AFTER = Microseconds(700);
    /// Half a turn, more than half of which is over the thread's share.
    constexpr auto INTO_THE_TURN = Milliseconds(32);

    constexpr SchedDuration REQUEST = task::to_virtual_time(
        SchedulerTestAccess::LONG_SLICE, task::priority_to_weight(task::DEFAULT_PRIORITY));

    /// What the running thread is owed when its turn starts.
    enum class Turn : u8 {
        Even,
        Owed,
    };

    /// A thread that takes its Mutex, and spins until it is told to let go or to sleep.
    struct Worker {
        sync::Mutex mutex;
        sync::Event wake{sync::Event::Options::AutoUnsignal};
        Thread *thread = nullptr;
        std::atomic<bool> has_mutex{false};
        std::atomic<bool> let_go{false};
        std::atomic<bool> sleep{false};
        /// A worker whose Mutex this one is to ask for. That one lets go as soon as it runs again.
        std::atomic<Worker *> asks_for{nullptr};
        /// Set when the time to measure from starts; the first time the worker runs after it goes
        /// into |ran_at|. Nanoseconds, zero for not yet.
        std::atomic<i64> due_since{0};
        std::atomic<i64> ran_at{0};
        /// Just before it let go of its Mutex, the same way.
        std::atomic<i64> released_at{0};
    };

    struct Case {
        std::atomic<bool> stop{false};
        Worker workers[WORKERS];
        usize num_workers = 0;
        /// The one whose Mutex the waiter asks for.
        Worker *owner = nullptr;
        /// Whether |due_since| is the waiter's to set, just before it asks.
        bool is_due_when_asked = true;
        Thread *waiter = nullptr;
    };

    auto now_ns() -> i64 {
        return SteadyClock::now().time_since_epoch().count();
    }

    auto stop_requested(Case const &c) -> bool {
        return c.stop.load(std::memory_order_acquire);
    }

    auto worker_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        auto *worker = &c.workers[0];
        if (Thread::Current::get() != worker->thread) {
            worker = &c.workers[1];
        }

        worker->mutex.acquire();
        worker->has_mutex.store(true, std::memory_order_release);
        while (!stop_requested(c) && !worker->let_go.load(std::memory_order_acquire)) {
            if (auto *const other = worker->asks_for.exchange(nullptr, std::memory_order_acq_rel)) {
                other->let_go.store(true, std::memory_order_release);
                other->mutex.acquire();
                worker->ran_at.store(now_ns(), std::memory_order_release);
                other->mutex.release();
            }
            if (worker->sleep.exchange(false, std::memory_order_acq_rel)) {
                auto _ = worker->wake.wait();
            }
            if (worker->ran_at.load(std::memory_order_relaxed) == 0 &&
                worker->due_since.load(std::memory_order_acquire) != 0) {
                worker->ran_at.store(now_ns(), std::memory_order_release);
            }
            arch::spin_hint();
        }
        worker->released_at.store(now_ns(), std::memory_order_release);
        worker->mutex.release();
        while (!stop_requested(c)) {
            arch::spin_hint();
        }
        return 0;
    }

    auto waiter_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        if (c.is_due_when_asked) {
            c.owner->due_since.store(now_ns(), std::memory_order_release);
        }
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

    /// Waits for a turn of the kind |turn| to start, and answers whose it is, or null.
    auto wait_for_a_turn(Case &c, Turn const turn) -> Worker * {
        auto last = SchedulerTestAccess::running(WORKERS_CPU);
        for (usize sample = 0; sample < SAMPLES_FOR_A_TURN; ++sample) {
            sleep_for(POLL_INTERVAL);
            auto const now = SchedulerTestAccess::running(WORKERS_CPU);
            if (now.thread != nullptr && last.thread != nullptr && now.thread != last.thread &&
                now.switches == last.switches + 1 && is_a_start_of(turn, now.lag)) {
                for (auto &worker: c.workers) {
                    if (worker.thread == now.thread) {
                        return &worker;
                    }
                }
            }
            last = now;
        }
        return nullptr;
    }

    /// The CPU time |thread| owes, as it waits its turn; negative if it is owed, zero if it does not
    /// wait.
    auto debt_of(Thread const *const thread) -> SchedDuration {
        auto const requests = SchedulerTestAccess::waiting_requests(WORKERS_CPU);
        for (usize i = 0; i < requests.count; ++i) {
            if (requests.entries[i].thread == thread) {
                return task::to_real_time(SchedDuration{0} - requests.entries[i].lag,
                                          task::priority_to_weight(task::DEFAULT_PRIORITY));
            }
        }
        return SchedDuration{0};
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

    /// How long |worker| took to run from |due_since| on, or a time past any wait here if it did not.
    auto time_to_run(Worker &worker) -> Duration {
        auto const ran =
            poll_until([&worker] { return worker.ran_at.load(std::memory_order_acquire) != 0; });
        if (!ran) {
            return WAIT_WITHIN;
        }
        return Nanoseconds(worker.ran_at.load(std::memory_order_acquire) -
                           worker.due_since.load(std::memory_order_acquire));
    }

    auto have_mutexes(Case &c) -> bool {
        return c.num_workers == WORKERS && poll_until([&c] {
                   return c.workers[0].has_mutex.load(std::memory_order_acquire) &&
                          c.workers[1].has_mutex.load(std::memory_order_acquire);
               });
    }

    /// What came of asking an owner that owed service for its Mutex.
    struct Outcome {
        bool is_judged = false;
        Duration ran_after{0};
        SchedDuration debt_before{0};
        SchedDuration debt_after{0};
        bool has_given_way = false;
    };

    auto ask_an_owner_that_owes() -> Outcome {
        auto *const c = start();
        if (c == nullptr) {
            return {};
        }
        Outcome outcome;
        Worker *running = nullptr;
        if (have_mutexes(*c)) {
            running = wait_for_a_turn(*c, Turn::Owed);
        }
        if (running != nullptr) {
            auto *owner = &c->workers[0];
            if (owner == running) {
                owner = &c->workers[1];
            }
            outcome.debt_before = debt_of(owner->thread);
            if (ask_for_the_mutex_of(*c, *owner)) {
                outcome.ran_after = time_to_run(*owner);
                owner->let_go.store(true, std::memory_order_release);
                sleep_for(AT_ONCE);
                outcome.debt_after = debt_of(owner->thread);
                outcome.has_given_way =
                    SchedulerTestAccess::running(WORKERS_CPU).thread == running->thread;
                outcome.is_judged = true;
            }
        }
        if (!finish(c)) {
            return {};
        }
        return outcome;
    }

    /// How long an owner that went to sleep owing takes to run once it is woken, with a thread
    /// waiting for its Mutex. Zero if the trial could not be made.
    auto wake_an_owner_that_owes() -> Duration {
        auto *const c = start();
        if (c == nullptr) {
            return Duration{0};
        }
        c->is_due_when_asked = false;
        auto ran_after = Duration{0};
        Worker *owner = nullptr;
        if (have_mutexes(*c)) {
            owner = wait_for_a_turn(*c, Turn::Even);
        }
        if (owner != nullptr) {
            sleep_for(INTO_THE_TURN);
            owner->sleep.store(true, std::memory_order_release);
            auto const sleeps = poll_until([owner] { return owner->thread->is_state_parked(); }) &&
                                ask_for_the_mutex_of(*c, *owner) &&
                                poll_until([c] { return c->waiter->is_state_parked(); });
            if (sleeps) {
                owner->due_since.store(now_ns(), std::memory_order_release);
                owner->wake.signal();
                ran_after = time_to_run(*owner);
            }
        }
        if (!finish(c)) {
            return Duration{0};
        }
        return ran_after;
    }

    /// How long the thread that waits for the Mutex of one that owes, on the same CPU, takes to run
    /// once that one lets go. Zero if the trial could not be made.
    auto release_to_a_waiter_that_is_owed() -> Duration {
        auto *const c = start();
        if (c == nullptr) {
            return Duration{0};
        }
        auto ran_after = Duration{0};
        Worker *waiter = nullptr;
        if (have_mutexes(*c)) {
            waiter = wait_for_a_turn(*c, Turn::Owed);
        }
        if (waiter != nullptr) {
            auto *owner = &c->workers[0];
            if (owner == waiter) {
                owner = &c->workers[1];
            }
            waiter->asks_for.store(owner, std::memory_order_release);
            auto const ran = poll_until(
                [waiter] { return waiter->ran_at.load(std::memory_order_acquire) != 0; });
            if (ran) {
                ran_after = Nanoseconds(waiter->ran_at.load(std::memory_order_acquire) -
                                        owner->released_at.load(std::memory_order_acquire));
            }
        }
        if (!finish(c)) {
            return Duration{0};
        }
        return ran_after;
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
        usize at_once = 0;
        for (usize trial = 0; trial < TRIALS; ++trial) {
            auto const outcome = ask_an_owner_that_owes();
            log::info("fairdebt: judged {}, an owner that owed {} us ran {} us after it was asked",
                      outcome.is_judged, outcome.debt_before.raw() / 1000,
                      outcome.ran_after.count() / 1000);
            if (outcome.is_judged && outcome.ran_after <= AT_ONCE) {
                at_once += 1;
            }
        }
        EXPECT_GE(at_once + SPOILT_TRIALS_ALLOWED, TRIALS,
                  "a thread that waits for a Mutex does not wait for its owner's debt");
    }

    KTEST(FairDebt, TheOwnerPaysOnceItLetsGo) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no debt");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        usize paid = 0;
        for (usize trial = 0; trial < TRIALS; ++trial) {
            auto const outcome = ask_an_owner_that_owes();
            log::info("fairdebt: judged {}, the owner owed {} us before and {} us after its "
                      "release, gave way {}",
                      outcome.is_judged, outcome.debt_before.raw() / 1000,
                      outcome.debt_after.raw() / 1000, outcome.has_given_way);
            // The other thread has been paid some of it since the release.
            if (outcome.is_judged && outcome.has_given_way &&
                outcome.debt_after >= outcome.debt_before * 3 / 4) {
                paid += 1;
            }
        }
        EXPECT_GE(paid + SPOILT_TRIALS_ALLOWED, TRIALS,
                  "what an owner owed is still owed once nobody waits for it");
    }

    KTEST(FairDebt, TheOwnerPaysAWaiterOfItsCpu) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no debt");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        usize at_once = 0;
        for (usize trial = 0; trial < TRIALS; ++trial) {
            auto const ran_after = release_to_a_waiter_that_is_owed();
            log::info("fairdebt: a waiter that was owed ran {} us after the release",
                      ran_after.count() / 1000);
            if (ran_after > Duration{0} && ran_after <= RIGHT_AFTER) {
                at_once += 1;
            }
        }
        EXPECT_GE(at_once + SPOILT_TRIALS_ALLOWED, TRIALS,
                  "an owner that owes gives the CPU to the thread that waited for it");
    }

    KTEST(FairDebt, AnOwnerThatWakesOwingRunsAtOnce) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no debt");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }
        usize at_once = 0;
        for (usize trial = 0; trial < TRIALS; ++trial) {
            auto const ran_after = wake_an_owner_that_owes();
            log::info("fairdebt: an owner that slept owing ran {} us after it was woken",
                      ran_after.count() / 1000);
            if (ran_after > Duration{0} && ran_after <= AT_ONCE) {
                at_once += 1;
            }
        }
        EXPECT_GE(at_once + SPOILT_TRIALS_ALLOWED, TRIALS,
                  "an owner that wakes with a waiter behind it does not wait to pay its debt");
    }
} // namespace
} // namespace ours
