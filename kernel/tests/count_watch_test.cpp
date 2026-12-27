/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// CountWatch.*: what a watch on a CPU's thread count records (Scheduler::watch_count()).
// WaiterFor.*: which waiting thread of one CPU another may take (Scheduler::waiter_for()).
//
// The test thread keeps to one CPU and looks at another, where it puts threads of its own: one
// that is blocked until woken, or ones that never block. Any other thread that wakes there is seen
// too, so a moment that must hold exactly the test's own threads is tried more than once.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/count_log.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>
#include <string_view>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::BaseProfile;
    using task::CountLog;
    using task::Scheduler;
    using task::StealPolicy;
    using task::Thread;

    constexpr CpuNum TESTER_CPU = 0;
    constexpr CpuNum WATCHED_CPU = 1;
    constexpr auto GIVE_UP = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// Long enough for a new thread to start and, if it is going to, block.
    constexpr auto SETTLE = Milliseconds(20);
    constexpr usize ATTEMPTS = 20;
    constexpr char const *RESIDENT_NAME = "count-watch";

    auto sleep_for(Duration const duration) -> void {
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
    }

    auto watched_count() -> usize {
        return Scheduler::of(WATCHED_CPU).num_runnable();
    }

    /// Keeps the calling thread on TESTER_CPU while it lives, so that its own sleeps are not
    /// recorded on WATCHED_CPU.
    class StayAway {
      public:
        StayAway() {
            Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(TESTER_CPU));
        }
        StayAway(StayAway const &) = delete;
        auto operator=(StayAway const &) -> StayAway & = delete;
        ~StayAway() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        }
    };

    /// Turns stealing off while it lives, so that the idle tester CPU leaves a thread it may run
    /// where it waits.
    class StealingOff {
      public:
        StealingOff() : m_before(StealPolicy::get(task::Knob::Enabled)) {
            m_took = StealPolicy::set(task::Knob::Enabled, 0);
        }
        StealingOff(StealingOff const &) = delete;
        auto operator=(StealingOff const &) -> StealingOff & = delete;
        ~StealingOff() {
            // The value saved was one the knob held, so it takes it.
            auto _ = StealPolicy::set(task::Knob::Enabled, m_before);
        }

        [[nodiscard]]
        auto took() const -> bool {
            return m_took;
        }

      private:
        usize m_before;
        bool m_took = false;
    };

    /// What the thread on WATCHED_CPU shares with the test.
    struct Shared {
        sync::Event go{sync::Event::Options::AutoUnsignal};
        std::atomic<usize> turns{0};
        std::atomic<bool> stop{false};
    };

    /// Takes one turn for each signal of |go|, and is blocked the rest of the time.
    auto sleeper_routine(void *const arg) -> i32 {
        auto &shared = *static_cast<Shared *>(arg);
        while (true) {
            auto _ = shared.go.wait();
            if (shared.stop.load(std::memory_order_acquire)) {
                return 0;
            }
            shared.turns.fetch_add(1, std::memory_order_release);
        }
    }

    auto spinner_routine(void *const arg) -> i32 {
        auto &shared = *static_cast<Shared *>(arg);
        while (!shared.stop.load(std::memory_order_acquire)) {
        }
        return 0;
    }

    /// A thread the test keeps on WATCHED_CPU. stop() ends and joins it.
    class Resident {
      public:
        auto start(i32 (*const routine)(void *)) -> bool {
            m_shared = new (mm::ALLOC_KERNEL) Shared();
            if (m_shared == nullptr) {
                return false;
            }
            m_thread = Thread::spawn(RESIDENT_NAME, routine, m_shared, task::DEFAULT_PRIORITY);
            if (m_thread == nullptr) {
                return false;
            }
            m_thread->set_cpu_affinity_hard(CpuMask::of(WATCHED_CPU));
            auto _ = m_thread->resume();
            sleep_for(SETTLE);
            return true;
        }

        /// Wakes a sleeper for one turn and waits until the CPU holds |count| threads again.
        auto run_once(usize const count) -> bool {
            auto const before = m_shared->turns.load(std::memory_order_acquire);
            m_shared->go.signal();
            auto const deadline = time::SteadyClock::now() + GIVE_UP;
            while (m_shared->turns.load(std::memory_order_acquire) == before ||
                   watched_count() != count) {
                if (time::SteadyClock::now() >= deadline) {
                    return false;
                }
                sleep_for(POLL_INTERVAL);
            }
            return true;
        }

        /// False, leaking what the thread reads, if it did not end.
        auto stop() -> bool {
            m_shared->stop.store(true, std::memory_order_release);
            m_shared->go.signal();
            auto const deadline = time::Deadline::at(time::SteadyClock::now() + GIVE_UP);
            if (m_thread->join(nullptr, deadline) != Status::Ok) {
                return false;
            }
            delete m_shared;
            return true;
        }

        [[nodiscard]]
        auto thread() -> Thread & {
            return *m_thread;
        }

      private:
        Shared *m_shared = nullptr;
        Thread *m_thread = nullptr;
    };

    auto has_a_second_cpu() -> bool {
        return Cpu::online_mask().count() > 1;
    }

    KTEST(CountWatch, ACpuTakesOneWatchAtATime) {
        auto &scheduler = Scheduler::of(TESTER_CPU);
        CountLog first_log;
        CountLog second_log{99};

        auto first = scheduler.watch_count(first_log);
        EXPECT_TRUE(first.is_some(), "an unwatched CPU is watched");
        EXPECT_TRUE(scheduler.watch_count(second_log).is_none(), "a watched one refuses another");
        EXPECT_EQ(second_log.highest(), 99U, "a refused log is left as it was");

        first = ustl::NONE;
        EXPECT_TRUE(scheduler.watch_count(second_log).is_some(), "it is free once the watch ends");
    }

    KTEST(CountWatch, LogsAThreadArrivingAndLeaving) {
        if (!has_a_second_cpu()) {
            KTEST_SKIP("needs a second CPU");
        }
        StayAway const away;
        Resident sleeper;
        ASSERT_TRUE(sleeper.start(sleeper_routine), "the sleeper starts");

        auto exact = false;
        for (usize i = 0; i < ATTEMPTS && !exact; ++i) {
            auto const count = watched_count();
            CountLog log;
            {
                auto const watch = Scheduler::of(WATCHED_CPU).watch_count(log);
                EXPECT_TRUE(watch.is_some(), "the CPU is watched");
                EXPECT_TRUE(sleeper.run_once(count), "the sleeper takes a turn");
            }
            auto const entries = log.entries();
            exact = entries.size() == 2 && entries[0].count == count + 1 &&
                    entries[1].count == count && entries[0].at <= entries[1].at &&
                    log.lowest() == count && log.highest() == count + 1;
        }
        EXPECT_TRUE(exact, "a wake adds one entry and a block adds one");
        EXPECT_TRUE(sleeper.stop(), "the sleeper ends");
    }

    // A new profile takes the thread off its queue and puts it back, which is not a departure.
    KTEST(CountWatch, AProfileChangeLogsNothing) {
        if (!has_a_second_cpu()) {
            KTEST_SKIP("needs a second CPU");
        }
        StayAway const away;
        Resident spinner;
        ASSERT_TRUE(spinner.start(spinner_routine), "the spinner starts");

        auto silent = false;
        for (usize i = 0; i < ATTEMPTS && !silent; ++i) {
            CountLog log;
            {
                auto const watch = Scheduler::of(WATCHED_CPU).watch_count(log);
                EXPECT_TRUE(watch.is_some(), "the CPU is watched");
                spinner.thread().override_base_profile(BaseProfile(task::DEFAULT_PRIORITY + 1));
                spinner.thread().override_base_profile(BaseProfile(task::DEFAULT_PRIORITY));
            }
            silent = log.entries().empty() && log.num_dropped() == 0;
        }
        EXPECT_TRUE(silent, "placing a thread again adds no entry");
        EXPECT_TRUE(spinner.stop(), "the spinner ends");
    }

    KTEST(CountWatch, AnEndedWatchLogsNothing) {
        if (!has_a_second_cpu()) {
            KTEST_SKIP("needs a second CPU");
        }
        StayAway const away;
        Resident sleeper;
        ASSERT_TRUE(sleeper.start(sleeper_routine), "the sleeper starts");

        auto const count = watched_count();
        CountLog log;
        {
            auto const watch = Scheduler::of(WATCHED_CPU).watch_count(log);
            EXPECT_TRUE(watch.is_some(), "the CPU is watched");
        }
        auto const kept = log.entries().size();
        auto const highest = log.highest();

        EXPECT_TRUE(sleeper.run_once(count), "the sleeper takes a turn");
        EXPECT_EQ(log.entries().size(), kept);
        EXPECT_EQ(log.highest(), highest);
        EXPECT_TRUE(sleeper.stop(), "the sleeper ends");
    }

    KTEST(WaiterFor, OffersOnlyAThreadThatWaitsAndMayMove) {
        if (!has_a_second_cpu()) {
            KTEST_SKIP("needs a second CPU");
        }
        StealingOff const quiet;
        ASSERT_TRUE(quiet.took(), "stealing off");
        StayAway const away;
        auto &scheduler = Scheduler::of(WATCHED_CPU);

        // One spinner runs and nothing waits behind it. Both CPUs may run it, so only its running
        // keeps it where it is.
        Resident first;
        ASSERT_TRUE(first.start(spinner_routine), "the first spinner starts");
        first.thread().set_cpu_affinity_hard(CpuMask::of(WATCHED_CPU) | CpuMask::of(TESTER_CPU));
        auto none_waiting = false;
        for (usize i = 0; i < ATTEMPTS && !none_waiting; ++i) {
            sleep_for(POLL_INTERVAL);
            none_waiting = scheduler.waiter_for(TESTER_CPU).is_none();
        }
        EXPECT_TRUE(none_waiting, "a running thread is not offered");
        first.thread().set_cpu_affinity_hard(CpuMask::of(WATCHED_CPU));

        // Two that may run only here: one of them waits at any moment.
        Resident second;
        ASSERT_TRUE(second.start(spinner_routine), "the second spinner starts");
        auto pinned_offered = false;
        for (usize i = 0; i < ATTEMPTS; ++i) {
            sleep_for(POLL_INTERVAL);
            auto const waiter = scheduler.waiter_for(TESTER_CPU);
            pinned_offered |=
                waiter.is_some() && std::string_view{waiter->name.data()} == RESIDENT_NAME;
        }
        EXPECT_TRUE(!pinned_offered, "a thread pinned here is not offered");

        // Let the tester CPU run them: the one that waits is offered, with the count.
        first.thread().set_cpu_affinity_hard(CpuMask::of(WATCHED_CPU) | CpuMask::of(TESTER_CPU));
        second.thread().set_cpu_affinity_hard(CpuMask::of(WATCHED_CPU) | CpuMask::of(TESTER_CPU));
        auto offered = false;
        for (usize i = 0; i < ATTEMPTS && !offered; ++i) {
            sleep_for(POLL_INTERVAL);
            auto const waiter = scheduler.waiter_for(TESTER_CPU);
            offered = waiter.is_some() && std::string_view{waiter->name.data()} == RESIDENT_NAME &&
                      waiter->num_runnable == 2;
        }
        EXPECT_TRUE(offered, "a waiting thread the other CPU may run is offered");

        EXPECT_TRUE(second.stop(), "the second spinner ends");
        EXPECT_TRUE(first.stop(), "the first spinner ends");
    }
} // namespace
} // namespace ours
