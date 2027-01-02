/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// TickBroadcast.ServesTicksThroughAGroup: a CPU whose tick is served by a
// global timer device through a broadcast group (time::TickBroadcast) still
// gets its timers, and goes back to its own device afterwards.
//
// The two last CPUs are moved, one worker thread pinned to each. Each worker
// swaps its CPU's tick from the local APIC timer to the HPET with
// TickDevice::replace_with(), the same call a CPU makes when its own device
// has failed, then arms SAMPLES timers one after another, and last swaps back.
// The timers of one CPU are longer than those of the other, so the device fires
// for the one while the other still waits. A worker that waits for a timer looks
// at the group's record all the while, with interrupts off. What it checks:
//
//   - the group has on record the deadline the CPU's queue asked for, until
//     that has come and the group has taken it out to tell the CPU by IPI;
//   - the device is armed for the deadline on record or for an earlier one, so
//     also for the CPU that waits on once it has fired for the other;
//   - every timer fires, and none before its deadline. One that never does had
//     no interrupt made for it, or no IPI sent.
//
// How late a timer fires is logged and not judged, nor is a deadline that the
// device refused. The interrupt and the IPI come when the host lets the
// emulated CPUs run, and a CPU that stands still between reading the counter
// and writing the comparator is refused for a deadline that has passed by then.
// A device that refuses every time is taken out of service, and the CPUs are
// then no longer in the group when the timers are through.
//
// Needs kernel.time.oneshot, a global device that can be armed for one
// instant, and two CPUs besides the boot CPU; without any of them the test is
// skipped.
//
// Why an in-kernel test rather than a host test: it swaps a CPU's tick device
// and pins worker threads to CPUs, neither of which exists outside a booted
// kernel with timer hardware.
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/tick_broadcast.hpp>
#include <ours/time/tick_device.hpp>
#include <ours/time/timer.hpp>
#include <ours/time/timer_queue.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <span>

#include "tick_broadcast_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <ustl/option.hpp>

namespace ours {
namespace {
    using time::ClockEventDevice;
    using time::Deadline;
    using time::SteadyClock;
    using time::TickBroadcast;
    using time::TickBroadcastTestAccess;
    using time::TickDevice;
    using time::Timer;
    using time::TimerQueue;

    constexpr usize SAMPLES = 20;
    /// How long the timers of each member are. Longer by more than a timer is
    /// late when nothing else runs, or the device would fire for both at once.
    constexpr std::array<Duration, 2> INTERVALS{Milliseconds(1), Milliseconds(3)};
    /// A timer that has not fired this long after its deadline never will. A
    /// busy host has been seen to put one off by half a second.
    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto GIVE_UP = Seconds(20);
    constexpr auto POLL_INTERVAL = Milliseconds(5);

    /// What a member's looks at the group's record found.
    struct Findings {
        usize num_looks = 0;
        /// Another deadline on record than the one the CPU's queue asked for.
        usize num_forgotten = 0;
        /// The device armed for later than the deadline on record.
        usize num_unarmed = 0;
        /// A refusal that no CPU had answered yet.
        usize num_unanswered = 0;
    };

    struct Member {
        CpuNum cpu = 0;
        Duration interval{};
        ClockEventDevice *global = nullptr;
        TickBroadcast *group = nullptr;

        /// Below: written by the worker, and read once it is done.
        bool moved_in = false;
        Findings findings;
        usize fired = 0;
        std::array<Duration, SAMPLES> lateness{};
        bool stayed_in_group = false;
        bool back_on_own = false;
        std::atomic<bool> done{false};
    };

    struct Find {
        ClockEventDevice *best = nullptr;
    };

    /// The best global device that can be armed for one instant.
    auto find_global(ClockEventDevice &device, void *context) -> bool {
        auto &find = *static_cast<Find *>(context);
        if (device.is_failed() || !device.has_feature(ClockEventDevice::Feature::Oneshot) ||
            device.cpumask().count() <= 1) {
            return true;
        }
        if (find.best == nullptr || device.rating() > find.best->rating()) {
            find.best = &device;
        }
        return true;
    }

    /// Looks at the group's record from the member's CPU and adds to the findings.
    auto look_at_group(Member &member) -> void {
        // This CPU's queue changes only on this CPU, so what it asked for stays
        // the same until the record is read.
        arch::AutoInterruptDisabler const no_interrupts;
        auto const wanted = TimerQueue::get().armed_deadline();
        auto const record = TickBroadcastTestAccess::record_of(*member.group, member.cpu);
        // Read last: what the group took out by then was due by then.
        auto const now = SteadyClock::now();

        auto &findings = member.findings;
        findings.num_looks += 1;
        // How the queue says that the device refused what it asked for.
        if (wanted == TimePoint<>::min()) {
            findings.num_unanswered += 1;
            return;
        }

        auto const is_taken_out = record.deadline == INFINITE_TIME && wanted <= now;
        if (record.deadline != wanted && !is_taken_out) {
            findings.num_forgotten += 1;
        }
        if (record.armed_for.is_none()) {
            findings.num_unanswered += 1;
        } else if (*record.armed_for > record.deadline) {
            findings.num_unarmed += 1;
        }
    }

    struct Fired {
        TimePoint<> at;
        std::atomic<bool> done{false};
    };

    /// Arms one timer of the member's and looks at the group until it has fired.
    /// How late it was, or none if it had not fired LOST_AFTER past its deadline.
    auto sample(Member &member) -> ustl::Option<Duration> {
        Fired fired;
        Timer timer;
        TimePoint<> deadline;
        {
            // The first look comes before the timer can fire, however long the
            // machine lets this CPU stand still.
            arch::AutoInterruptDisabler const no_interrupts;
            deadline = SteadyClock::now() + member.interval;
            timer.activate(Deadline::at(deadline), [pf = &fired](Timer *) {
                pf->at = SteadyClock::now();
                pf->done.store(true, std::memory_order_release);
                return Timer::HandlerResult::Handled;
            });
            look_at_group(member);
        }

        while (!fired.done.load(std::memory_order_acquire) &&
               SteadyClock::now() < deadline + LOST_AFTER) {
            look_at_group(member);
            arch::spin_hint();
        }

        // Waits out a handler still running, whichever way this ended.
        auto _ = timer.cancel();
        if (!fired.done.load(std::memory_order_acquire)) {
            return ustl::NONE;
        }
        return fired.at - deadline;
    }

    auto worker(void *arg) -> i32 {
        auto &member = *static_cast<Member *>(arg);
        auto const is_in_group = [&member](TickDevice const &tick) {
            return tick.group() == member.group && tick.device() == member.global;
        };

        ClockEventDevice *own = nullptr;
        {
            arch::AutoInterruptDisabler const no_interrupts;
            auto &tick = TickDevice::Current::get();
            own = tick.device();
            // Its answer says less than where the tick is: a device that took
            // the tick and then refused its first deadline is out of service.
            auto _ = tick.replace_with(*member.global, member.group);
            member.moved_in = is_in_group(tick);
        }

        if (member.moved_in) {
            while (member.fired < SAMPLES) {
                auto const lateness = sample(member);
                if (lateness.is_none()) {
                    break;
                }
                member.lateness[member.fired] = *lateness;
                member.fired += 1;
            }
        }

        {
            arch::AutoInterruptDisabler const no_interrupts;
            auto &tick = TickDevice::Current::get();
            member.stayed_in_group = is_in_group(tick);
            // A CPU whose device was taken out of service has been moved already.
            if (member.stayed_in_group) {
                auto _ = tick.replace_with(*own, nullptr);
            }
            member.back_on_own = tick.group() == nullptr && tick.device() == own;
        }

        member.done.store(true, std::memory_order_release);
        return 0;
    }

    auto check_timers(Member &member) -> void {
        auto const lateness = std::span(member.lateness).first(member.fired);
        std::sort(lateness.begin(), lateness.end());
        EXPECT_EQ(member.fired, SAMPLES, "every timer fires while it is in the group");
        if (lateness.empty()) {
            return;
        }
        log::info("TickBroadcast:   {} us timers fired {} to {} us late, median {} us",
                  duration_cast<Microseconds>(member.interval).count(),
                  duration_cast<Microseconds>(lateness.front()).count(),
                  duration_cast<Microseconds>(lateness.back()).count(),
                  duration_cast<Microseconds>(lateness[lateness.size() / 2]).count());
        EXPECT_GE(lateness.front(), Duration::zero(), "none fires before its deadline");
    }

    auto check_findings(Findings const &findings) -> void {
        log::info("TickBroadcast:   {} looks found another deadline {} times, the device not armed "
                  "{} times, a refusal {} times",
                  findings.num_looks, findings.num_forgotten, findings.num_unarmed,
                  findings.num_unanswered);
        EXPECT_EQ(findings.num_forgotten, 0u,
                  "the group has the CPU's deadline on record until it has come");
        EXPECT_EQ(findings.num_unarmed, 0u,
                  "the device is armed for the deadline on record or an earlier one");
    }

    auto check_member(Member &member) -> void {
        log::info("TickBroadcast: CPU[{}]", member.cpu);
        EXPECT_TRUE(member.moved_in, "its tick moves to the global device");
        if (member.moved_in) {
            check_timers(member);
            check_findings(member.findings);
            EXPECT_TRUE(member.stayed_in_group, "the global device stays in service");
        }
        EXPECT_TRUE(member.back_on_own, "it goes back to its own device");
        EXPECT_FALSE(member.group->has_member(member.cpu), "and leaves the group");
    }

    KTEST(TickBroadcast, ServesTicksThroughAGroup) {
        if (!TickDevice::Current::is_mode_oneshot()) {
            KTEST_SKIP("kernel.time.oneshot is off");
        }
        Find find;
        ClockEventDevice::for_each_enrolled(find_global, &find);
        if (find.best == nullptr) {
            KTEST_SKIP("no global device can be armed for one instant");
        }
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 3) {
            KTEST_SKIP("two CPUs besides the boot CPU are needed");
        }

        auto *const group = TickBroadcast::for_device(*find.best);
        ASSERT_NONNULL(group, "the global device has a broadcast group");
        log::info("TickBroadcast:   serving from {} through a group", find.best->name());

        auto *const members = new (mm::ALLOC_KERNEL) std::array<Member, INTERVALS.size()>{};
        ASSERT_NONNULL(members, "allocate the case for two CPUs");

        auto const ipis_before = TickBroadcast::num_ipis_sent();
        // A difference: TickReplace refuses deadlines on purpose.
        auto const refused_before =
            TickBroadcast::num_refused_programs() + TimerQueue::num_refused_programs();
        for (usize i = 0; i < members->size(); ++i) {
            auto &member = (*members)[i];
            member.cpu = static_cast<CpuNum>(num_cpus - 1 - i);
            member.interval = INTERVALS[i];
            member.global = find.best;
            member.group = group;

            auto *const thread =
                task::Thread::spawn("tickbcast", worker, &member, task::DEFAULT_PRIORITY);
            if (thread == nullptr) {
                // A previously spawned worker may still touch |members|, so the
                // case is leaked rather than freed under it.
                FAIL("spawn a worker; leaking the case");
            }
            thread->set_cpu_affinity_hard(CpuMask::of(member.cpu));
            auto _ = thread->detach();
            auto _ = thread->resume();
        }

        auto const give_up = SteadyClock::now() + GIVE_UP;
        for (auto &member: *members) {
            while (!member.done.load(std::memory_order_acquire)) {
                if (SteadyClock::now() >= give_up) {
                    // The worker may still be touching |members|.
                    FAIL("CPU {} did not finish; leaking the case", member.cpu);
                }
                auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
        }

        for (auto &member: *members) {
            check_member(member);
        }

        EXPECT_FALSE(group->device().has_event_handler(),
                     "the group's handler is detached once its last member has left");
        EXPECT_GT(TickBroadcast::num_ipis_sent(), ipis_before,
                  "the group told a CPU by IPI that its timer was due");
        log::info("TickBroadcast: a device refused a deadline {} times",
                  TickBroadcast::num_refused_programs() + TimerQueue::num_refused_programs() -
                      refused_before);

        delete members;
    }

    /// Verifies that when the last CPU leaves a TickBroadcast group, the handler is detached from
    /// the global ClockEventDevice, and a subsequent join cleanly rebinds the handler and delivers
    /// timers again.
    KTEST(TickBroadcast, DetachesAndRebindsHandlerCleanly) {
        if (!TickDevice::Current::is_mode_oneshot()) {
            KTEST_SKIP("kernel.time.oneshot is off");
        }
        Find find;
        ClockEventDevice::for_each_enrolled(find_global, &find);
        if (find.best == nullptr) {
            KTEST_SKIP("no global device can be armed for one instant");
        }
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("a CPU besides the boot CPU is needed");
        }

        auto *const group = TickBroadcast::for_device(*find.best);
        ASSERT_NONNULL(group, "the global device has a broadcast group");

        struct CycleState {
            CpuNum cpu = 0;
            ClockEventDevice *global = nullptr;
            TickBroadcast *group = nullptr;
            bool joined_1 = false;
            bool handler_during_1 = false;
            bool fired_1 = false;
            bool handler_after_leave_1 = true;
            bool joined_2 = false;
            bool handler_during_2 = false;
            bool fired_2 = false;
            bool handler_after_leave_2 = true;
            std::atomic<bool> done{false};
        };

        auto *const state = new (mm::ALLOC_KERNEL) CycleState{};
        ASSERT_NONNULL(state, "allocate rebind test state");
        state->cpu = static_cast<CpuNum>(num_cpus - 1);
        state->global = find.best;
        state->group = group;

        auto *const thread = task::Thread::spawn(
            "tickbcast-rebind",
            [](void *arg) -> i32 {
                auto &s = *static_cast<CycleState *>(arg);
                ClockEventDevice *own = nullptr;
                for (int round = 0; round < 2; ++round) {
                    bool joined = false;
                    bool handler_during = false;
                    bool fired = false;
                    bool handler_after = true;
                    {
                        arch::AutoInterruptDisabler const no_interrupts;
                        auto &tick = TickDevice::Current::get();
                        own = tick.device();
                        auto _ = tick.replace_with(*s.global, s.group);
                        joined = tick.group() == s.group && tick.device() == s.global;
                        handler_during = s.global->has_event_handler();
                    }
                    if (joined) {
                        Fired f;
                        Timer timer;
                        auto const deadline = SteadyClock::now() + Milliseconds(2);
                        timer.activate(Deadline::at(deadline), [pf = &f](Timer *) {
                            pf->at = SteadyClock::now();
                            pf->done.store(true, std::memory_order_release);
                            return Timer::HandlerResult::Handled;
                        });
                        while (!f.done.load(std::memory_order_acquire) &&
                               SteadyClock::now() < deadline + LOST_AFTER) {
                            arch::spin_hint();
                        }
                        auto _ = timer.cancel();
                        fired = f.done.load(std::memory_order_acquire);
                    }
                    {
                        arch::AutoInterruptDisabler const no_interrupts;
                        auto &tick = TickDevice::Current::get();
                        if (tick.group() == s.group) {
                            auto _ = tick.replace_with(*own, nullptr);
                        }
                        handler_after = s.global->has_event_handler();
                    }
                    if (round == 0) {
                        s.joined_1 = joined;
                        s.handler_during_1 = handler_during;
                        s.fired_1 = fired;
                        s.handler_after_leave_1 = handler_after;
                    } else {
                        s.joined_2 = joined;
                        s.handler_during_2 = handler_during;
                        s.fired_2 = fired;
                        s.handler_after_leave_2 = handler_after;
                    }
                }
                s.done.store(true, std::memory_order_release);
                return 0;
            },
            state, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            delete state;
            FAIL("spawn rebind worker");
        }
        thread->set_cpu_affinity_hard(CpuMask::of(state->cpu));
        auto _ = thread->detach();
        auto _ = thread->resume();

        auto const give_up = SteadyClock::now() + GIVE_UP;
        while (!state->done.load(std::memory_order_acquire)) {
            if (SteadyClock::now() >= give_up) {
                FAIL("rebind worker did not finish; leaking state");
            }
            auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        EXPECT_TRUE(state->joined_1, "round 1: joined broadcast group");
        EXPECT_TRUE(state->handler_during_1, "round 1: handler installed while member active");
        EXPECT_TRUE(state->fired_1, "round 1: timer fired through broadcast group");
        EXPECT_FALSE(state->handler_after_leave_1,
                     "round 1: handler cleanly detached when last member left");

        EXPECT_TRUE(state->joined_2, "round 2: rejoined broadcast group cleanly");
        EXPECT_TRUE(state->handler_during_2, "round 2: handler rebound on rejoin");
        EXPECT_TRUE(state->fired_2, "round 2: timer fired after rebind");
        EXPECT_FALSE(state->handler_after_leave_2,
                     "round 2: handler cleanly detached again on final leave");

        delete state;
    }

} // namespace
} // namespace ours
