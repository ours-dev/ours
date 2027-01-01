/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The `ktest` console command: walks the runtime's record section, applies a
// selection and a run plan (shuffle, repeat, shard), and runs each selected
// test through the runtime one at a time so it can frame and time it. Its
// lines are the host's contract: `RUN`, `OK`, `FAIL`, `FAILED`, `SKIP`,
// `TEST`, `ERROR`, the `SHUFFLE` line a shuffled run opens with, and the
// final `SUMMARY`.
#include <ktest/active_test.hpp>
#include <ktest/command_line.hpp>
#include <ktest/environment.hpp>
#include <ktest/filter.hpp>
#include <ktest/fixture.hpp>
#include <ktest/options.hpp>
#include <ktest/run_plan.hpp>
#include <ktest/session.hpp>
#include <ktest/summary.hpp>
#include <ktest/test_environment_guard.hpp>

#include <span>
#include <string_view>
#include <utility>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/interrupt.hpp>
#include <gktl/command.hpp>
#include <hsien/runner.hpp>
#include <logz4/log.hpp>
#include <ours/status.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

namespace ktest {

/// What a kernel run calls for a log line and a microsecond count. The methods
/// are callable on an instance, which is how Run holds one.
struct KernelServices {
    template <typename... Args>
    auto info(Args &&...args) const -> void {
        ::log::info(std::forward<Args>(args)...);
    }

    template <typename... Args>
    auto error(Args &&...args) const -> void {
        ::log::error(std::forward<Args>(args)...);
    }

    [[nodiscard]]
    auto now() const -> decltype(::ours::time::SteadyClock::now()) {
        return ::ours::time::SteadyClock::now();
    }

    template <typename Mark>
    [[nodiscard]]
    auto microseconds_since(Mark const started) const -> u64 {
        return static_cast<u64>(
            ::ours::duration_cast<::ours::Microseconds>(::ours::time::SteadyClock::now() - started)
                .count());
    }

    /// The count is the running CPU's, so it is read with interrupts off: a thread moved to
    /// another CPU in the middle of the read would answer with a count not its own. A test that
    /// keeps a lock and is moved before this reads is not caught; nothing counts locks by thread.
    [[nodiscard]]
    auto atomic_context() const -> AtomicContext {
        auto const irqs_off = ::arch::irqs_disabled();
        ::arch::AutoInterruptDisabler const no_interrupts;
        return {.spin_locks_held = ::ours::sync::SpinLock::num_held_cpu(),
                .irqs_disabled = irqs_off};
    }

    [[nodiscard]]
    auto preserve_environment() const -> TestEnvironmentGuard {
        return TestEnvironmentGuard{};
    }
};

/// One run for the image. Static because the shuffle buffer must not sit on
/// the kernel stack the test bodies share with this command.
Run<KernelServices> ACTIVE{KernelServices{}};

/// The suite hook section (kernel/lib/ktest's SuiteHook, emitted by
/// KTEST_SUITE_SETUP and KTEST_SUITE_TEARDOWN), bounded by the linker script
/// the way the hsien records are. Read on demand, so it lives in
/// `.data.rel.ro` and not in the .init tail.
extern "C" internal::SuiteHook ktest_suite_hooks_start[] asm("__ktest_suite_hooks_start");
extern "C" internal::SuiteHook ktest_suite_hooks_end[] asm("__ktest_suite_hooks_end");

/// The death-test section (kernel/lib/ktest's KTEST_DEATH), the same
/// hsien::TestRecord as the live tests but in a section of its own: the
/// live walk below never touches it, so `ktest all` and a filter run
/// cannot run a death test, and only the `death` selection reads here.
extern "C" ::hsien::TestRecord ktest_death_start[] asm("__ktest_death_start");
extern "C" ::hsien::TestRecord ktest_death_end[] asm("__ktest_death_end");

namespace {

    /// The death-test section as a registry, bounded the same way the live
    /// one is.
    [[nodiscard]]
    auto death_tests() -> hsien::TestRegistry {
        return hsien::TestRegistry{ktest_death_start, ktest_death_end};
    }

    /// The command line's checker. Static for the reason the run is: the
    /// whole test run nests below this command's frame on one kernel stack.
    /// The run's Entry makes it exclusive, as it does the shuffle order.
    CommandLine COMMAND_LINE;

    /// The registry the live and death selections both need intact: present,
    /// and with no name twice. The death run reads its own section but
    /// checks the live one too, so a duplicate is caught whichever selection
    /// the host boots with.
    [[nodiscard]]
    auto live_tests_usable(hsien::TestRegistry const tests) -> bool {
        if (tests.empty()) {
            log::error("ktest: ERROR no tests are linked into this kernel");
            return false;
        }
        return !ACTIVE.names_repeat(tests);
    }

    /// Enters the run, checks the line, and hands the request to the run.
    /// Every decision about the words is the command line's; this function
    /// holds only what needs the kernel: the run, the linked sections, the
    /// console.
    auto ktest_command(gktl::Invocation const &invocation) -> int {
        auto const entry = Run<KernelServices>::Entry{ACTIVE};
        if (!entry.entered()) {
            log::error("ktest: ERROR a test run is already in progress");
            return 1;
        }
        ACTIVE.adopt(RunPlan{});

        auto const request = COMMAND_LINE.plan(invocation.words());
        if (request.is_none()) {
            log::error("ktest: ERROR {}", COMMAND_LINE.refusal());
            return 1;
        }

        auto const tests = hsien::TestRegistry::linked();
        switch (request->selection) {
            case Selection::List:
                return ACTIVE.list(tests, death_tests());
            case Selection::Death:
                if (!live_tests_usable(tests)) {
                    return 1;
                }
                return ACTIVE.execute_death(death_tests(), request->filter);
            case Selection::Live:
                if (!live_tests_usable(tests)) {
                    return 1;
                }
                ACTIVE.adopt(request->plan);
                return ACTIVE.execute(tests, ktest_suite_hooks_start, ktest_suite_hooks_end,
                                      request->filter);
        }
        return 1;
    }

} // namespace

namespace internal {

    auto current_thread() -> void const * {
        return ::ours::task::Thread::Current::get();
    }

    auto framework_error(char const *const what) -> void {
        log::error("ktest: ERROR {}", what);
    }

} // namespace internal

auto options() -> TestOptions const & {
    return ACTIVE.plan().options;
}

} // namespace ktest

GKTL_COMMAND(Ktest, "ktest", ktest::ktest_command,
             "run the kernel tests: ktest [all|list|?|death|<filter>]");
