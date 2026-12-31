/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The counters a running kernel's activity is read from: each moves at the event
// its name says, and an interrupt is not counted where none can arrive. System
// calls are checked from user space, by counters_checks.
#include <ours/arch/aspace_layout.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <string_view>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>
#include <ktest/ktest.hpp>
#include <user_copy/user_copy.hpp>

namespace ours {
namespace {
    constexpr auto PAUSE = Milliseconds(5);

    /// The descriptor of the counter called |name|, or null when this kernel links none.
    [[nodiscard]]
    auto find_counter(std::string_view const name) -> gktl::Counter::Descriptor const * {
        auto const all = gktl::Counter::descriptors();
        auto const found = std::ranges::find_if(
            all, [name](auto const &each) { return std::string_view{each.name} == name; });
        return found == all.end() ? nullptr : &*found;
    }

    KTEST(ActivityCounter, SleepingSwitchesAwayAndBack) {
        auto const *const descriptor = find_counter("schedule.context_switches");
        ASSERT_TRUE(descriptor != nullptr, "the kernel counts context switches");
        gktl::Counter switches{descriptor};

        auto const before = switches.sum_across_all_cpus();
        auto _ = task::Thread::Current::sleep_for(PAUSE, task::Interruptible::No);
        EXPECT_GE(switches.sum_across_all_cpus() - before, isize(2),
                  "one switch away from the sleeper and one back to it");
    }

    KTEST(ActivityCounter, TheTimerThatEndsASleepIsAnInterrupt) {
        auto const *const descriptor = find_counter("irq.interrupts");
        ASSERT_TRUE(descriptor != nullptr, "the kernel counts interrupts");
        gktl::Counter interrupts{descriptor};

        auto const before = interrupts.sum_across_all_cpus();
        auto _ = task::Thread::Current::sleep_for(PAUSE, task::Interruptible::No);
        EXPECT_GE(interrupts.sum_across_all_cpus() - before, isize(1));
    }

    KTEST(ActivityCounter, NoInterruptIsCountedWhereNoneArrives) {
        auto const *const descriptor = find_counter("irq.interrupts");
        ASSERT_TRUE(descriptor != nullptr, "the kernel counts interrupts");
        gktl::Counter const interrupts{descriptor};

        // Off for longer than a tick: what is pending stays pending.
        arch::AutoInterruptDisabler const irq;
        auto const before = interrupts.get();
        auto const until = time::SteadyClock::now() + PAUSE;
        while (time::SteadyClock::now() < until) {
            arch::spin_hint();
        }
        EXPECT_EQ(interrupts.get(), before);
    }

    KTEST(ActivityCounter, AFaultIsCountedOnce) {
        auto const *const descriptor = find_counter("mem.page_faults");
        ASSERT_TRUE(descriptor != nullptr, "the kernel counts page faults");
        gktl::Counter const faults{descriptor};

        // A capturing copy from an address nothing maps: one fault, handed back unresolved.
        auto byte = u8{};
        arch::AutoInterruptDisabler const irq;
        auto const before = faults.get();
        auto const result =
            user_copy::copy_from_user_capture_faults(&byte, USER_ASPACE_BASE, sizeof(byte));
        auto const counted = faults.get() - before;
        EXPECT_TRUE(result.fault.is_some(), "the copy faulted");
        EXPECT_EQ(counted, isize(1));
    }
} // namespace
} // namespace ours
