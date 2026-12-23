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
//   FairRequest.AThreadAsksForAPeriodUnlessToldOtherwise: the request of a thread nobody gave a
//   slice is the scheduling period. The threads of the other tests have a longer one of their own.
//
//   FairRequest.AThreadThatOwesALittleWaitsThatLongOnly: a new thread works a little, sleeps, and
//   wakes owing the little it had. It waits until the others have had as much, a fraction of a
//   millisecond, and not until the thread running then has spent its slice. Beside one thread,
//   which goes on running because nobody else may, and beside three, where one of the others takes
//   the CPU meanwhile.
//
//   FairRequest.AChangeOfWeightKeepsTheRequest: a thread in the middle of a request, one that waits
//   and the one that runs, is given its own weight again, one five times as heavy, and the first
//   one back. What is left of the request is as much service as before each time.
//
//   FairRequest.ASleepEndsTheRequest: a thread that has used a part of its request sleeps, and
//   wakes with a whole one.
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
    constexpr auto LATE = Duration(SchedulerTestAccess::LONG_SLICE.raw() / 8);
    /// For a machine that stood still.
    constexpr usize LATE_TRIALS_ALLOWED = 2;

    constexpr auto LIGHT = task::priority_to_weight(task::DEFAULT_PRIORITY);
    constexpr auto WHOLE_REQUEST = task::to_virtual_time(SchedulerTestAccess::LONG_SLICE, LIGHT);
    /// What has to be used of a request, and left of it, for a new one to be told from it.
    constexpr SchedDuration ENOUGH = task::to_sched_duration(Milliseconds(2));
    /// A deadline is in whole nanoseconds, and going back to the lighter weight scales the rounding
    /// by the ratio of the two.
    constexpr SchedDuration ROUNDING{16};
    /// Threads to judge, of the waiting and of the running each, and the samples to find them in.
    constexpr usize CHANGED = 10;
    constexpr usize CHANGE_SAMPLES = 2000;
    /// The CPU may charge the running thread between two readings, for an interrupt that wakes
    /// somebody there.
    constexpr usize SPOILT_CHANGES_ALLOWED = 1;

    constexpr usize SLEEPS = 10;
    constexpr auto USED_BEFORE_SLEEP = Milliseconds(5);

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

    /// The least that was left of a request before a sleep, and after one.
    struct Sleeps {
        SchedDuration before = WHOLE_REQUEST;
        SchedDuration after = WHOLE_REQUEST;
    };

    auto request_left_here() -> SchedDuration {
        return SchedulerTestAccess::running(WORKERS_CPU).request_left;
    }

    auto part_user_routine(void *const arg) -> i32 {
        auto &sleeps = *static_cast<Sleeps *>(arg);
        for (usize i = 0; i < SLEEPS; ++i) {
            spin_for(USED_BEFORE_SLEEP);
            // The CPU charges the thread when it picks.
            Thread::Current::preempt();
            sleeps.before = std::min(sleeps.before, request_left_here());
            auto _ = Thread::Current::sleep_for(NAP, task::Interruptible::No);
            sleeps.after = std::min(sleeps.after, request_left_here());
        }
        return 0;
    }

    auto start_pinned(char const *const name, Thread::StartRoutine const entry, void *const arg,
                      usize const priority) -> Thread * {
        auto *const thread = Thread::spawn(name, entry, arg, priority);
        if (thread != nullptr) {
            SchedulerTestAccess::set_slice(*thread, SchedulerTestAccess::LONG_SLICE);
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

    /// What is left of a thread's request, in its virtual time, and whether the thread is the one
    /// that runs. |is_found| is false for a thread that neither runs nor waits.
    struct Progress {
        bool is_found = false;
        bool is_running = false;
        SchedDuration left{};
        usize switches = 0;
    };

    auto progress_of(Thread const *const thread) -> Progress {
        auto const waiting = SchedulerTestAccess::waiting_requests(WORKERS_CPU);
        auto const running = SchedulerTestAccess::running(WORKERS_CPU);
        Progress progress{.switches = running.switches};
        if (running.thread == thread) {
            progress.is_running = true;
            progress.is_found = true;
            progress.left = running.request_left;
            return progress;
        }
        for (usize i = 0; i < waiting.count; ++i) {
            if (waiting.entries[i].thread == thread) {
                progress.is_found = true;
                progress.left = waiting.entries[i].deadline - waiting.entries[i].vruntime;
            }
        }
        return progress;
    }

    /// Threads whose weight was changed in the middle of a request, and those left with more or
    /// less of it.
    struct Verdicts {
        usize judged = 0;
        usize wrong = 0;
    };

    /// Gives |thread| the priority it has again, a heavier one and the first one back, and notes in
    /// |waiting| or |running| whether what is left of its request is as much service at each. Only a
    /// thread in the middle of a request is judged, and only if the CPU did not switch meanwhile.
    ///
    /// A change charges the running thread up to now, so its request is used up by as much as it runs
    /// between two readings. The first change, to the weight the thread has already, comes before the
    /// first reading, which then holds everything run until then.
    auto change_weight(Thread *const thread, Verdicts &waiting, Verdicts &running) -> void {
        auto const charged_from = SteadyClock::now();
        thread->override_base_profile(task::BaseProfile(static_cast<i32>(task::DEFAULT_PRIORITY)));
        auto const before = progress_of(thread);
        if (!before.is_found || before.left < ENOUGH || WHOLE_REQUEST - before.left < ENOUGH) {
            return;
        }
        auto *verdicts = &waiting;
        if (before.is_running) {
            verdicts = &running;
        }
        if (verdicts->judged == CHANGED) {
            return;
        }

        SchedDuration farthest_off{0};
        auto is_judged = true;
        for (auto const priority:
             {task::DEFAULT_PRIORITY, HEAVY_PRIORITY, task::DEFAULT_PRIORITY}) {
            thread->override_base_profile(task::BaseProfile(static_cast<i32>(priority)));
            auto const after = progress_of(thread);
            auto const service = task::weighted_offset(before.left, LIGHT);
            auto const as_much =
                SchedDuration((service / task::priority_to_weight(priority)).ceiling());
            farthest_off = std::max(farthest_off, (after.left - as_much).absolute());
            is_judged = is_judged && after.is_found && after.switches == before.switches;
        }
        auto const run_between = task::to_virtual_time(
            task::to_sched_duration(SteadyClock::now() - charged_from), LIGHT);
        if (!is_judged || run_between > ENOUGH / 4) {
            return;
        }
        verdicts->judged += 1;
        if (farthest_off > run_between + ROUNDING) {
            verdicts->wrong += 1;
            log::info("fairrequest: with {} ns left of a request, a change of weight moved its end "
                      "by {}",
                      before.left.raw(), farthest_off.raw());
        }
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

    KTEST(FairRequest, AChangeOfWeightKeepsTheRequest) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin has no virtual deadline");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        // The sleeper is what makes a spinner wait in the middle of a request.
        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        Thread *const spinners[] = {start(*c, spinner_routine), start(*c, spinner_routine)};
        auto const started =
            spinners[0] != nullptr && spinners[1] != nullptr && start(*c, sleeper_routine);

        Verdicts waiting;
        Verdicts running;
        for (usize sample = 0; started && sample < CHANGE_SAMPLES &&
                               (waiting.judged < CHANGED || running.judged < CHANGED);
             ++sample) {
            auto _ = Thread::Current::sleep_for(BETWEEN_SAMPLES, task::Interruptible::No);
            change_weight(spinners[sample % 2], waiting, running);
        }
        log::info("fairrequest: {} of {} waiting threads had another request after a change of "
                  "weight, and {} of {} running ones",
                  waiting.wrong, waiting.judged, running.wrong, running.judged);

        auto const finished = finish(c);
        ASSERT_TRUE(started, "every thread starts");
        EXPECT_EQ(waiting.judged, CHANGED, "threads waited in the middle of a request");
        EXPECT_EQ(running.judged, CHANGED, "threads ran in the middle of a request");
        EXPECT_LE(waiting.wrong, SPOILT_CHANGES_ALLOWED, "a waiting thread keeps its request");
        EXPECT_LE(running.wrong, SPOILT_CHANGES_ALLOWED, "the running thread keeps its request");
        ASSERT_TRUE(finished, "every thread stops; leaking the case");
    }

    KTEST(FairRequest, ASleepEndsTheRequest) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin has no virtual deadline");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const sleeps = new (mm::ALLOC_KERNEL) Sleeps{};
        ASSERT_NONNULL(sleeps, "allocate what the thread notes");
        auto *const thread =
            start_pinned("fair-part-user", part_user_routine, sleeps, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread, "the thread starts; leaking its notes");
        ASSERT_TRUE(join(thread), "the thread ends; leaking its notes");
        auto const least = *sleeps;
        delete sleeps;

        log::info("fairrequest: at least {} us of {} left before a sleep, and {} after",
                  least.before.raw() / 1000, WHOLE_REQUEST.raw() / 1000, least.after.raw() / 1000);
        EXPECT_GE((WHOLE_REQUEST - least.before).raw(), ENOUGH.raw(),
                  "it used a part of a request");
        EXPECT_LT((WHOLE_REQUEST - least.after).raw(), ENOUGH.raw(), "it wakes with a whole one");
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
                  seen, farthest.raw(), WHOLE_REQUEST.raw());

        auto const finished = finish(c);
        ASSERT_TRUE(started, "every thread starts");
        EXPECT_GT(seen, usize{0}, "a thread waited");
        EXPECT_TRUE(farthest <= WHOLE_REQUEST, "a deadline is at most one request ahead");
        ASSERT_TRUE(finished, "every thread stops; leaking the case");
    }

    KTEST(FairRequest, AThreadAsksForAPeriodUnlessToldOtherwise) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin has no virtual deadline");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        auto *const beside = start(*c, spinner_routine);
        auto *const plain = Thread::spawn("fair-plain", spinner_routine, c, task::DEFAULT_PRIORITY);
        if (plain != nullptr) {
            plain->set_cpu_affinity_hard(CpuMask::of(WORKERS_CPU));
            c->threads[c->num_threads] = plain;
            c->num_threads += 1;
            auto _ = plain->resume();
        }

        auto const started = beside != nullptr && plain != nullptr;
        auto farthest = SchedDuration{0};
        for (usize sample = 0; started && sample < SAMPLES; ++sample) {
            auto _ = Thread::Current::sleep_for(BETWEEN_SAMPLES, task::Interruptible::No);
            auto const progress = progress_of(plain);
            if (progress.is_found && !progress.is_running) {
                farthest = std::max(farthest, progress.left);
            }
        }
        log::info("fairrequest: a thread with no slice of its own waits {} ns before its deadline",
                  farthest.raw());

        auto const finished = finish(c);
        ASSERT_TRUE(started, "every thread starts");
        EXPECT_EQ(farthest.raw(), task::to_virtual_time(task::scheduling_period(), LIGHT).raw(),
                  "a whole request is the scheduling period at the thread's weight");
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
