/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Preempt.SlicesEndAtTheDeadline: a slice ends at its CPU's preemption deadline, a slot in the
// CPU's timer queue, and nothing else ends it. Two threads spin on the highest online CPU for a
// second, and each looks around all the while, with interrupts off. What it checks:
//
//   - the CPU's deadline is set whenever a spinner runs, never more than a slice ahead, and the
//     device is armed for it or for something earlier: a CPU whose deadline has passed picks anew
//     before a thread runs on;
//   - a spinner goes on after its slice only while the one that waits owes service;
//   - the two take turns, and most turns are a whole slice long;
//   - a timer due before the slice ends has the device armed for it, and fires;
//   - no other CPU passes preemption deadlines at the rate of its slices: an idle thread has no
//     slice, so an idle CPU is woken by its timers alone;
//   - two threads handing a token back and forth on that CPU set its deadline once per switch: a
//     switch consumes the request for it, and no second reschedule follows to pick the same thread
//     again.
//
// How long a turn lasts at most is not judged. It ends once the timer interrupt has come, and how
// late that is is the machine's doing: a host puts off the timers of an emulated CPU, or lets it
// stand still for longer than a slice. Under Fair what one spinner ran too long is given back to
// the other, so that one is late by both. How late a timer fires is the Timer suite's to judge.
//
// Why an in-kernel test: the preemption deadline is the scheduler's and the timer queue's own, and
// what holds at each moment of a turn is only visible from a thread that the scheduler in question
// preempts.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/semaphore.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer.hpp>
#include <ours/time/timer_queue.hpp>

#include <algorithm>
#include <atomic>

#include "scheduler_test_access.hpp"
#include "timer_queue_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::SchedulerTestAccess;
    using task::Thread;
    using time::TimerQueueTestAccess;

    constexpr auto WINDOW = Milliseconds(1000);
    constexpr auto LOST_AFTER = Seconds(5);
    /// How much shorter than a slice a turn may be and still count as a whole one.
    constexpr auto EARLY = Milliseconds(1);
    /// How far ahead the probe timer is due. It is armed only while the slice has at least
    /// PROBE_BEFORE left, so that it is the earlier of the two by far.
    constexpr auto PROBE_IN = Milliseconds(1);
    constexpr auto PROBE_BEFORE = Milliseconds(4);
    static_assert(PROBE_IN < PROBE_BEFORE && PROBE_BEFORE < task::TARGETED_LATENCY,
                  "the probe is due within a slice");
    /// How many preemption deadlines another CPU may pass in the window: what
    /// runs there may outlast a slice now and then. An idle thread given a
    /// slice would pass one every slice.
    constexpr auto MAX_OTHER_PASSES = static_cast<u64>(WINDOW / task::TARGETED_LATENCY / 8);
    constexpr usize NUM_SPINNERS = 2;

    constexpr auto SLICE = Nanoseconds(task::scheduling_period().raw());

    /// What a spinner sees of its CPU at one moment.
    struct Look {
        TimePoint<> at;
        TimePoint<> deadline;
        /// What the CPU's timer device is armed for.
        TimePoint<> armed_for;
        u64 num_passed = 0;
        usize num_switches = 0;
    };

    /// What the spinners saw over the window.
    struct Findings {
        usize num_turns = 0;
        usize num_whole = 0;
        /// Looks that found no deadline, or one more than a slice ahead.
        usize num_unbounded = 0;
        /// Looks that found the device armed for later than the deadline.
        usize num_unarmed = 0;
        /// Deadlines that passed with a spinner going on, and those of them after which the one
        /// that waits owed nothing.
        usize num_went_on = 0;
        usize num_kept_waiting = 0;
    };

    struct Probe {
        std::atomic<bool> wanted{false};
        time::Timer timer;
        TimePoint<> due;
        /// What the device was armed for once the timer was.
        TimePoint<> armed_for = INFINITE_TIME;
        std::atomic<bool> fired{false};
        TimePoint<> fired_at;
    };

    /// The test's state, on the heap and freed only once every thread and the timer that read it
    /// are done with it.
    struct State {
        std::atomic<bool> stop{false};
        CpuNum cpu = INVALID_CPU_NUM;
        Thread *spinners[NUM_SPINNERS]{};
        Probe probe;

        /// Below: written by the spinners with interrupts off. They share a CPU, so one look is
        /// over before another begins. Read once both are joined.
        Findings findings;
        Thread const *runner = nullptr;
        TimePoint<> turn_began;
        Look last;
    };

    auto probe_expired(Probe *const probe, time::Timer *) -> time::Timer::HandlerResult {
        probe->fired_at = time::SteadyClock::now();
        probe->fired.store(true, std::memory_order_release);
        return time::Timer::HandlerResult::Handled;
    }

    /// Arms the probe on the calling CPU's queue, with interrupts off.
    auto arm_probe(Probe &probe) -> void {
        probe.due = time::SteadyClock::now() + PROBE_IN;
        probe.timer.activate(time::Deadline::at(probe.due), probe_expired, &probe);
        probe.armed_for = time::TimerQueue::get().armed_deadline();
    }

    /// Whether a spinner waits on the CPU that does not owe service, as of the last charge.
    auto is_one_kept_waiting(State const &state) -> bool {
        auto const waiting = SchedulerTestAccess::waiting_requests(state.cpu);
        return std::any_of(waiting.entries, waiting.entries + waiting.count,
                           [&state](auto const &entry) {
                               return std::ranges::contains(state.spinners, entry.thread) &&
                                      entry.lag >= task::SchedDuration{0};
                           });
    }

    /// Looks at the CPU from |self|, the spinner that runs, and adds to the findings.
    auto look_around(State &state, Thread const *const self) -> void {
        // The CPU takes no interrupt and picks no thread here, so all that is read belongs to one
        // moment.
        arch::AutoInterruptDisabler const no_interrupts;
        auto &findings = state.findings;
        auto const last = state.last;
        Look const look{.at = time::SteadyClock::now(),
                        .deadline = TimerQueueTestAccess::preemption_deadline(state.cpu),
                        .armed_for = time::TimerQueue::get().armed_deadline(),
                        .num_passed = time::TimerQueue::num_preemption_deadlines_passed(state.cpu),
                        .num_switches = SchedulerTestAccess::num_switches(state.cpu)};
        state.last = look;

        if (look.deadline > look.at + SLICE) {
            findings.num_unbounded += 1;
        }
        if (look.armed_for > look.deadline) {
            findings.num_unarmed += 1;
        }

        if (state.runner != self) {
            if (state.runner != nullptr) {
                findings.num_turns += 1;
                if (last.at - state.turn_began >= SLICE - EARLY) {
                    findings.num_whole += 1;
                }
            }
            state.runner = self;
            state.turn_began = look.at;
        } else if (look.num_passed != last.num_passed && look.num_switches == last.num_switches) {
            // A switch in between is the other's turn: a CPU that stood still can end one before
            // its spinner has looked.
            findings.num_went_on += 1;
            if (is_one_kept_waiting(state)) {
                findings.num_kept_waiting += 1;
            }
        }

        if (look.deadline > look.at + PROBE_BEFORE &&
            state.probe.wanted.exchange(false, std::memory_order_acq_rel)) {
            arm_probe(state.probe);
        }
    }

    auto spinner_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        auto const *const self = Thread::Current::get();
        while (!state.stop.load(std::memory_order_acquire)) {
            look_around(state, self);
            arch::spin_hint();
        }
        return 0;
    }

    /// The hand-off: |ping| takes the token to the second thread, |pong| back.
    /// The first counts the CPU's deadline sets at either end.
    constexpr usize HAND_OFFS = 200;
    struct HandOff {
        CpuNum cpu = INVALID_CPU_NUM;
        sync::Semaphore ping;
        sync::Semaphore pong;
        u64 resets = 0;
    };
    HandOff HAND_OFF;

    auto hand_off_first(void *const arg) -> i32 {
        auto &hand_off = *static_cast<HandOff *>(arg);
        auto const before = time::TimerQueue::num_preemption_deadline_sets(hand_off.cpu);
        for (usize i = 0; i < HAND_OFFS; ++i) {
            hand_off.ping.post();
            auto _ = hand_off.pong.wait();
        }
        hand_off.resets = time::TimerQueue::num_preemption_deadline_sets(hand_off.cpu) - before;
        return 0;
    }

    auto hand_off_second(void *const arg) -> i32 {
        auto &hand_off = *static_cast<HandOff *>(arg);
        for (usize i = 0; i < HAND_OFFS; ++i) {
            auto _ = hand_off.ping.wait();
            hand_off.pong.post();
        }
        return 0;
    }

    /// A round trip has two switches and two wakes, each one pick and so one
    /// deadline set; fewer where the wake's pick is the switch. A tenth more
    /// for whatever else the CPU picks meanwhile. A request left set by a
    /// switch would add a pick to each of them.
    auto check_hand_off(CpuNum const cpu) -> void {
        HAND_OFF.cpu = cpu;
        Thread *threads[2]{};
        Thread::StartRoutine const routines[2] = {hand_off_second, hand_off_first};
        for (usize i = 0; i < 2; ++i) {
            threads[i] =
                Thread::spawn("preempt.test/hand", routines[i], &HAND_OFF, task::DEFAULT_PRIORITY);
            if (threads[i] != nullptr) {
                threads[i]->set_cpu_affinity_hard(CpuMask::of(cpu));
                auto _ = threads[i]->resume();
            }
        }
        auto joined = true;
        for (auto *const thread: threads) {
            joined &=
                thread != nullptr &&
                thread->join(nullptr, time::Deadline::at(time::SteadyClock::now() + LOST_AFTER)) ==
                    Status::Ok;
        }
        auto const picks = 2 * HAND_OFFS + 2 * HAND_OFFS;
        log::info("preempt: {} hand-offs there and back set the deadline {} times", HAND_OFFS,
                  HAND_OFF.resets);
        EXPECT_TRUE(joined && HAND_OFF.resets <= picks + picks / 10,
                    "a hand-off sets the deadline once per wake and once per switch");
    }

    KTEST(Preempt, SlicesEndAtTheDeadline) {
        auto const online = Cpu::online_mask();
        if (online.count() < 2) {
            KTEST_SKIP("one CPU only");
        }
        auto target = INVALID_CPU_NUM;
        online.for_each([&target](CpuNum const cpu) { target = cpu; });

        auto *const state = new (mm::ALLOC_KERNEL) State();
        ASSERT_NONNULL(state, "allocate the test's state");
        state->cpu = target;

        u64 preempts_before[MAX_CPU];
        online.for_each([&preempts_before](CpuNum const cpu) {
            preempts_before[cpu] = time::TimerQueue::num_preemption_deadlines_passed(cpu);
        });

        // Both exist before either runs, so each can tell the other in the queue.
        for (auto *&spinner: state->spinners) {
            spinner =
                Thread::spawn("preempt.test/spin", spinner_routine, state, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(spinner, "spawn a spinner");
            spinner->set_cpu_affinity_hard(CpuMask::of(target));
        }
        for (auto *const spinner: state->spinners) {
            auto _ = spinner->resume();
        }

        // Halfway through, so that the two are taking turns by then.
        auto _ = Thread::Current::sleep_for(WINDOW / 2, task::Interruptible::No);
        state->probe.wanted.store(true, std::memory_order_release);
        auto _ = Thread::Current::sleep_for(WINDOW / 2, task::Interruptible::No);

        state->stop.store(true, std::memory_order_release);
        auto joined = true;
        for (auto *const spinner: state->spinners) {
            joined &=
                spinner->join(nullptr, time::Deadline::at(time::SteadyClock::now() + LOST_AFTER)) ==
                Status::Ok;
        }
        // A spinner that did not end still uses the state, so it is leaked then.
        ASSERT_TRUE(joined, "the spinners are joined");

        auto const &findings = state->findings;
        log::info("preempt: CPU {}, slice {} us: {} turns, {} of them a whole slice", target,
                  SLICE.count() / 1000, findings.num_turns, findings.num_whole);
        log::info("preempt: {} looks found no deadline within a slice, {} the device not armed",
                  findings.num_unbounded, findings.num_unarmed);
        log::info("preempt: a spinner went on after its slice {} times, {} of them with the other "
                  "owing nothing",
                  findings.num_went_on, findings.num_kept_waiting);
        EXPECT_EQ(findings.num_unbounded, 0u,
                  "a deadline within a slice is set whenever a spinner runs");
        EXPECT_EQ(findings.num_unarmed, 0u, "the device is armed for the end of the slice");
        EXPECT_EQ(findings.num_kept_waiting, 0u,
                  "a spinner goes on after its slice only while the other owes service");
        EXPECT_GE(findings.num_turns, 4u, "the spinners take turns");
        EXPECT_TRUE(findings.num_whole * 2 >= findings.num_turns, "most turns are a whole slice");

        auto const &probe = state->probe;
        auto const fired = probe.fired.load(std::memory_order_acquire);
        if (fired) {
            log::info("preempt: the probe timer fired {} us late",
                      (probe.fired_at - probe.due).count() / 1000);
        }
        EXPECT_TRUE(fired && probe.armed_for <= probe.due,
                    "the device is armed for a timer due before the slice ends");
        auto _ = state->probe.timer.cancel();

        auto others_quiet = true;
        online.for_each([&](CpuNum const cpu) {
            if (cpu == target) {
                return;
            }
            auto const passed =
                time::TimerQueue::num_preemption_deadlines_passed(cpu) - preempts_before[cpu];
            if (passed > MAX_OTHER_PASSES) {
                log::info("preempt: CPU {} passed {} preemption deadlines", cpu, passed);
                others_quiet = false;
            }
        });
        EXPECT_TRUE(others_quiet, "no other CPU passes a preemption deadline every slice");

        check_hand_off(target);

        delete state;
    }
} // namespace
} // namespace ours
