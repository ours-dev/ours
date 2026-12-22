/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Under Fair, a thread runs in requests: a slice of service, over when the thread's virtual time
// reaches the request's deadline. How far a request has got is the thread's, and losing the CPU in
// the middle of one does not change it. How long the CPU may run before it picks again is the
// CPU's, and ends with the request or sooner, when a thread that waits is owed service again.
//
//   FairRequest.AThreadKeepsItsRequestWhenItLosesTheCpu: two threads that never stop share a CPU
//   with one that wakes every few milliseconds and so takes it from them in the middle of a
//   request. The deadline of neither moves before its virtual time has reached it.
//
//   FairRequest.AYieldAsksForNoMoreThanOne: threads that yield over and over never have a deadline
//   more than one request ahead.
//
//   FairRequest.AThreadThatOwesALittleWaitsThatLongOnly: a new thread works a little, sleeps, and
//   wakes owing the little it had. It waits until the others have had as much, a fraction of a
//   millisecond, and not until the thread running then has spent its slice. Beside one thread,
//   which goes on running because nobody else may, and beside three, where one of the others takes
//   the CPU meanwhile.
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

#include <algorithm>
#include <atomic>
#include <utility>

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

    constexpr usize MAX_THREADS = 4;
    constexpr auto JOIN_WITHIN = Seconds(20);

    constexpr usize SAMPLES = 600;
    constexpr auto BETWEEN_SAMPLES = Milliseconds(1);

    constexpr auto NAP = Milliseconds(5);
    constexpr auto WORK = Microseconds(200);

    constexpr usize TRIALS = 20;
    /// Far more than the thread owes and a timer's latency, far less than a slice.
    constexpr auto LATE = Duration(task::scheduling_period().raw() / 8);
    /// For a machine that stood still.
    constexpr usize LATE_TRIALS_ALLOWED = 2;

    struct Case {
        std::atomic<bool> stop{false};
        Thread *threads[MAX_THREADS]{};
        usize num_threads = 0;
    };

    auto spin_for(Duration const duration) -> void {
        auto const until = SteadyClock::now() + duration;
        while (SteadyClock::now() < until) {
            arch::spin_hint();
        }
    }

    auto spinner_routine(void *const arg) -> i32 {
        auto const &c = *static_cast<Case const *>(arg);
        while (!c.stop.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    /// Takes the CPU from whoever has it every few milliseconds.
    auto sleeper_routine(void *const arg) -> i32 {
        auto const &c = *static_cast<Case const *>(arg);
        while (!c.stop.load(std::memory_order_acquire)) {
            auto _ = Thread::Current::sleep_for(NAP, task::Interruptible::No);
            spin_for(WORK);
        }
        return 0;
    }

    auto yielder_routine(void *const arg) -> i32 {
        auto const &c = *static_cast<Case const *>(arg);
        while (!c.stop.load(std::memory_order_acquire)) {
            spin_for(WORK);
            Thread::Current::yield();
        }
        return 0;
    }

    /// One trial's thread: owes nothing and is owed nothing when it starts, works a little, and
    /// notes how late it runs after a sleep.
    auto newcomer_routine(void *const arg) -> i32 {
        spin_for(WORK);
        auto const due = SteadyClock::now() + NAP;
        auto _ = Thread::Current::sleep_for(NAP, task::Interruptible::No);
        *static_cast<Duration *>(arg) = SteadyClock::now() - due;
        return 0;
    }

    auto start_pinned(char const *const name, Thread::StartRoutine const entry, void *const arg,
                      usize const priority) -> Thread * {
        auto *const thread = Thread::spawn(name, entry, arg, priority);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(WORKERS_CPU));
            auto _ = thread->resume();
        }
        return thread;
    }

    auto start(Case &c, Thread::StartRoutine const entry) -> Thread * {
        auto *const thread = start_pinned("fair-request", entry, &c, task::DEFAULT_PRIORITY);
        if (thread != nullptr) {
            c.threads[c.num_threads] = thread;
            c.num_threads += 1;
        }
        return thread;
    }

    auto join(Thread *const thread) -> bool {
        return thread->join(nullptr, time::Deadline::at(SteadyClock::now() + JOIN_WITHIN)) ==
               Status::Ok;
    }

    /// Lets the threads go, joins them and frees |c|. False, leaking |c|, if one did not end.
    auto finish(Case *const c) -> bool {
        c->stop.store(true, std::memory_order_release);
        for (usize i = 0; i < c->num_threads; ++i) {
            if (!join(c->threads[i])) {
                return false;
            }
        }
        delete c;
        return true;
    }

    auto can_run() -> bool {
        return Cpu::num_online_cpus() >= 2 && Cpu::is_online(WORKERS_CPU);
    }

    KTEST(FairRequest, AThreadKeepsItsRequestWhenItLosesTheCpu) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin has no virtual deadline");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        Thread *const spinners[] = {start(*c, spinner_routine), start(*c, spinner_routine)};
        auto const started =
            spinners[0] != nullptr && spinners[1] != nullptr && start(*c, sleeper_routine);

        // Each spinner as it was last seen waiting. It is seen waiting again after it had the CPU,
        // so a virtual time that moved is a turn, and one short of the deadline is a turn that
        // ended in the middle of the request.
        SchedulerTestAccess::Requests::Entry last[2];
        usize cut_short = 0;
        usize restarted = 0;
        for (usize sample = 0; started && sample < SAMPLES; ++sample) {
            auto _ = Thread::Current::sleep_for(BETWEEN_SAMPLES, task::Interruptible::No);
            auto const requests = SchedulerTestAccess::waiting_requests(WORKERS_CPU);
            for (usize i = 0; i < requests.count; ++i) {
                auto const &now = requests.entries[i];
                for (usize spinner = 0; spinner < 2; ++spinner) {
                    if (now.thread != spinners[spinner]) {
                        continue;
                    }
                    auto const before = std::exchange(last[spinner], now);
                    if (before.thread == nullptr || now.vruntime == before.vruntime ||
                        now.vruntime >= before.deadline) {
                        continue;
                    }
                    cut_short += 1;
                    restarted += now.deadline == before.deadline ? 0 : 1;
                }
            }
        }
        log::info("fairrequest: {} turns ended inside a request, {} of them with another deadline",
                  cut_short, restarted);

        auto const finished = finish(c);
        ASSERT_TRUE(started, "every thread starts");
        EXPECT_GT(cut_short, usize{0}, "a thread lost the CPU in the middle of a request");
        EXPECT_EQ(restarted, usize{0}, "a thread keeps its request when it loses the CPU");
        ASSERT_TRUE(finished, "every thread stops; leaking the case");
    }

    KTEST(FairRequest, AYieldAsksForNoMoreThanOne) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin has no virtual deadline");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        auto const started =
            start(*c, yielder_routine) && start(*c, yielder_routine) && start(*c, spinner_routine);

        auto const request = task::to_virtual_time(
            task::scheduling_period(), task::priority_to_weight(task::DEFAULT_PRIORITY));
        auto farthest = SchedDuration{0};
        usize seen = 0;
        for (usize sample = 0; started && sample < SAMPLES; ++sample) {
            auto _ = Thread::Current::sleep_for(BETWEEN_SAMPLES, task::Interruptible::No);
            auto const requests = SchedulerTestAccess::waiting_requests(WORKERS_CPU);
            for (usize i = 0; i < requests.count; ++i) {
                farthest =
                    std::max(farthest, requests.entries[i].deadline - requests.entries[i].vruntime);
                seen += 1;
            }
        }
        log::info("fairrequest: {} threads seen waiting, the farthest deadline {} ns ahead, a "
                  "request is {} ns",
                  seen, farthest.raw(), request.raw());

        auto const finished = finish(c);
        ASSERT_TRUE(started, "every thread starts");
        EXPECT_GT(seen, usize{0}, "a thread waited");
        EXPECT_TRUE(farthest <= request, "a deadline is at most one request ahead");
        ASSERT_TRUE(finished, "every thread stops; leaking the case");
    }

    KTEST(FairRequest, AThreadThatOwesALittleWaitsThatLongOnly) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin runs a woken thread by its place in the queue");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        struct Beside {
            usize spinners;
            usize priority;
        };
        // The one beside three is heavier, so that its deadline comes first once it may run.
        for (auto const beside: {Beside{.spinners = 1, .priority = task::DEFAULT_PRIORITY},
                                 Beside{.spinners = 3, .priority = HEAVY_PRIORITY}}) {
            auto *const c = new (mm::ALLOC_KERNEL) Case{};
            ASSERT_NONNULL(c, "allocate the case");
            auto *const lateness = new (mm::ALLOC_KERNEL) Duration{0};
            ASSERT_NONNULL(lateness, "allocate what a trial notes");
            auto started = true;
            for (usize i = 0; i < beside.spinners; ++i) {
                started = started && start(*c, spinner_routine) != nullptr;
            }

            usize late_trials = 0;
            auto latest = Duration{0};
            for (usize trial = 0; started && trial < TRIALS; ++trial) {
                auto *const newcomer =
                    start_pinned("fair-newcomer", newcomer_routine, lateness, beside.priority);
                started = newcomer != nullptr;
                if (!started) {
                    break;
                }
                if (!join(newcomer)) {
                    c->stop.store(true, std::memory_order_release);
                    FAIL("the newcomer ends; leaking the case");
                }
                latest = std::max(latest, *lateness);
                late_trials += *lateness > LATE ? 1 : 0;
            }
            log::info("fairrequest: beside {} spinners, {} of {} woken threads over {} us late, "
                      "the latest {} us",
                      beside.spinners, late_trials, TRIALS, LATE.count() / 1000,
                      latest.count() / 1000);

            auto const finished = finish(c);
            delete lateness;
            ASSERT_TRUE(started, "every thread starts");
            EXPECT_LE(late_trials, LATE_TRIALS_ALLOWED,
                      "a thread that owes a little waits that long, not a slice");
            ASSERT_TRUE(finished, "the spinners stop; leaking the case");
        }
    }
} // namespace
} // namespace ours
