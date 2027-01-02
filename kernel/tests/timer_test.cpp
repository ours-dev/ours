/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The tests of Timer: what Timer::forward() does to a deadline, that a short
// timer is armed for and fires, how late it fires, what a slow pass does to
// the next one, and what cancel() does to a timer that has just restarted.
//
// Timer::forward(), the arithmetic a periodic timer keeps its phase by. It
// moves a deadline on by whole intervals until it is ahead of `now`, and
// answers how many deadlines that passed. A deadline equal to `now` is due --
// the queue runs a timer whose deadline is at or before now -- so it counts
// as passed and moves. The lockup heartbeat and the sampler's timers call forward()
// from their own handler, which can run at exactly the deadline; one that
// stayed put would be popped again by the same expiry pass. The timer is
// armed far in the future and cancelled at once: cancel() leaves the
// deadline in place, which is the only way to give a Timer a deadline without
// leaving it in a queue, and forward() refuses a queued timer.
//
// That a short timer is armed for and fires. SAMPLES timers of one millisecond
// each are armed one after another, at phases spread across the tick period:
// each fires, none before its deadline, and with kernel.time.oneshot on the
// device is armed for the deadline, or for the end of a hold-off that runs
// past it, as soon as the timer is started. That is read from the queue's
// record, so it holds however slowly the machine runs.
//
// How late a short timer fires. The same timers, and the time each one fired
// after its deadline, which is logged. With the tick device periodic a timer
// waits for the next tick, so its lateness is spread over the whole period,
// about half of it at the median. One-shot, the median must be well under a
// tick. This is the one check of what the device does with what it was armed
// for, and it measures the host as much as the kernel: under QEMU's TCG the
// figures include the host's scheduling. A CI runner leaves it out
// (KTEST_SKIPPED in tools/ours/ci.py).
//
// What a slow pass does to the next one. A pass that ran a callback holds the
// timers off for as long as it took (TimerQueue::m_hold_off_until), so that
// the thread it interrupted is left as much time as the callbacks took. Timer
// A's callback takes two milliseconds, and arms timer B from inside, due one
// and a half milliseconds in: B falls due during A's pass and cannot be part
// of it, however late A's own interrupt came. B must then run no sooner than
// about the length of that pass after the pass ended. This is also what the
// hold-off costs every other timer on the CPU, said as a number.
//
// The hold-off is on the timers and not on the interrupt: the end of a slice
// still interrupts, and that pass must leave B alone. In half of the trials the
// running thread's slice ends with A's pass, so that its interrupt comes at
// once. And the device must be armed for the end of the hold-off, not for B: a
// few passes from A to B, not one interrupt after another until B may run.
//
// It needs kernel.time.oneshot; with the device periodic it is skipped.
//
// What cancel() does to a timer that has just restarted. A timer whose handler
// returns Restart goes back into its set at once, without the device being
// armed for it: the pass arms the device once, when it is done. A handler later
// in the same pass can cancel it there. Timers A and R restart every two
// milliseconds; timer B, due after both, cancels A from its handler. Interrupts
// stay off until all three are due, so the one interrupt that comes runs A, runs
// R, and runs B in the same pass. B's cancel() must have found A queued and
// stopped its next run, R, which nobody cancelled, must run again, and a timer
// armed after that must still fire. By then A must have run only once: the last
// timer is due a period after it was armed, later than any run A had left, so
// how slowly the machine runs does not matter.
//
// Why an in-kernel test: Timer's arming goes through the per-CPU TimerQueue,
// which a host test cannot stand up.
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/tick_device.hpp>
#include <ours/time/timer.hpp>
#include <ours/time/timer_queue.hpp>

#include <algorithm>
#include <array>
#include <atomic>

#include "timer_queue_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <ustl/option.hpp>

namespace ours {
namespace {
    using time::Deadline;
    using time::SteadyClock;
    using time::TickDevice;
    using time::Timer;
    using time::TimerQueue;
    using time::TimerQueueTestAccess;

    constexpr auto INTERVAL = Milliseconds(10);
    /// Far enough ahead that the timer cannot fire before the cancel().
    constexpr auto FAR_AHEAD = Seconds(3600);

    constexpr usize SAMPLES = 24;
    /// What each sample asks for: a sixth of a tick.
    constexpr auto REQUESTED = Milliseconds(1);
    /// Added between samples, so that they land at different phases of the
    /// tick: 410 us against a 10 ms period drifts 4.1 % of it each time.
    constexpr auto PHASE_STEP = Microseconds(410);
    /// What has not fired this long after it should have is taken for lost. Only a failing run
    /// waits it out: how late a timer may be is judged by the lateness test alone.
    constexpr auto LOST_AFTER = Seconds(5);
    /// Where the median of the lateness must lie when the device is one-shot:
    /// a fifth of a tick. Periodic puts it near half a tick.
    constexpr auto ONESHOT_MEDIAN_LIMIT = Milliseconds(2);

    /// How long A's callback runs, and when in it B is due.
    constexpr auto SLOW_PASS = Milliseconds(2);
    constexpr auto B_AFTER_A = Microseconds(1500);
    /// B must come at least this long after A's pass ended: nine tenths of the
    /// pass, for the clock reads at either end of it.
    constexpr auto HELD_AT_LEAST = Microseconds(1800);
    /// Of each kind, with the slice ending and without.
    constexpr usize HOLD_OFF_TRIALS = 6;
    /// How far ahead the slice's end is put so that none comes in a trial.
    constexpr auto NO_SLICE_END_FOR = Milliseconds(400);
    /// The most passes from A's to B's, those for a slice end aside: B's own,
    /// and a few for a device that fires a little before what it was armed for.
    constexpr u64 PASSES_TO_B = 4;

    /// The period of A and of R.
    constexpr auto RESTART_PERIOD = Milliseconds(2);

    auto idle(Timer *) -> Timer::HandlerResult {
        return Timer::HandlerResult::Handled;
    }

    /// Forwards a timer whose deadline is |deadline| to |now|, and checks the
    /// count and where the deadline ended up. The case's name doubles as the
    /// assertion's message, passed as a format argument: a message is a
    /// consteval format string, so a runtime name cannot be one.
    auto check_forward(char const *const name, TimePoint<> const deadline, TimePoint<> const now,
                       u64 const expect_overrun, TimePoint<> const expect_deadline) -> void {
        Timer timer;
        timer.activate(Deadline::at(deadline), idle);
        auto _ = timer.cancel();

        auto const overrun = timer.forward(now, INTERVAL);
        auto const moved_to = timer.deadline().when();
        auto const moved = overrun == expect_overrun && moved_to == expect_deadline;
        if (!moved) {
            log::error("timer:   {}: overrun {} (want {}), deadline moved by {} ns (want {})", name,
                       overrun, expect_overrun, (moved_to - deadline).count(),
                       (expect_deadline - deadline).count());
        }
        EXPECT_TRUE(moved, "{}", name);
    }

    /// Written by the timer's handler, in the timer interrupt, and read by the
    /// test once |done| says so.
    struct Fired {
        TimePoint<> at;
        std::atomic<bool> done{false};
    };

    /// Spins until |done| is set, or |give_up| passes. Whether it was set.
    auto wait_for(std::atomic<bool> const &done, TimePoint<> const give_up) -> bool {
        while (!done.load(std::memory_order_acquire)) {
            if (SteadyClock::now() >= give_up) {
                return false;
            }
            arch::spin_hint();
        }
        return true;
    }

    /// What one short timer did.
    struct Sample {
        /// How long after its deadline it fired, none if it had not by LOST_AFTER past it.
        ustl::Option<Duration> lateness;
        /// Whether the device, once the timer was started, was armed for its deadline or sooner,
        /// or for the end of a hold-off that runs past it.
        bool armed_in_time;
    };

    /// Arms one timer for REQUESTED from now and waits for it.
    auto take_sample() -> Sample {
        Fired fired;
        Timer timer;
        auto *const pf = &fired;
        Sample sample{.lateness = ustl::NONE, .armed_in_time = false};
        TimePoint<> deadline;
        {
            // The queue read is the one the timer went on, and no pass arms it in between.
            arch::AutoInterruptDisabler const no_interrupts;
            deadline = SteadyClock::now() + REQUESTED;
            timer.activate(Deadline::at(deadline), [pf](Timer *) {
                pf->at = SteadyClock::now();
                pf->done.store(true, std::memory_order_release);
                return Timer::HandlerResult::Handled;
            });
            // A slice end nearer than the timer passes this whatever activate() did, which is why
            // many samples are taken and each must pass.
            auto const arming = TimerQueueTestAccess::arming_of(Cpu::id());
            sample.armed_in_time =
                arming.armed_for && *arming.armed_for <= std::max(deadline, arming.held_off_until);
        }

        auto const arrived = wait_for(fired.done, deadline + LOST_AFTER);

        // Either way: waits out a handler still running, after which |fired|
        // and |timer| are the test's again.
        auto _ = timer.cancel();
        if (arrived) {
            sample.lateness = fired.at - deadline;
        }
        return sample;
    }

    /// What SAMPLES short timers did.
    struct Samples {
        /// Of the ones that fired, the least late first.
        std::array<Duration, SAMPLES> lateness{};
        usize num_fired = 0;
        usize num_armed_in_time = 0;
    };

    auto take_samples() -> Samples {
        Samples samples;
        for (usize i = 0; i < SAMPLES; ++i) {
            // Moves the next sample to another phase of the tick period.
            auto const until = SteadyClock::now() + PHASE_STEP * static_cast<Duration::rep>(i);
            while (SteadyClock::now() < until) {
                arch::spin_hint();
            }
            auto const sample = take_sample();
            if (sample.armed_in_time) {
                samples.num_armed_in_time += 1;
            }
            if (sample.lateness) {
                samples.lateness[samples.num_fired] = *sample.lateness;
                samples.num_fired += 1;
            }
        }
        if (samples.num_fired == 0) {
            return samples;
        }

        std::sort(samples.lateness.begin(),
                  samples.lateness.begin() + static_cast<isize>(samples.num_fired));
        char const *device_mode = "periodic";
        if (TickDevice::Current::is_mode_oneshot()) {
            device_mode = "one-shot";
        }
        log::info("timer:   {} us timers fired {} to {} us late, median {} us ({} samples, "
                  "tick device {})",
                  duration_cast<Microseconds>(REQUESTED).count(),
                  duration_cast<Microseconds>(samples.lateness[0]).count(),
                  duration_cast<Microseconds>(samples.lateness[samples.num_fired - 1]).count(),
                  duration_cast<Microseconds>(samples.lateness[samples.num_fired / 2]).count(),
                  samples.num_fired, device_mode);
        return samples;
    }

    KTEST(Timer, ForwardMovesByWholeIntervals) {
        auto const deadline = SteadyClock::now() + FAR_AHEAD;

        check_forward("before the deadline: nothing moves", deadline, deadline - Milliseconds(1), 0,
                      deadline);
        check_forward("exactly at the deadline: one interval", deadline, deadline, 1,
                      deadline + INTERVAL);
        check_forward("half an interval late: one interval", deadline, deadline + INTERVAL / 2, 1,
                      deadline + INTERVAL);
        check_forward("exactly on the next deadline: two intervals", deadline, deadline + INTERVAL,
                      2, deadline + 2 * INTERVAL);
        check_forward("two and a half intervals late: three intervals", deadline,
                      deadline + 5 * INTERVAL / 2, 3, deadline + 3 * INTERVAL);
    }

    KTEST(Timer, ShortTimersArmTheDeviceAndFire) {
        // A difference and not the count since boot: another test (tickreplace.test)
        // refuses deadlines on purpose, and would fail this one if it ran first.
        auto const refused_before = TimerQueue::num_refused_programs();

        auto const samples = take_samples();
        EXPECT_EQ(samples.num_fired, SAMPLES, "every timer fired");
        if (samples.num_fired != 0) {
            EXPECT_GE(samples.lateness[0], Duration::zero(), "none fired before its deadline");
        }
        // In Periodic mode the queue records a deadline the device does not follow.
        if (TickDevice::Current::is_mode_oneshot()) {
            EXPECT_EQ(samples.num_armed_in_time, SAMPLES,
                      "one-shot: the device was armed for each timer's deadline");
        }
        // On every CPU while this ran, not only for these samples.
        EXPECT_EQ(TimerQueue::num_refused_programs(), refused_before,
                  "no tick device refused a deadline meanwhile");
    }

    KTEST(Timer, OneShotLatenessIsUnderAFifthOfATick) {
        if (!TickDevice::Current::is_mode_oneshot()) {
            KTEST_SKIP("a periodic device fires timers at its ticks");
        }

        auto const samples = take_samples();
        EXPECT_EQ(samples.num_fired, SAMPLES, "every timer fired");
        if (samples.num_fired == 0) {
            return;
        }
        EXPECT_LT(samples.lateness[samples.num_fired / 2], ONESHOT_MEDIAN_LIMIT,
                  "the median lateness is under a fifth of a tick");
    }

    /// Written by the two callbacks, in the timer interrupt, and read by the
    /// test once |b_done| says so.
    struct SlowPass {
        Timer *b = nullptr;
        /// Whether A's callback ends the running thread's slice with its pass.
        bool end_slice = false;
        TimePoint<> a_ended;
        TimePoint<> b_began;
        /// This CPU's counts of passes and of slice ends, read in A's callback
        /// and again in B's.
        CpuNum cpu = 0;
        u64 pass_of_a = 0;
        u64 pass_of_b = 0;
        u64 slice_ends_at_a = 0;
        u64 slice_ends_at_b = 0;
        std::atomic<bool> b_done{false};
    };

    /// One trial: arms A, which arms B, and waits for B. False if it did not
    /// come.
    auto run_slow_pass(SlowPass &trial) -> bool {
        auto *const pt = &trial;
        Timer a;
        Timer b;
        trial.b = &b;
        {
            // No slice ends in the trial but the one it asks for. One that ended in A's pass would
            // have the interrupt's exit reschedule, and that sets a new deadline over the trial's.
            arch::AutoInterruptDisabler const no_interrupts;
            TimerQueue::get().set_preemption_deadline(SteadyClock::now() + NO_SLICE_END_FOR);
        }
        a.activate(Deadline::at(SteadyClock::now() + Milliseconds(1)), [pt](Timer *) {
            auto const began = SteadyClock::now();
            pt->cpu = Cpu::id();
            pt->pass_of_a = TimerQueue::num_runs(pt->cpu);
            pt->slice_ends_at_a = TimerQueue::num_preemption_deadlines_passed(pt->cpu);
            pt->b->activate(Deadline::at(began + B_AFTER_A), [pt](Timer *) {
                pt->b_began = SteadyClock::now();
                pt->pass_of_b = TimerQueue::num_runs(pt->cpu);
                pt->slice_ends_at_b = TimerQueue::num_preemption_deadlines_passed(pt->cpu);
                pt->b_done.store(true, std::memory_order_release);
                return Timer::HandlerResult::Handled;
            });
            while (SteadyClock::now() < began + SLOW_PASS) {
                arch::spin_hint();
            }
            pt->a_ended = SteadyClock::now();
            if (pt->end_slice) {
                // The interrupt's exit reschedules, which sets the next one.
                TimerQueue::get().set_preemption_deadline(pt->a_ended);
            }
            return Timer::HandlerResult::Handled;
        });

        auto const arrived = wait_for(trial.b_done, SteadyClock::now() + LOST_AFTER);

        // Either way: waits out a handler still running. A first: it arms B.
        auto _ = a.cancel();
        auto _ = b.cancel();
        return arrived;
    }

    KTEST(Timer, SlowPassHoldsOffTheNext) {
        // In Periodic mode the device is not armed for a timer's deadline, so
        // nothing comes before the next tick, hold-off or not.
        if (!TickDevice::Current::is_mode_oneshot()) {
            KTEST_SKIP("the hold-off check needs kernel.time.oneshot");
        }

        usize ran = 0;
        usize held = 0;
        usize slice_ended = 0;
        u64 most_passes = 0;
        Duration shortest = Duration::max();
        for (usize i = 0; i < 2 * HOLD_OFF_TRIALS; ++i) {
            SlowPass trial;
            trial.end_slice = i % 2 != 0;
            if (!run_slow_pass(trial)) {
                break;
            }
            ran += 1;

            auto const gap = trial.b_began - trial.a_ended;
            auto const slice_ends = trial.slice_ends_at_b - trial.slice_ends_at_a;
            auto const passes = trial.pass_of_b - trial.pass_of_a;
            shortest = std::min(shortest, gap);
            most_passes = std::max(most_passes, passes - std::min(passes, slice_ends));
            if (gap >= HELD_AT_LEAST) {
                held += 1;
            }
            if (trial.end_slice && slice_ends != 0) {
                slice_ended += 1;
            }
        }
        EXPECT_EQ(ran, 2 * HOLD_OFF_TRIALS, "both timers of every trial fired");
        if (ran == 0) {
            return;
        }
        log::info("timer:   after a {} us pass, the next timer ran {} us later at the soonest "
                  "({} trials, {} passes to it at the most)",
                  duration_cast<Microseconds>(SLOW_PASS).count(),
                  duration_cast<Microseconds>(shortest).count(), ran, most_passes);
        EXPECT_EQ(held, ran, "no timer ran sooner than about the pass's own length after it");
        EXPECT_EQ(slice_ended, HOLD_OFF_TRIALS,
                  "the slice ended between the pass and the timer it held, where asked to");
        EXPECT_LE(most_passes, PASSES_TO_B, "the device was armed for the end of the hold-off");
    }

    /// Written by the callbacks, in the timer interrupt, and read by the test
    /// once |b_done| says so.
    struct RestartCancel {
        Timer *a = nullptr;
        CpuNum cpu = 0;
        std::atomic<u32> a_runs{0};
        std::atomic<u32> r_runs{0};
        u32 a_runs_seen_by_b = 0;
        u32 r_runs_seen_by_b = 0;
        u64 pass_of_a = 0;
        /// The pass of R's first run.
        u64 pass_of_r = 0;
        u64 pass_of_b = 0;
        bool cancel_stopped_next_run = false;
        std::atomic<bool> b_done{false};
        std::atomic<bool> r_ran_again{false};
        std::atomic<bool> c_done{false};
    };

    KTEST(Timer, CancelStopsARestartedTimer) {
        RestartCancel trial;
        auto *const pt = &trial;
        Timer a;
        Timer r;
        Timer b;
        trial.a = &a;
        {
            // All on this CPU's queue, and the interrupt for them taken here
            // once they are due: the thread must not move, and nothing may
            // interrupt it before then.
            arch::AutoInterruptDisabler const no_interrupts;
            trial.cpu = Cpu::id();
            auto const a_due = SteadyClock::now() + Microseconds(200);
            a.activate(Deadline::at(a_due), [pt](Timer *self) {
                pt->pass_of_a = TimerQueue::num_runs(pt->cpu);
                pt->a_runs.fetch_add(1, std::memory_order_relaxed);
                auto _ = self->forward(SteadyClock::now(), RESTART_PERIOD);
                return Timer::HandlerResult::Restart;
            });
            r.activate(Deadline::at(a_due + Microseconds(1)), [pt](Timer *self) {
                if (pt->r_runs.fetch_add(1, std::memory_order_relaxed) == 0) {
                    pt->pass_of_r = TimerQueue::num_runs(pt->cpu);
                } else {
                    pt->r_ran_again.store(true, std::memory_order_release);
                }
                auto _ = self->forward(SteadyClock::now(), RESTART_PERIOD);
                return Timer::HandlerResult::Restart;
            });
            b.activate(Deadline::at(a_due + Microseconds(2)), [pt](Timer *) {
                pt->pass_of_b = TimerQueue::num_runs(pt->cpu);
                pt->a_runs_seen_by_b = pt->a_runs.load(std::memory_order_relaxed);
                pt->r_runs_seen_by_b = pt->r_runs.load(std::memory_order_relaxed);
                pt->cancel_stopped_next_run = pt->a->cancel();
                pt->b_done.store(true, std::memory_order_release);
                return Timer::HandlerResult::Handled;
            });

            auto const both_due = a_due + Microseconds(50);
            while (SteadyClock::now() < both_due) {
                arch::spin_hint();
            }
        }

        auto const b_ran = wait_for(trial.b_done, SteadyClock::now() + LOST_AFTER);
        EXPECT_TRUE(b_ran, "restart: the timer that cancels ran");
        if (b_ran) {
            EXPECT_TRUE(trial.a_runs_seen_by_b == 1 && trial.r_runs_seen_by_b == 1 &&
                            trial.pass_of_a == trial.pass_of_b &&
                            trial.pass_of_r == trial.pass_of_b,
                        "restart: both restarting timers ran, in the same pass as the third");
            EXPECT_TRUE(trial.cancel_stopped_next_run,
                        "restart: cancelling the restarted timer stops its next run");
        }

        EXPECT_TRUE(wait_for(trial.r_ran_again, SteadyClock::now() + LOST_AFTER),
                    "restart: the timer nobody cancelled ran again");
        auto _ = r.cancel();
        auto _ = b.cancel();

        // Due a whole period from now, so after any deadline A could have restarted for: once this
        // one has fired, an A left in the queue has run.
        Timer c;
        c.activate(Deadline::at(SteadyClock::now() + RESTART_PERIOD), [pt](Timer *) {
            pt->c_done.store(true, std::memory_order_release);
            return Timer::HandlerResult::Handled;
        });
        EXPECT_TRUE(wait_for(trial.c_done, SteadyClock::now() + LOST_AFTER),
                    "restart: a timer armed afterwards still fires");
        EXPECT_TRUE(trial.a_runs.load(std::memory_order_relaxed) == 1 && !a.is_linked(),
                    "restart: the cancelled timer is out of the queue and never ran again");

        auto _ = a.cancel();
        auto _ = c.cancel();
    }

    KTEST(Timer, DeadlineInfiniteSaturatesWithSlack) {
        auto const inf_plain = Deadline::infinite();
        EXPECT_EQ(inf_plain.when(), INFINITE_TIME, "infinite() when is INFINITE_TIME");
        EXPECT_EQ(inf_plain.latest(), INFINITE_TIME, "infinite() latest is INFINITE_TIME");

        auto const inf_slack = Deadline::at(INFINITE_TIME, time::TimeSlack(Milliseconds(50)));
        EXPECT_EQ(inf_slack.latest(), INFINITE_TIME,
                  "INFINITE_TIME + positive slack saturates at INFINITE_TIME without overflow");

        auto const near_inf =
            Deadline::at(INFINITE_TIME - Nanoseconds(5), time::TimeSlack(Nanoseconds(10)));
        EXPECT_EQ(near_inf.latest(), INFINITE_TIME,
                  "near-infinite deadline + overflowing slack saturates at INFINITE_TIME");

        auto const normal =
            Deadline::at(TimePoint<>(Nanoseconds(1000)), time::TimeSlack(Nanoseconds(250)));
        EXPECT_EQ(normal.latest(), TimePoint<>(Nanoseconds(1250)),
                  "ordinary deadline + slack adds exactly");

        auto const neg_slack =
            Deadline::at(TimePoint<>(Nanoseconds(1000)), time::TimeSlack(Nanoseconds(-100)));
        EXPECT_EQ(neg_slack.latest(), TimePoint<>(Nanoseconds(1000)),
                  "negative slack does not move latest() earlier than when()");
    }

    /// Proves Timer::cancel() returns false whenever a callback invocation is in flight on another
    /// CPU, even if the in-flight callback self-rearmed the timer before cancel() acquired the
    /// queue lock.
    KTEST(Timer, ConcurrentSelfRearmCancelReturnsFalse) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least 2 CPUs to run handler and cancel concurrently");
        }

        struct SelfRearmState {
            Timer timer;
            std::atomic<bool> armed{false};
            std::atomic<bool> rearmed_in_handler{false};
            std::atomic<bool> handler_exited{false};
            std::atomic<u32> invocations{0};
            std::atomic<bool> worker_done{false};
            std::atomic<bool> canceller_done{false};
            bool reached_rearm = false;
            bool cancel_result = true;
            bool exited_before_return = false;
        };

        auto *const state = new (mm::ALLOC_KERNEL) SelfRearmState{};
        ASSERT_NONNULL(state, "allocate self-rearm cancel test state");

        auto const worker_cpu = static_cast<CpuNum>(num_cpus - 1);
        auto const caller_cpu = CpuNum(0);

        auto *const worker = task::Thread::spawn(
            "timer-rearm-worker",
            [](void *arg) -> i32 {
                auto &s = *static_cast<SelfRearmState *>(arg);
                s.timer.activate(
                    Deadline::at(SteadyClock::now() + Milliseconds(1)),
                    [ps = &s](Timer *self) -> Timer::HandlerResult {
                        auto const n = ps->invocations.fetch_add(1, std::memory_order_acq_rel);
                        if (n == 0) {
                            // Self-rearm far in the future while still in flight, then
                            // signal the cancelling CPU and hold until it cancels.
                            self->activate(Deadline::at(SteadyClock::now() + Seconds(60)),
                                           [ps](Timer *) -> Timer::HandlerResult {
                                               ps->invocations.fetch_add(1,
                                                                         std::memory_order_relaxed);
                                               return Timer::HandlerResult::Handled;
                                           });
                            ps->rearmed_in_handler.store(true, std::memory_order_release);
                            auto const limit = SteadyClock::now() + Seconds(2);
                            while (!self->is_cancelled() && SteadyClock::now() < limit) {
                                arch::spin_hint();
                            }
                            ps->handler_exited.store(true, std::memory_order_release);
                        }
                        return Timer::HandlerResult::Handled;
                    });
                s.armed.store(true, std::memory_order_release);
                auto const limit = SteadyClock::now() + LOST_AFTER;
                while (!s.handler_exited.load(std::memory_order_acquire) &&
                       SteadyClock::now() < limit) {
                    auto _ =
                        task::Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
                }
                s.worker_done.store(true, std::memory_order_release);
                return 0;
            },
            state, task::DEFAULT_PRIORITY);
        if (worker == nullptr) {
            delete state;
            FAIL("spawn self-rearm worker");
        }
        worker->set_cpu_affinity_hard(CpuMask::of(worker_cpu));
        auto _ = worker->detach();
        auto _ = worker->resume();

        // Run cancel() from a thread pinned to caller_cpu so it executes concurrently with the
        // in-flight callback on worker_cpu without changing the test runner thread's affinity.
        auto *const canceller = task::Thread::spawn(
            "timer-rearm-cancel",
            [](void *arg) -> i32 {
                auto &s = *static_cast<SelfRearmState *>(arg);
                s.reached_rearm = wait_for(s.rearmed_in_handler, SteadyClock::now() + LOST_AFTER);
                s.cancel_result = s.timer.cancel();
                s.exited_before_return = s.handler_exited.load(std::memory_order_acquire);
                s.canceller_done.store(true, std::memory_order_release);
                return 0;
            },
            state, task::DEFAULT_PRIORITY);
        if (canceller == nullptr) {
            FAIL("spawn self-rearm canceller; leaking state");
        }
        canceller->set_cpu_affinity_hard(CpuMask::of(caller_cpu));
        auto _ = canceller->detach();
        auto _ = canceller->resume();

        auto const cancel_finished =
            wait_for(state->canceller_done, SteadyClock::now() + LOST_AFTER);
        auto const worker_finished = wait_for(state->worker_done, SteadyClock::now() + LOST_AFTER);
        ASSERT_TRUE(cancel_finished && worker_finished, "worker and canceller threads finished");

        EXPECT_TRUE(state->reached_rearm, "callback fired and self-rearmed on worker CPU");
        EXPECT_FALSE(state->cancel_result,
                     "cancel() must return false when a self-rearming callback was in flight");
        EXPECT_TRUE(state->exited_before_return,
                    "cancel() waited for the in-flight callback to exit");
        EXPECT_FALSE(state->timer.is_linked(), "the re-armed timer was unlinked by cancel()");
        EXPECT_EQ(state->invocations.load(std::memory_order_acquire), u32{1},
                  "the re-armed second invocation never ran");

        delete state;
    }
} // namespace
} // namespace ours
