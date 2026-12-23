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
// A lag is virtual time, and the service it stands for is that time multiplied by the weight. A
// change of weight, as priority inheritance makes at a boost and at a hand-off, has to leave the
// service alone and scale the lag. The lags of a queue, each multiplied by its weight, add up to
// zero, so what one thread is given for nothing the others pay.
//
//   FairLag.AChangeOfWeightCostsNobodyElse: a waiting thread and the running one are made five
//   times heavier and light again. Its lag is scaled, and nobody else's moves.
//
//   FairLag.AParkedThreadIsOwedTheSameAtAnotherWeight: a thread that is owed service parks, is made
//   five times heavier there, and is woken. It is in no queue when its weight changes.
//
// Why an in-kernel test: the queue is a CPU's, and the placement is made under its run queue lock.
#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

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

    constexpr usize MAX_SPINNERS = 4;
    constexpr auto JOIN_WITHIN = Seconds(20);

    /// Trials until one finds a thread owed enough for the loss of a part of it to show. A slice
    /// is 64 ms here and the threads take turns, so the lags are tens of milliseconds after a few.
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
    constexpr auto LATE = Duration(SchedulerTestAccess::LONG_SLICE.raw() / 2);
    /// The thread starts with no lag and owes a little after its first work, so one wait is its
    /// due. A second is allowed for a machine that stood still.
    constexpr usize LATE_WAKES_ALLOWED = 2;

    constexpr auto LIGHT = task::priority_to_weight(task::DEFAULT_PRIORITY);
    constexpr auto HEAVY = task::priority_to_weight(HEAVY_PRIORITY);
    /// The rounding of a lag, scaled up by at most the ratio of the two weights.
    constexpr SchedDuration SCALED_ROUNDING{16};
    /// Changes of weight to judge, of a waiting thread and of the running one each.
    constexpr usize CHANGES = 10;
    /// The CPU may charge the running thread between two readings, for an interrupt that wakes
    /// somebody there.
    constexpr usize SPOILT_CHANGES_ALLOWED = 1;

    constexpr usize PARKS = 6;
    /// Of a request of 78 ms of virtual time. The thread shares the CPU with one other of its
    /// weight and is owed about half a request when its turn comes.
    constexpr SchedDuration OWED_ENOUGH = task::to_sched_duration(Milliseconds(10));
    /// What the threads are charged between a reading and the park, and between the wakeup and the
    /// next reading.
    constexpr SchedDuration CHARGED_ASIDE = task::to_sched_duration(Milliseconds(3));
    constexpr usize SPOILT_PARKS_ALLOWED = 1;

    struct Case {
        std::atomic<bool> stop{false};
        Thread *spinners[MAX_SPINNERS]{};
        usize num_spinners = 0;
        /// Written by the sleeper, read once it is joined.
        usize late_wakes = 0;
        Duration latest{0};
    };

    /// A thread that parks when it is owed service, and what it was owed before and after.
    struct Parker {
        std::atomic<bool> stop{false};
        sync::Event wake{sync::Event::Options::AutoUnsignal};
        /// How many times it has set out to park, and how many times it has run since.
        std::atomic<usize> parks{0};
        std::atomic<usize> wakes{0};
        SchedDuration before{0};
        SchedDuration after{0};
    };

    auto parker_routine(void *const arg) -> i32 {
        auto &parker = *static_cast<Parker *>(arg);
        while (!parker.stop.load(std::memory_order_acquire)) {
            // A yield comes back at the start of the next turn, where the CPU has just charged
            // everyone.
            Thread::Current::yield();
            auto const owed = SchedulerTestAccess::running(WORKERS_CPU).lag;
            if (owed < OWED_ENOUGH) {
                continue;
            }
            parker.before = owed;
            parker.parks.fetch_add(1, std::memory_order_acq_rel);
            auto _ = parker.wake.wait();
            parker.after = SchedulerTestAccess::running(WORKERS_CPU).lag;
            parker.wakes.fetch_add(1, std::memory_order_acq_rel);
        }
        return 0;
    }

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
            SchedulerTestAccess::set_slice(*thread, SchedulerTestAccess::LONG_SLICE);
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

    auto set_priority(Thread *const thread, usize const priority) -> void {
        thread->override_base_profile(task::BaseProfile(static_cast<i32>(priority)));
    }

    template <typename Condition>
    auto poll_until(Condition const &condition) -> bool {
        auto const deadline = SteadyClock::now() + JOIN_WITHIN;
        while (!condition()) {
            if (SteadyClock::now() >= deadline) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }
        return true;
    }

    /// What the threads that compete for a CPU are owed, the running one last.
    struct Lags {
        static constexpr usize CAPACITY = MAX_SPINNERS;
        Thread *thread[CAPACITY]{};
        SchedDuration lag[CAPACITY]{};
        usize count = 0;
        Thread *running = nullptr;
        usize switches = 0;
    };

    auto read_lags() -> Lags {
        Lags lags;
        auto const waiting = SchedulerTestAccess::waiting_requests(WORKERS_CPU);
        auto const running = SchedulerTestAccess::running(WORKERS_CPU);
        for (usize i = 0; i < waiting.count && lags.count + 1 < Lags::CAPACITY; ++i) {
            lags.thread[lags.count] = waiting.entries[i].thread;
            lags.lag[lags.count] = waiting.entries[i].lag;
            lags.count += 1;
        }
        lags.thread[lags.count] = running.thread;
        lags.lag[lags.count] = running.lag;
        lags.count += 1;
        lags.running = running.thread;
        lags.switches = running.switches;
        return lags;
    }

    auto lag_in(Lags const &lags, Thread const *const thread) -> SchedDuration {
        for (usize i = 0; i < lags.count; ++i) {
            if (lags.thread[i] == thread) {
                return lags.lag[i];
            }
        }
        return SchedDuration{0};
    }

    struct WeightChange {
        /// No switch was made in between, and the thread was owed or owing enough to tell.
        bool is_judged = false;
        bool scales_its_lag = false;
        bool leaves_the_others = true;
    };

    /// Changes |thread| from the priority |from| to |to|, and compares what everyone is owed
    /// before and after.
    ///
    /// A change charges the running thread up to now, so what it runs between the two readings moves
    /// the lags too, by its virtual time at most. A change to the weight the thread has already comes
    /// before the first reading, which then holds everything run until then.
    auto change_weight(Thread *const thread, usize const from, usize const to) -> WeightChange {
        auto const charged_from = SteadyClock::now();
        set_priority(thread, from);
        auto const before = read_lags();
        set_priority(thread, to);
        auto const after = read_lags();
        auto const run_between = task::to_virtual_time(
            task::to_sched_duration(SteadyClock::now() - charged_from), LIGHT);

        WeightChange change;
        auto const lag = lag_in(before, thread);
        auto const scaled = lag * task::priority_to_weight(from) / task::priority_to_weight(to);
        auto const got = lag_in(after, thread);
        change.is_judged = before.running == after.running && before.switches == after.switches &&
                           lag.absolute() >= ENOUGH && lag.absolute() >= run_between * 4;
        change.scales_its_lag = (got - scaled).absolute() <= run_between + SCALED_ROUNDING;
        auto moved = SchedDuration{0};
        for (usize i = 0; i < before.count; ++i) {
            if (before.thread[i] != thread) {
                auto const by = (lag_in(after, before.thread[i]) - before.lag[i]).absolute();
                moved = std::max(moved, by);
            }
        }
        change.leaves_the_others = moved <= run_between + SCALED_ROUNDING;
        if (change.is_judged && !(change.scales_its_lag && change.leaves_the_others)) {
            log::info("fairlag: at a new weight a lag of {} ns became {}, not {}, and another's "
                      "moved by {}",
                      lag.raw(), got.raw(), scaled.raw(), moved.raw());
        }
        return change;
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

    KTEST(FairLag, AChangeOfWeightCostsNobodyElse) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no lag");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        auto const started = start_spinner(*c, task::DEFAULT_PRIORITY) &&
                             start_spinner(*c, task::DEFAULT_PRIORITY) &&
                             start_spinner(*c, task::DEFAULT_PRIORITY);

        // Of a waiting thread, and of the running one.
        usize judged[2]{};
        usize wrong[2]{};
        for (usize trial = 0; started && trial < TRIALS; ++trial) {
            auto _ = Thread::Current::sleep_for(BETWEEN_TRIALS, task::Interruptible::No);
            auto const kind = trial % 2;
            auto const lags = read_lags();
            auto *thread = lags.running;
            if (kind == 0) {
                thread = lags.thread[0];
            }
            if (thread == nullptr || judged[kind] >= CHANGES) {
                continue;
            }
            for (auto const &change:
                 {change_weight(thread, task::DEFAULT_PRIORITY, HEAVY_PRIORITY),
                  change_weight(thread, HEAVY_PRIORITY, task::DEFAULT_PRIORITY)}) {
                if (!change.is_judged) {
                    continue;
                }
                judged[kind] += 1;
                if (!(change.scales_its_lag && change.leaves_the_others)) {
                    wrong[kind] += 1;
                }
            }
        }
        log::info("fairlag: {} of {} changes of a waiting thread's weight moved a lag they should "
                  "not, and {} of {} of the running one's",
                  wrong[0], judged[0], wrong[1], judged[1]);

        auto const finished = finish(c);
        ASSERT_TRUE(started, "every spinner starts");
        EXPECT_GE(judged[0], CHANGES, "a waiting thread was owed service or owed it");
        EXPECT_GE(judged[1], CHANGES, "the running thread was owed service or owed it");
        EXPECT_LE(wrong[0], SPOILT_CHANGES_ALLOWED, "a waiting thread's service is kept");
        EXPECT_LE(wrong[1], SPOILT_CHANGES_ALLOWED, "the running thread's service is kept");
        ASSERT_TRUE(finished, "every spinner stops; leaking the case");
    }

    KTEST(FairLag, AParkedThreadIsOwedTheSameAtAnotherWeight) {
        if constexpr (!SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("Fair only: round-robin keeps no lag");
        }
        if (!can_run()) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        auto *const parker = new (mm::ALLOC_KERNEL) Parker{};
        ASSERT_NONNULL(parker, "allocate the parker's state");
        auto const spinning = start_spinner(*c, task::DEFAULT_PRIORITY);
        auto *const thread =
            Thread::spawn("fair-lag-park", parker_routine, parker, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread, "the parker starts; leaking the case");
        SchedulerTestAccess::set_slice(*thread, SchedulerTestAccess::LONG_SLICE);
        thread->set_cpu_affinity_hard(CpuMask::of(WORKERS_CPU));
        auto _ = thread->resume();

        usize wrong = 0;
        auto came_back = true;
        for (usize i = 1; i <= PARKS && came_back; ++i) {
            came_back = poll_until([parker, thread, i] {
                return parker->parks.load(std::memory_order_acquire) == i &&
                       thread->is_state_parked();
            });
            set_priority(thread, HEAVY_PRIORITY);
            parker->stop.store(i == PARKS, std::memory_order_release);
            parker->wake.signal();
            came_back = came_back && poll_until([parker, i] {
                            return parker->wakes.load(std::memory_order_acquire) == i;
                        });
            auto const scaled = parker->before * LIGHT / HEAVY;
            log::info("fairlag: parked owed {} us, and {} us once woken five times heavier, "
                      "where {} is as much service",
                      parker->before.raw() / 1000, parker->after.raw() / 1000, scaled.raw() / 1000);
            if ((parker->after - scaled).absolute() > CHARGED_ASIDE) {
                wrong += 1;
            }
            set_priority(thread, task::DEFAULT_PRIORITY);
        }

        auto const joined = came_back && join(thread);
        auto const finished = finish(c);
        ASSERT_TRUE(joined, "the parker comes back each time; leaking its state");
        delete parker;
        ASSERT_TRUE(spinning, "the spinner starts");
        EXPECT_LE(wrong, SPOILT_PARKS_ALLOWED, "a parked thread's service is kept");
        ASSERT_TRUE(finished, "the spinner stops; leaking the case");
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
