/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// What the framework promises a test that starts threads, checks from them, or changes the machine
// it runs on: every failed check counts, no thread outlives the test, and the next test finds the
// machine as it was.
//
// The tests that have to fail for this run inside another test (Trial): their failures are counted
// and reported to nobody. `ktest KtestWorkers.* fail=1` shows one for real.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>
#include <ktest/scoped_knob.hpp>
#include <ktest/test_environment_guard.hpp>
#include <ktest/thread_group.hpp>

namespace ours {
namespace {
    using task::Knob;
    using task::StealPolicy;
    using task::Thread;

    /// Hears failures and keeps quiet about them.
    class Silent final: public hsien::Reporter {
      public:
        std::atomic<usize> heard{0};

        auto report(hsien::Failure const &) -> void override {
            heard.fetch_add(1, std::memory_order_relaxed);
        }
    };

    // Static, as a reporter has to be.
    Silent SILENT;

    /// Runs |body| as a test inside this one.
    ///
    /// Returns:
    /// - how many of its checks failed
    auto failed_checks_of(auto const &body) -> usize {
        ktest::internal::ActiveTest::Publish const trial(ktest::internal::ACTIVE_TEST, "Trial",
                                                         SILENT);
        SILENT.heard.store(0, std::memory_order_relaxed);
        body();
        return ktest::internal::ACTIVE_TEST.failed_checks();
    }

    constexpr usize WORKERS = 8;
    constexpr usize CHECKS_PER_WORKER = 200;

    auto fail_every_check(void *) -> i32 {
        for (auto i = usize{0}; i < CHECKS_PER_WORKER; ++i) {
            EXPECT_TRUE(false, "a check on a worker");
        }
        return 0;
    }

    KTEST(KtestWorkers, EveryFailedCheckOfAThreadCounts) {
        auto const failed = failed_checks_of([] {
            ktest::ThreadGroup threads;
            for (auto i = usize{0}; i < WORKERS; ++i) {
                auto *const worker =
                    threads.spawn("ktest/fails", fail_every_check, nullptr, task::DEFAULT_PRIORITY);
                if (worker != nullptr) {
                    auto _ = worker->resume();
                }
            }
        });
        EXPECT_EQ(failed, WORKERS * CHECKS_PER_WORKER, "none is lost between CPUs");
        EXPECT_EQ(SILENT.heard.load(std::memory_order_relaxed), WORKERS * CHECKS_PER_WORKER,
                  "and each is reported");
    }

    KTEST(KtestWorkers, FailsTheTestWhenAsked) {
        if (!ktest::options().has("fail")) {
            return;
        }
        ktest::ThreadGroup threads;
        auto *const worker = threads.spawn(
            "ktest/asked",
            [](void *) -> i32 {
                EXPECT_TRUE(false, "the run options asked for a failure");
                return 0;
            },
            nullptr, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(worker);
        auto _ = worker->resume();
    }

    /// What the threads of a test that returns early leave a mark in.
    struct Marks {
        std::atomic<bool> stop{false};
        sync::Event wake;
        std::atomic<usize> started{0};
        std::atomic<usize> ended{0};
        std::atomic<bool> unstarted_ran{false};
    };

    auto spin_until_stopped(void *const arg) -> i32 {
        auto &marks = *static_cast<Marks *>(arg);
        marks.started.fetch_add(1, std::memory_order_acq_rel);
        while (!marks.stop.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        marks.ended.fetch_add(1, std::memory_order_acq_rel);
        return 0;
    }

    auto wait_until_woken(void *const arg) -> i32 {
        auto &marks = *static_cast<Marks *>(arg);
        marks.started.fetch_add(1, std::memory_order_acq_rel);
        auto _ = marks.wake.wait();
        marks.ended.fetch_add(1, std::memory_order_acq_rel);
        return 0;
    }

    auto mark_that_it_ran(void *const arg) -> i32 {
        static_cast<Marks *>(arg)->unstarted_ran.store(true, std::memory_order_release);
        return 0;
    }

    /// A test that pins itself, turns stealing off, starts a spinner and a waiter on one CPU, makes
    /// a thread it does not start, and returns at a failed ASSERT.
    auto return_early(Marks &marks, CpuNum const cpu) -> void {
        ktest::ThreadGroup threads{[&] {
            marks.stop.store(true, std::memory_order_release);
            marks.wake.signal();
        }};
        Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(Cpu::id()));
        auto _ = StealPolicy::set(Knob::Enabled, 0);

        for (auto *const routine: {&spin_until_stopped, &wait_until_woken}) {
            auto *const thread =
                threads.spawn("ktest/early", routine, &marks, task::DEFAULT_PRIORITY);
            if (thread != nullptr) {
                thread->set_cpu_affinity_hard(CpuMask::of(cpu));
                auto _ = thread->resume();
            }
        }
        auto *const unstarted =
            threads.spawn("ktest/unstarted", mark_that_it_ran, &marks, task::DEFAULT_PRIORITY);
        ASSERT_TRUE(unstarted == nullptr, "the early return");
        marks.unstarted_ran.store(true, std::memory_order_release);
    }

    KTEST(KtestThreadGroup, AnEarlyReturnEndsEveryThreadAndLeavesTheMachineAsItWas) {
        Thread const &thread = *Thread::Current::get();
        auto const &self = thread.scheduler_state();
        auto const pinned_to = self.cpu_affinity().hard_mask();
        auto const stealing = StealPolicy::get(Knob::Enabled);

        task::Scheduler::peek_active_mask().for_each([](CpuNum const cpu) {
            Marks marks;
            auto const failed = failed_checks_of([&] {
                ktest::TestEnvironmentGuard const environment;
                return_early(marks, cpu);
            });
            EXPECT_EQ(failed, usize{1}, "the ASSERT is all that fails");
            EXPECT_EQ(marks.ended.load(std::memory_order_acquire), usize{2},
                      "the spinner and the waiter have ended");
            EXPECT_FALSE(marks.unstarted_ran.load(std::memory_order_acquire),
                         "a thread the test never started runs nothing");
        });

        EXPECT_TRUE(self.cpu_affinity().hard_mask() == pinned_to, "the test may run where it did");
        EXPECT_EQ(StealPolicy::get(Knob::Enabled), stealing, "stealing is as it was");
    }

    KTEST(KtestThreadGroup, AThreadThatIsNotDoneStaysTheGroups) {
        Marks marks;
        ktest::ThreadGroup threads{[&marks] { marks.stop.store(true, std::memory_order_release); }};
        auto *const spinner =
            threads.spawn("ktest/spinner", spin_until_stopped, &marks, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(spinner);
        auto _ = spinner->resume();

        EXPECT_EQ(threads.join(spinner, nullptr, Milliseconds(5)), Status::TimeOut);
        EXPECT_EQ(marks.ended.load(std::memory_order_acquire), usize{0});
        threads.finish();
        EXPECT_EQ(marks.ended.load(std::memory_order_acquire), usize{1});
        threads.finish(); // nothing is left to end
    }

    KTEST(KtestThreadGroup, JoiningHandsOverWhatTheThreadReturned) {
        ktest::ThreadGroup threads;
        auto *const thread = threads.spawn(
            "ktest/returns", [](void *) -> i32 { return 42; }, nullptr, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread);
        auto _ = thread->resume();
        auto returned = i32{0};
        ASSERT_OK(threads.join(thread, &returned));
        EXPECT_EQ(returned, 42);
    }

    KTEST(KtestThreadGroup, JoiningWithMaxDurationDoesNotOverflowDeadline) {
        ktest::ThreadGroup threads;
        auto *const thread = threads.spawn(
            "ktest/max-limit", [](void *) -> i32 { return 7; }, nullptr, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread);
        auto _ = thread->resume();
        auto returned = i32{0};
        ASSERT_OK(threads.join(thread, &returned, Duration::max()));
        EXPECT_EQ(returned, 7);
    }

    /// The soft affinity and the base profile too, and one knob of each kind of range.
    KTEST(KtestEnvironment, TheGuardPutsBackWhatATestChanged) {
        auto &self = *Thread::Current::get();
        auto const &state = static_cast<Thread const &>(self).scheduler_state();
        auto const hard = state.cpu_affinity().hard_mask();
        auto const soft = state.cpu_affinity().soft_mask();
        auto const profile = state.base_profile();
        usize knobs[task::NUM_KNOBS];
        for (auto i = usize{0}; i < task::NUM_KNOBS; ++i) {
            knobs[i] = StealPolicy::get(static_cast<Knob>(i));
        }

        {
            ktest::TestEnvironmentGuard const environment;
            self.set_cpu_affinity_hard(CpuMask::of(Cpu::id()));
            self.set_cpu_affinity_soft(CpuMask::of(Cpu::id()));
            self.override_base_profile(task::BaseProfile{static_cast<i32>(task::HIGHEST_PRIORITY)});
            for (auto i = usize{0}; i < task::NUM_KNOBS; ++i) {
                auto const knob = static_cast<Knob>(i);
                auto const info = task::knob_info(knob);
                EXPECT_TRUE(
                    StealPolicy::set(knob, knobs[i] == info.lowest ? info.highest : info.lowest));
            }
            EXPECT_FALSE(state.base_profile() == profile, "the guard has something to put back");
        }

        EXPECT_TRUE(state.cpu_affinity().hard_mask() == hard, "the hard affinity");
        EXPECT_TRUE(state.cpu_affinity().soft_mask() == soft, "the soft affinity");
        EXPECT_TRUE(state.base_profile() == profile, "the base profile");
        for (auto i = usize{0}; i < task::NUM_KNOBS; ++i) {
            EXPECT_EQ(StealPolicy::get(static_cast<Knob>(i)), knobs[i], "knob {}", i);
        }
    }

    /// Both tests below change these and put nothing back, so that whichever runs second finds what
    /// the runner made of it.
    struct Found {
        CpuMask affinity;
        usize batch;

        static auto now() -> Found {
            Thread const &self = *Thread::Current::get();
            return {.affinity = self.scheduler_state().cpu_affinity().hard_mask(),
                    .batch = StealPolicy::get(Knob::MaxBatchSameNode)};
        }
    };
    ustl::Option<Found> FOUND_BEFORE;

    auto find_it_unchanged_and_change_it() -> void {
        auto const found = Found::now();
        if (FOUND_BEFORE.is_some()) {
            EXPECT_TRUE(found.affinity == FOUND_BEFORE->affinity, "the other test's pin is gone");
            EXPECT_EQ(found.batch, FOUND_BEFORE->batch, "and so is its setting of the knob");
        }
        FOUND_BEFORE = found;
        Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(Cpu::id()));
        auto const info = task::knob_info(Knob::MaxBatchSameNode);
        EXPECT_TRUE(StealPolicy::set(Knob::MaxBatchSameNode,
                                     found.batch == info.lowest ? info.highest : info.lowest));
    }

    KTEST(KtestEnvironment, ATestLeavesItselfPinned) {
        find_it_unchanged_and_change_it();
    }

    KTEST(KtestEnvironment, AndTheNextFindsNoTraceOfIt) {
        find_it_unchanged_and_change_it();
    }

    KTEST(KtestEnvironment, AKnobIsPutBackWithItsScope) {
        auto const before = StealPolicy::get(Knob::Enabled);
        {
            ktest::ScopedKnob const other{Knob::Enabled, before == 0 ? usize{1} : usize{0}};
            EXPECT_TRUE(other.took());
            EXPECT_NE(StealPolicy::get(Knob::Enabled), before);
        }
        EXPECT_EQ(StealPolicy::get(Knob::Enabled), before);

        auto const highest = task::knob_info(Knob::Enabled).highest;
        ktest::ScopedKnob const refused{Knob::Enabled, highest + 1};
        EXPECT_FALSE(refused.took(), "a value out of range");
        EXPECT_EQ(StealPolicy::get(Knob::Enabled), before);
    }
} // namespace
} // namespace ours
