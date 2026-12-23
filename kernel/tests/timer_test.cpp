/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Timer.ForwardLatenessHoldOffAndRestartCancel: what Timer::forward() does to
// a deadline, how late a short timer fires, what a slow pass does to the next
// one, and what cancel() does to a timer that has just restarted.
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
// How late a short timer fires. SAMPLES timers of one millisecond each are
// armed one after another, at phases spread across the tick period, and the
// time each one fired after its deadline is logged. With the tick device
// periodic a timer waits for the next tick, so its lateness is spread over
// the whole period, about half of it at the median. With kernel.time.oneshot
// on the device is armed for the timer itself, and the median must be well
// under a tick; that is asserted, and only then. Under QEMU's TCG the
// figures include the host's scheduling, so the bound is loose.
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
// R, and runs B in the same pass. A must then have run once and never again,
// B's cancel() must have found A queued and stopped its next run, R, which
// nobody cancelled, must have run again, and a timer armed afterwards must
// still fire.
//
// Why an in-kernel test: Timer's arming goes through the per-CPU TimerQueue,
// which a host test cannot stand up.
#include <ours/cpu.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/tick_device.hpp>
#include <ours/time/timer.hpp>
#include <ours/time/timer_queue.hpp>

#include <algorithm>
#include <array>
#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using time::Deadline;
    using time::SteadyClock;
    using time::TickDevice;
    using time::Timer;
    using time::TimerQueue;

    constexpr auto INTERVAL = Milliseconds(10);
    /// Far enough ahead that the timer cannot fire before the cancel().
    constexpr auto FAR_AHEAD = Seconds(3600);

    constexpr usize SAMPLES = 24;
    /// What each sample asks for: a sixth of a tick.
    constexpr auto REQUESTED = Milliseconds(1);
    /// Added between samples, so that they land at different phases of the
    /// tick: 410 us against a 10 ms period drifts 4.1 % of it each time.
    constexpr auto PHASE_STEP = Microseconds(410);
    /// A sample that has not fired by now never will.
    constexpr auto LOST_AFTER = Milliseconds(200);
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
    constexpr auto TRIAL_GIVE_UP = Milliseconds(200);
    /// The most passes from A's to B's, those for a slice end aside: B's own,
    /// and a few for a device that fires a little before what it was armed for.
    constexpr u64 PASSES_TO_B = 4;

    /// A's period, and how long A is watched after it was cancelled: three
    /// ticks of a periodic device, so that a timer left queued runs again.
    constexpr auto RESTART_PERIOD = Milliseconds(2);
    constexpr auto WATCH_AFTER_CANCEL = Milliseconds(30);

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

    /// Arms one timer for REQUESTED from now and waits for it. False if it
    /// had not fired LOST_AFTER past its deadline; |lateness| is then unset.
    auto sample_lateness(Duration &lateness) -> bool {
        Fired fired;
        Timer timer;
        auto *const pf = &fired;
        auto const deadline = SteadyClock::now() + REQUESTED;
        timer.activate(Deadline::at(deadline), [pf](Timer *) {
            pf->at = SteadyClock::now();
            pf->done.store(true, std::memory_order_release);
            return Timer::HandlerResult::Handled;
        });

        auto const give_up = deadline + LOST_AFTER;
        auto const arrived = [&] {
            while (!fired.done.load(std::memory_order_acquire)) {
                if (SteadyClock::now() >= give_up) {
                    return false;
                }
                arch::spin_hint();
            }
            return true;
        }();

        // Either way: waits out a handler still running, after which |fired|
        // and |timer| are the test's again.
        auto _ = timer.cancel();
        if (arrived) {
            lateness = fired.at - deadline;
        }
        return arrived;
    }

    auto check_lateness() -> void {
        // A difference and not the count since boot: another test (tickreplace.test)
        // refuses deadlines on purpose, and would fail this one if it ran first.
        auto const refused_before = TimerQueue::num_refused_programs();

        std::array<Duration, SAMPLES> lateness{};
        usize num_fired = 0;
        for (usize i = 0; i < SAMPLES; ++i) {
            // Moves the next sample to another phase of the tick period.
            auto const until = SteadyClock::now() + PHASE_STEP * static_cast<Duration::rep>(i);
            while (SteadyClock::now() < until) {
                arch::spin_hint();
            }
            if (sample_lateness(lateness[num_fired])) {
                num_fired += 1;
            }
        }
        EXPECT_EQ(num_fired, SAMPLES, "every timer fired");
        if (num_fired == 0) {
            return;
        }

        std::sort(lateness.begin(), lateness.begin() + static_cast<isize>(num_fired));
        auto const median = lateness[num_fired / 2];
        auto const oneshot = TickDevice::Current::is_mode_oneshot();
        char const *device_mode = "periodic";
        if (oneshot) {
            device_mode = "one-shot";
        }
        log::info("timer:   {} us timers fired {} to {} us late, median {} us ({} samples, "
                  "tick device {})",
                  duration_cast<Microseconds>(REQUESTED).count(),
                  duration_cast<Microseconds>(lateness[0]).count(),
                  duration_cast<Microseconds>(lateness[num_fired - 1]).count(),
                  duration_cast<Microseconds>(median).count(), num_fired, device_mode);
        EXPECT_GE(lateness[0], Duration::zero(), "none fired before its deadline");

        if (oneshot) {
            EXPECT_LT(median, ONESHOT_MEDIAN_LIMIT,
                      "one-shot: the median lateness is under a fifth of a tick");
        }

        // On every CPU while this ran, not only for these samples.
        EXPECT_EQ(TimerQueue::num_refused_programs(), refused_before,
                  "no tick device refused a deadline meanwhile");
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
            TimerQueue::get().set_preemption_deadline(SteadyClock::now() + 2 * TRIAL_GIVE_UP);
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

        auto const arrived = wait_for(trial.b_done, SteadyClock::now() + TRIAL_GIVE_UP);

        // Either way: waits out a handler still running. A first: it arms B.
        auto _ = a.cancel();
        auto _ = b.cancel();
        return arrived;
    }

    auto check_hold_off() -> void {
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
        u64 pass_of_r = 0;
        u64 pass_of_b = 0;
        bool cancel_stopped_next_run = false;
        std::atomic<bool> b_done{false};
        std::atomic<bool> c_done{false};
    };

    auto check_restart_cancel() -> void {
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
                pt->pass_of_r = TimerQueue::num_runs(pt->cpu);
                pt->r_runs.fetch_add(1, std::memory_order_relaxed);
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

        auto const b_ran = wait_for(trial.b_done, SteadyClock::now() + TRIAL_GIVE_UP);
        EXPECT_TRUE(b_ran, "restart: the timer that cancels ran");
        if (b_ran) {
            EXPECT_TRUE(trial.a_runs_seen_by_b == 1 && trial.r_runs_seen_by_b == 1 &&
                            trial.pass_of_a == trial.pass_of_b &&
                            trial.pass_of_r == trial.pass_of_b,
                        "restart: both restarting timers ran, in the same pass as the third");
            EXPECT_TRUE(trial.cancel_stopped_next_run,
                        "restart: cancelling the restarted timer stops its next run");
        }

        // A cancelled timer that stayed queued would run again within a period.
        auto const watch_until = SteadyClock::now() + WATCH_AFTER_CANCEL;
        while (SteadyClock::now() < watch_until) {
            arch::spin_hint();
        }
        EXPECT_TRUE(trial.a_runs.load(std::memory_order_relaxed) == 1 && !a.is_linked(),
                    "restart: the cancelled timer is out of the queue and never ran again");
        EXPECT_GE(trial.r_runs.load(std::memory_order_relaxed), u32{2},
                  "restart: the timer nobody cancelled ran again");

        // All out of the way before the check that the queue still works.
        auto _ = a.cancel();
        auto _ = r.cancel();
        auto _ = b.cancel();

        Timer c;
        c.activate(Deadline::at(SteadyClock::now() + REQUESTED), [pt](Timer *) {
            pt->c_done.store(true, std::memory_order_release);
            return Timer::HandlerResult::Handled;
        });
        EXPECT_TRUE(wait_for(trial.c_done, SteadyClock::now() + TRIAL_GIVE_UP),
                    "restart: a timer armed afterwards still fires");
        auto _ = c.cancel();
    }

    KTEST(Timer, ForwardLatenessHoldOffAndRestartCancel) {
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

        check_lateness();
        check_hold_off();
        check_restart_cancel();
    }
} // namespace
} // namespace ours
