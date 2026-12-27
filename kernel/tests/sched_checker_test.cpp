/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// SchedChecker.*: the checker on a live machine (sched_checker::turn_on()). The test thread keeps to
// one CPU, two or three spinners start on a second and may run on a third, which is left idle.
//
// Across two NUMA nodes two threads are one short of what a CPU asks before it takes from the other
// node, so with stealing on the state lasts too, and must be called allowed.
//
// With stealing off the idle CPU takes none of them, so the state lasts and the checker must say the
// rules allow it. With stealing on it takes one at once, and no look may confirm anything. A window
// cut short by turn_off() must leave no watch behind.
//
// The checker looks once a second, so each case waits for a few looks.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/cpu_node_map.hpp>
#include <ours/task/count_log.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>
#include <string_view>

#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <sched_checker/checker.hpp>

namespace ours {
namespace {
    using task::CountLog;
    using task::Scheduler;
    using task::StealPolicy;
    using task::Thread;

    constexpr CpuNum TESTER_CPU = 0;
    constexpr CpuNum CROWDED_CPU = 1;
    constexpr CpuNum IDLE_CPU = 2;
    constexpr auto WAIT_WITHIN = Seconds(10);
    /// Long enough for a new thread to start and reach its queue.
    constexpr auto SETTLE = Milliseconds(20);
    constexpr char const *SPINNER_NAME = "checker-spin";

    auto sleep_for(Duration const duration) -> void {
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
    }

    /// Waits for |condition|, asking every |interval|.
    template <typename Condition>
    auto poll_until(Condition const &condition, Duration const interval) -> bool {
        auto const deadline = time::SteadyClock::now() + WAIT_WITHIN;
        while (!condition()) {
            if (time::SteadyClock::now() >= deadline) {
                return false;
            }
            sleep_for(interval);
        }
        return true;
    }

    /// The knob's value for as long as it lives.
    class Stealing {
      public:
        explicit Stealing(bool const on) : m_before(StealPolicy::get(task::Knob::Enabled)) {
            m_took = StealPolicy::set(task::Knob::Enabled, on ? 1 : 0);
        }
        Stealing(Stealing const &) = delete;
        auto operator=(Stealing const &) -> Stealing & = delete;
        ~Stealing() {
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

    /// The checker on for as long as it lives.
    class Checking {
      public:
        Checking() {
            sched_checker::turn_on();
        }
        Checking(Checking const &) = delete;
        auto operator=(Checking const &) -> Checking & = delete;
        ~Checking() {
            sched_checker::turn_off();
        }
    };

    struct Shared {
        std::atomic<bool> stop{false};
    };

    auto spinner_routine(void *const arg) -> i32 {
        auto &shared = *static_cast<Shared *>(arg);
        while (!shared.stop.load(std::memory_order_acquire)) {
        }
        return 0;
    }

    /// Spinners started on CROWDED_CPU and then let onto IDLE_CPU too. The test thread keeps to
    /// TESTER_CPU while they live.
    class Crowd {
      public:
        static constexpr usize MAX_SIZE = 3;

        explicit Crowd(usize const size) {
            Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(TESTER_CPU));
            m_shared = new (mm::ALLOC_KERNEL) Shared();
            for (usize i = 0; m_shared != nullptr && i < size && i < MAX_SIZE; ++i) {
                auto *const thread =
                    Thread::spawn(SPINNER_NAME, spinner_routine, m_shared, task::DEFAULT_PRIORITY);
                if (thread == nullptr) {
                    break;
                }
                thread->set_cpu_affinity_hard(CpuMask::of(CROWDED_CPU));
                auto _ = thread->resume();
                m_threads[m_size++] = thread;
            }
            sleep_for(SETTLE);
            for (usize i = 0; i < m_size; ++i) {
                m_threads[i]->set_cpu_affinity_hard(CpuMask::of(CROWDED_CPU) |
                                                    CpuMask::of(IDLE_CPU));
            }
        }
        Crowd(Crowd const &) = delete;
        auto operator=(Crowd const &) -> Crowd & = delete;

        ~Crowd() {
            if (m_shared != nullptr) {
                m_shared->stop.store(true, std::memory_order_release);
            }
            auto joined = true;
            for (usize i = 0; i < m_size; ++i) {
                auto const deadline = time::Deadline::at(time::SteadyClock::now() + WAIT_WITHIN);
                joined &= m_threads[i]->join(nullptr, deadline) == Status::Ok;
            }
            // Leaked if one did not end: it still reads this.
            if (joined) {
                delete m_shared;
            }
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        }

        [[nodiscard]]
        auto size() const -> usize {
            return m_size;
        }

      private:
        Shared *m_shared = nullptr;
        Thread *m_threads[MAX_SIZE]{};
        usize m_size = 0;
    };

    auto ended(sched_checker::Counters const &counters) -> u64 {
        return counters.dismissed + counters.missed + counters.allowed_by_policy +
               counters.abandoned;
    }

    auto has_three_cpus() -> bool {
        return Cpu::online_mask().count() > IDLE_CPU;
    }

    auto idle_cpu_is_on_another_node() -> bool {
        return mm::CpuNodeMap::node_of(IDLE_CPU) != mm::CpuNodeMap::node_of(CROWDED_CPU);
    }

    /// Says what the checker counted since |before|, for the log of a run.
    auto report(char const *const what, sched_checker::Counters const &before) -> void {
        auto const now = sched_checker::status().counters;
        log::info("sched_checker.test: {}: {} looks, {} suspects: {} dismissed, {} missed, {} "
                  "allowed by policy, {} abandoned",
                  what, now.looks - before.looks, now.suspects - before.suspects,
                  now.dismissed - before.dismissed, now.missed - before.missed,
                  now.allowed_by_policy - before.allowed_by_policy,
                  now.abandoned - before.abandoned);
    }

    KTEST(SchedChecker, AThreadLeftWaitingWithStealingOffIsAllowedByPolicy) {
        if (!has_three_cpus()) {
            KTEST_SKIP("needs a third CPU");
        }
        Stealing const off{false};
        ASSERT_TRUE(off.took(), "stealing off");
        Crowd const crowd{2};
        ASSERT_EQ(crowd.size(), 2U);
        auto const before = sched_checker::status().counters;

        Checking const checking;
        auto const found = poll_until(
            [] {
                auto const now = sched_checker::status();
                return now.last.is_some() && now.last->idle == IDLE_CPU &&
                       now.last->victim == CROWDED_CPU;
            },
            Milliseconds(50));

        EXPECT_TRUE(found, "the idle CPU beside the crowded one is found");
        auto const now = sched_checker::status();
        if (now.last.is_some()) {
            EXPECT_TRUE(now.last->verdict == sched_checker::Verdict::AllowedByPolicy,
                        "the rules forbid the take");
            EXPECT_TRUE(std::string_view{now.last->waiter.data()} == SPINNER_NAME,
                        "the waiting thread is named");
            EXPECT_EQ(now.last->num_runnable, 2U);
            EXPECT_EQ(now.last->idle_log.highest(), 0U);
            EXPECT_EQ(now.last->victim_log.lowest(), 2U);
        }
        EXPECT_TRUE(now.counters.allowed_by_policy > before.allowed_by_policy, "it is counted");
        EXPECT_EQ(now.counters.missed, before.missed);
        report("stealing off, 2 spinners", before);
    }

    KTEST(SchedChecker, AcrossNodesOneWaiterIsAllowedByPolicy) {
        if (!has_three_cpus() || !idle_cpu_is_on_another_node()) {
            KTEST_SKIP("needs the idle CPU on another node than the crowded one");
        }
        constexpr u64 SUSPECTS = 5;
        Stealing const on{true};
        ASSERT_TRUE(on.took(), "stealing on");
        Crowd const crowd{2};
        ASSERT_EQ(crowd.size(), 2U);
        auto const before = sched_checker::status().counters;

        Checking const checking;
        auto const judged = poll_until(
            [&before] {
                auto const now = sched_checker::status().counters;
                return ended(now) - ended(before) >= SUSPECTS;
            },
            Milliseconds(50));

        EXPECT_TRUE(judged, "each look suspects the idle CPU");
        auto const now = sched_checker::status().counters;
        EXPECT_GE(now.allowed_by_policy - before.allowed_by_policy, SUSPECTS - 1);
        EXPECT_EQ(now.missed, before.missed);
        report("stealing on, 2 spinners", before);
    }

    KTEST(SchedChecker, NothingIsConfirmedWhileStealingWorks) {
        if (!has_three_cpus()) {
            KTEST_SKIP("needs a third CPU");
        }
        Stealing const on{true};
        ASSERT_TRUE(on.took(), "stealing on");
        Crowd const crowd{Crowd::MAX_SIZE};
        ASSERT_EQ(crowd.size(), Crowd::MAX_SIZE);
        auto const before = sched_checker::status().counters;

        Checking const checking;
        auto const looked = poll_until(
            [&before] { return sched_checker::status().counters.looks >= before.looks + 3; },
            Milliseconds(50));

        EXPECT_TRUE(looked, "the checker looks once a second");
        auto const now = sched_checker::status().counters;
        EXPECT_EQ(now.missed, before.missed);
        EXPECT_EQ(now.allowed_by_policy, before.allowed_by_policy);
        report("stealing on, 3 spinners", before);
    }

    KTEST(SchedChecker, AWindowCutShortIsAbandonedAndWatchesNothing) {
        if (!has_three_cpus()) {
            KTEST_SKIP("needs a third CPU");
        }
        Stealing const off{false};
        ASSERT_TRUE(off.took(), "stealing off");
        Crowd const crowd{2};
        ASSERT_EQ(crowd.size(), 2U);
        auto const before = sched_checker::status().counters;

        sched_checker::turn_on();
        sched_checker::turn_on();
        auto const watching = poll_until(
            [] { return sched_checker::status().state == sched_checker::State::Watching; },
            Milliseconds(1));
        sched_checker::turn_off();
        sched_checker::turn_off();

        EXPECT_TRUE(watching, "a look with a suspect opens a window");
        auto const after = sched_checker::status();
        EXPECT_TRUE(after.state == sched_checker::State::Off, "it is off");
        EXPECT_TRUE(after.counters.abandoned > before.abandoned, "the window is counted");
        EXPECT_EQ(after.counters.suspects, ended(after.counters));
        CountLog log;
        EXPECT_TRUE(Scheduler::of(CROWDED_CPU).watch_count(log).is_some(),
                    "the crowded CPU is no longer watched");
        EXPECT_TRUE(Scheduler::of(IDLE_CPU).watch_count(log).is_some(),
                    "the idle CPU is no longer watched");
    }
} // namespace
} // namespace ours
