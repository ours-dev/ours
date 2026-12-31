/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Balancer.*: the CPU a thread is placed on when it wakes, the idle CPU told of a thread that
// waits, and a busy CPU taking from a busier one. What one look takes is Steal.*'s.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/cpu_node_map.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using task::Scheduler;
    using task::Thread;

    template <typename S>
    concept HasLoad = requires(S const &s) { s.load(); };

    static_assert(!HasLoad<Scheduler>, "root Scheduler stays free of Weight load accounting");

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto SETTLE = Milliseconds(100);
    constexpr auto TAKEN_WITHIN = Milliseconds(5);
    constexpr auto WINDOW = Milliseconds(500);
    constexpr usize NUM_LOADERS = 3;
    constexpr usize NUM_EXTRA = 4;
    constexpr usize MAX_SHARERS = 8;

    // Static, so that a thread a failed join() left behind has nothing freed to write to.
    std::atomic<bool> STOP{false};

    auto spin(void *) -> i32 {
        while (!STOP.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    auto spawn_with(CpuMask const &affinity, usize const priority = task::DEFAULT_PRIORITY)
        -> Thread * {
        auto *const thread = Thread::spawn("balancer", spin, nullptr, priority);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(affinity);
        }
        return thread;
    }

    auto finish(Thread *const thread) -> bool {
        return thread == nullptr ||
               thread->join(nullptr, time::Deadline::at(time::SteadyClock::now() + LOST_AFTER)) ==
                   Status::Ok;
    }

    KTEST(Balancer, RemoteAccountingIncludesPinnedWork) {
        CpuNum cpus[2]{};
        usize num = 0;
        Scheduler::peek_active_mask().for_each([&](CpuNum const cpu) {
            if (num < 2) {
                cpus[num++] = cpu;
            }
        });
        if (num < 2) {
            KTEST_SKIP("needs a remote run queue");
        }
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(cpus[0]));
        auto const remote = cpus[1];
        STOP.store(false, std::memory_order_relaxed);
        Thread *workers[2]{};
        bool started = true;
        for (auto *&worker: workers) {
            worker = spawn_with(CpuMask::of(remote));
            started &= worker != nullptr && worker->resume() == Status::Ok;
        }

        // Both spinners stay runnable until STOP. Other work can come and go between reads.
        auto const &scheduler = Scheduler::of(remote);
        auto const count = scheduler.num_runnable();
        auto const fair_count = task::SchedulerTestAccess::fair_num_runnable(remote);
        auto const load = task::SchedulerTestAccess::fair_load(remote);
        auto const loaded = task::SchedulerTestAccess::accounting_matches(remote);
        STOP.store(true, std::memory_order_release);
        bool joined = true;
        for (auto *const worker: workers) {
            joined &= finish(worker);
        }
        auto const drained = task::SchedulerTestAccess::accounting_matches(remote);
        self->set_cpu_affinity_hard(cpu_all_mask());

        ASSERT_TRUE(started && joined, "both pinned threads ran and finished");
        EXPECT_GE(count, 2u, "both threads count even when one runs");
        EXPECT_GE(fair_count, 2u, "FairScheduler tracks its own runnable count");
        constexpr auto WEIGHT = task::priority_to_weight(task::DEFAULT_PRIORITY);
        EXPECT_TRUE(load >= WEIGHT + WEIGHT, "both weights visible to a remote reader");
        EXPECT_TRUE(loaded && drained, "locked totals match membership before and after exit");
    }

    KTEST(Balancer, AThreadLetOntoAnIdleCpuIsTakenWithoutBeingProdded) {
        CpuNum cpu[3]{};
        usize num = 0;
        Scheduler::peek_active_mask().for_each([&cpu, &num](CpuNum const c) {
            if (num < 3) {
                cpu[num++] = c;
            }
        });
        if (num < 3) {
            KTEST_SKIP("needs a CPU for this thread, a busy one and an idle one");
        }
        auto const here = cpu[0];
        auto const busy = cpu[1];
        auto const idle = cpu[2];

        // As many as the tier between the two asks a CPU to hold before one is taken from it: one
        // runs and the rest wait. Across nodes that is more than within one.
        usize num_sharers = 0;
        for (auto const *sd = Scheduler::of(busy).sched_domain(); sd != nullptr;
             sd = sd->parent()) {
            if (sd->span().test(idle)) {
                num_sharers = task::StealPolicy::min_runnable(*sd);
                break;
            }
        }
        if (num_sharers == 0 || num_sharers > MAX_SHARERS) {
            KTEST_SKIP(
                "no tier joins the two, or one set to ask for more threads than this starts");
        }

        STOP.store(false, std::memory_order_relaxed);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        // All held to |busy|.
        Thread *threads[MAX_SHARERS]{};
        auto spawned = true;
        for (usize i = 0; i < num_sharers; ++i) {
            threads[i] = spawn_with(CpuMask::of(busy));
            spawned &= threads[i] != nullptr;
            if (threads[i] != nullptr) {
                auto _ = threads[i]->resume();
            }
        }
        // Long enough for |idle| to have found nothing and halted.
        auto _ = Thread::Current::sleep_for(SETTLE, task::Interruptible::No);

        auto either = CpuMask::of(busy);
        either.set(idle);
        auto const steals = Scheduler::num_steals(idle);
        for (auto *const thread: threads) {
            if (thread != nullptr) {
                thread->set_cpu_affinity_hard(either);
            }
        }
        // Nothing but the change of affinity tells |idle|. Short, as a timer may wake it later.
        _ = Thread::Current::sleep_for(TAKEN_WITHIN, task::Interruptible::No);
        auto const taken = Scheduler::num_steals(idle) - steals;

        STOP.store(true, std::memory_order_release);
        bool joined = true;
        for (auto *const thread: threads) {
            joined &= finish(thread);
        }
        self->set_cpu_affinity_hard(cpu_all_mask());

        ASSERT_TRUE(spawned, "enough threads to share a CPU");
        EXPECT_EQ(taken, 1u, "the idle CPU took one of those waiting");
        EXPECT_TRUE(joined, "all finish");
    }

    KTEST(Balancer, ABusyCpuTakesFromABusierOne) {
        CpuNum cpus[MAX_CPU];
        usize num = 0;
        Scheduler::peek_active_mask().for_each([&cpus, &num](CpuNum const c) { cpus[num++] = c; });
        if (num < 2) {
            KTEST_SKIP("one active CPU, nothing to balance");
        }
        auto const crowded = cpus[0];
        auto const other = cpus[1];

        STOP.store(false, std::memory_order_relaxed);
        // One held to each CPU, so that none is idle, and more that wait on |crowded|.
        Thread *held[MAX_CPU]{};
        Thread *extra[NUM_EXTRA]{};
        auto spawned = true;
        for (usize i = 0; i < num; ++i) {
            held[i] = spawn_with(CpuMask::of(cpus[i]));
            spawned &= held[i] != nullptr;
            if (held[i] != nullptr) {
                auto _ = held[i]->resume();
            }
        }
        for (auto *&thread: extra) {
            thread = spawn_with(CpuMask::of(crowded));
            spawned &= thread != nullptr;
            if (thread != nullptr) {
                auto _ = thread->resume();
            }
        }

        auto const steals = Scheduler::num_steals(other);
        auto either = CpuMask::of(crowded);
        either.set(other);
        for (auto *const thread: extra) {
            if (thread != nullptr) {
                thread->set_cpu_affinity_hard(either);
            }
        }
        // Both CPUs stay busy throughout, so no idle loop looks for them.
        auto _ = Thread::Current::sleep_for(WINDOW, task::Interruptible::No);
        auto const taken = Scheduler::num_steals(other) - steals;

        STOP.store(true, std::memory_order_release);
        bool joined = true;
        for (usize i = 0; i < num; ++i) {
            joined &= finish(held[i]);
        }
        for (auto *const thread: extra) {
            joined &= finish(thread);
        }

        ASSERT_TRUE(spawned, "a spinner for each CPU and some to spare");
        EXPECT_GE(taken, 1u, "the CPU with less takes from the one with more");
        EXPECT_TRUE(taken <= NUM_EXTRA / 2 + 1, "and they do not pass threads to and fro");
        EXPECT_TRUE(joined, "all finish");
    }

    KTEST(Balancer, BusyCpusEvenOutADifferenceOfTwoThreads) {
        CpuNum cpus[MAX_CPU];
        usize num = 0;
        Scheduler::peek_active_mask().for_each([&cpus, &num](CpuNum const c) { cpus[num++] = c; });
        if (num < 3) {
            KTEST_SKIP("with two CPUs the difference is a whole thread short of the mean");
        }
        auto const crowded = cpus[0];

        STOP.store(false, std::memory_order_relaxed);
        // Three threads on |crowded| and one on every other CPU: each of those is short of the
        // mean by less than a thread, and none is idle.
        Thread *held[MAX_CPU]{};
        Thread *extra[2]{};
        auto spawned = true;
        for (usize i = 0; i < num; ++i) {
            held[i] = spawn_with(CpuMask::of(cpus[i]));
            spawned &= held[i] != nullptr;
            if (held[i] != nullptr) {
                auto _ = held[i]->resume();
            }
        }
        for (auto *&thread: extra) {
            thread = spawn_with(CpuMask::of(crowded));
            spawned &= thread != nullptr;
            if (thread != nullptr) {
                auto _ = thread->resume();
            }
        }
        for (auto *const thread: extra) {
            if (thread != nullptr) {
                thread->set_cpu_affinity_hard(cpu_all_mask());
            }
        }

        auto _ = Thread::Current::sleep_for(WINDOW, task::Interruptible::No);
        auto const left = Scheduler::of(crowded).num_runnable();

        STOP.store(true, std::memory_order_release);
        bool joined = true;
        for (usize i = 0; i < num; ++i) {
            joined &= finish(held[i]);
        }
        for (auto *const thread: extra) {
            joined &= finish(thread);
        }

        ASSERT_TRUE(spawned, "a spinner for each CPU and two to spare");
        EXPECT_TRUE(left <= 2, "another CPU took one of the two to spare");
        EXPECT_TRUE(joined, "all finish");
    }

    KTEST(Balancer, AWokenThreadGoesToTheLeastLoadedCpuItMayUse) {
        // |busy| is the lower number, so a choice of the first CPU allowed is caught.
        auto busy = INVALID_CPU_NUM;
        auto quiet = INVALID_CPU_NUM;
        Scheduler::peek_active_mask().for_each([&busy, &quiet](CpuNum const cpu) {
            if (busy == INVALID_CPU_NUM) {
                busy = cpu;
            } else if (quiet == INVALID_CPU_NUM) {
                quiet = cpu;
            }
        });
        if (quiet == INVALID_CPU_NUM) {
            KTEST_SKIP("one active CPU, nothing to choose between");
        }

        STOP.store(false, std::memory_order_relaxed);
        // Off, so that |quiet| cannot take the thread from |busy| before it is looked at.
        auto const stealing = task::StealPolicy::get(task::Knob::Enabled);
        ASSERT_TRUE(task::StealPolicy::set(task::Knob::Enabled, 0), "stealing off");
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(busy));

        Thread *loaders[NUM_LOADERS]{};
        for (auto *&loader: loaders) {
            loader = spawn_with(CpuMask::of(busy));
            if (loader != nullptr) {
                auto _ = loader->resume();
            }
        }

        auto either = CpuMask::of(busy);
        either.set(quiet);
        auto *const thread = spawn_with(either);
        auto placed = INVALID_CPU_NUM;
        if (thread != nullptr) {
            auto _ = thread->resume();
            placed = task::SchedulerTestAccess::placement(*thread).cpu;
        }

        STOP.store(true, std::memory_order_release);
        auto joined = finish(thread);
        for (auto *const loader: loaders) {
            joined &= finish(loader);
        }
        self->set_cpu_affinity_hard(cpu_all_mask());
        EXPECT_TRUE(task::StealPolicy::set(task::Knob::Enabled, stealing), "restored");

        ASSERT_TRUE(thread != nullptr, "a thread to place");
        EXPECT_EQ(placed, quiet, "placed on the CPU that holds less");
        EXPECT_TRUE(joined, "all finish");
    }

    /// The active CPUs, lowest first. |num| is not zero.
    struct ActiveCpus {
        CpuNum at[MAX_CPU];
        usize num = 0;

        ActiveCpus() {
            Scheduler::peek_active_mask().for_each([this](CpuNum const cpu) { at[num++] = cpu; });
        }
        auto first() const -> CpuNum {
            return at[0];
        }
        auto last() const -> CpuNum {
            return at[num - 1];
        }
    };

    auto held_by(CpuNum const cpu) -> usize {
        return Scheduler::of(cpu).num_runnable();
    }

    /// Stealing off and this thread on |cpu| while it lives, so that nothing moves but what a wake
    /// places.
    class Still {
      public:
        explicit Still(CpuNum const cpu) : m_stealing(task::StealPolicy::get(task::Knob::Enabled)) {
            auto _ = task::StealPolicy::set(task::Knob::Enabled, 0);
            Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(cpu));
        }
        Still(Still const &) = delete;
        auto operator=(Still const &) -> Still & = delete;
        ~Still() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
            auto _ = task::StealPolicy::set(task::Knob::Enabled, m_stealing);
        }

      private:
        usize m_stealing;
    };

    /// Spinning threads, each pinned to one CPU, ended when it goes.
    class Spinners {
      public:
        Spinners() {
            STOP.store(false, std::memory_order_relaxed);
        }
        Spinners(Spinners const &) = delete;
        auto operator=(Spinners const &) -> Spinners & = delete;
        ~Spinners() {
            STOP.store(true, std::memory_order_release);
            for (usize i = 0; i < m_num; ++i) {
                auto _ = finish(m_threads[i]);
            }
        }

        [[nodiscard]]
        auto add(CpuNum const cpu) -> bool {
            auto *const thread = spawn_with(CpuMask::of(cpu));
            if (thread == nullptr) {
                return false;
            }
            auto _ = thread->resume();
            m_threads[m_num++] = thread;
            return true;
        }

      private:
        Thread *m_threads[3 * MAX_CPU]{};
        usize m_num = 0;
    };

    // Static for the reason STOP is.
    sync::Event WAKE;

    auto wait_to_be_woken(void *) -> i32 {
        auto _ = WAKE.wait();
        return 0;
    }

    /// A thread that ran on |last|, waits to be woken, and may from then on go to any CPU.
    class Sleeper {
      public:
        explicit Sleeper(CpuNum const last) {
            WAKE.unsignal();
            m_thread = Thread::spawn("sleeper", wait_to_be_woken, nullptr, task::DEFAULT_PRIORITY);
            if (m_thread == nullptr) {
                return;
            }
            m_thread->set_cpu_affinity_hard(CpuMask::of(last));
            auto _ = m_thread->resume();
            auto const deadline = time::SteadyClock::now() + LOST_AFTER;
            while (!waits() && time::SteadyClock::now() < deadline) {
                auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
            }
            m_thread->set_cpu_affinity_hard(cpu_all_mask());
        }
        Sleeper(Sleeper const &) = delete;
        auto operator=(Sleeper const &) -> Sleeper & = delete;
        ~Sleeper() {
            end();
        }

        [[nodiscard]]
        auto waits() const -> bool {
            return m_thread != nullptr && task::SchedulerTestAccess::placement(*m_thread).state ==
                                              task::Placement::State::OffQueue;
        }

        /// The CPU it was put on. Only for one that waits().
        [[nodiscard]]
        auto wake() -> CpuNum {
            WAKE.signal();
            return task::SchedulerTestAccess::placement(*m_thread).cpu;
        }

        /// Wakes it if nothing did, and waits for it to be gone.
        auto end() -> void {
            WAKE.signal();
            auto _ = finish(m_thread);
            m_thread = nullptr;
        }

      private:
        Thread *m_thread = nullptr;
    };

    /// The first active peer CPU of |cpu| either on the same node (|is_numa == false|) or across
    /// nodes (|is_numa == true|), or INVALID_CPU_NUM.
    auto active_peer(CpuNum const cpu, bool const is_numa) -> CpuNum {
        auto peer = INVALID_CPU_NUM;
        for (auto const *sd = Scheduler::of(cpu).sched_domain(); sd != nullptr; sd = sd->parent()) {
            if (sd->has_flag(sched_domain::DomainFlags::Numa) != is_numa) {
                continue;
            }
            for (auto const &group: sd->peer_groups()) {
                (group.span & Scheduler::peek_active_mask()).for_each([&peer](CpuNum const other) {
                    if (peer == INVALID_CPU_NUM) {
                        peer = other;
                    }
                });
            }
        }
        return peer;
    }

    KTEST(Balancer, TwoHeavyThreadsDoNotShareACpuBesideOneOfLightThreads) {
        ActiveCpus const cpus;
        auto const crowded = cpus.last();
        auto const other = active_peer(crowded, false);
        if (other == INVALID_CPU_NUM) {
            KTEST_SKIP("it takes two active CPUs of one node");
        }

        // Two light threads held to |other| keep it busy. The two loads differ by more than one
        // heavy thread, and |other| is short of the mean by less than one.
        Spinners lights;
        ASSERT_TRUE(lights.add(other) && lights.add(other), "two light threads");
        Thread *heavy[2]{};
        auto spawned = true;
        for (auto *&thread: heavy) {
            thread = spawn_with(CpuMask::of(crowded), task::HIGHEST_PRIORITY);
            spawned &= thread != nullptr && thread->resume() == Status::Ok;
        }
        auto either = CpuMask::of(crowded);
        either.set(other);
        for (auto *const thread: heavy) {
            if (thread != nullptr) {
                thread->set_cpu_affinity_hard(either);
            }
        }

        auto _ = Thread::Current::sleep_for(WINDOW, task::Interruptible::No);
        CpuNum at[2] = {INVALID_CPU_NUM, INVALID_CPU_NUM};
        for (usize i = 0; i < 2; ++i) {
            if (heavy[i] != nullptr) {
                at[i] = task::SchedulerTestAccess::placement(*heavy[i]).cpu;
            }
        }

        STOP.store(true, std::memory_order_release);
        auto joined = true;
        for (auto *const thread: heavy) {
            joined &= finish(thread);
        }

        ASSERT_TRUE(spawned, "two heavy threads");
        EXPECT_NE(at[0], at[1], "each heavy thread has a CPU of its own");
        EXPECT_TRUE(joined, "all finish");
    }

    /// The highest active CPU with an active one of its node, not the lowest, and one of another
    /// node; or none.
    auto cpu_between_peers(ActiveCpus const &cpus) -> CpuNum {
        for (auto i = cpus.num; i > 0; --i) {
            auto const cpu = cpus.at[i - 1];
            auto const near = active_peer(cpu, false);
            if (near != INVALID_CPU_NUM && near != cpus.first() &&
                active_peer(cpu, true) != INVALID_CPU_NUM) {
                return cpu;
            }
        }
        return INVALID_CPU_NUM;
    }

    KTEST(Balancer, AWokenThreadReturnsToTheIdleCpuItLastRanOn) {
        ActiveCpus const cpus;
        if (cpus.num < 3) {
            KTEST_SKIP("it takes another idle CPU below the one the thread ran on");
        }
        Still const still{cpus.first()};
        Sleeper sleeper{cpus.last()};
        ASSERT_TRUE(sleeper.waits(), "a thread that ran and waits");
        EXPECT_EQ(sleeper.wake(), cpus.last(), "back where it ran");
    }

    KTEST(Balancer, AWokenThreadStaysWhenEveryCpuHoldsAsMany) {
        ActiveCpus const cpus;
        if (cpus.num < 2) {
            KTEST_SKIP("one active CPU, nothing to choose between");
        }
        Still const still{cpus.first()};
        Sleeper sleeper{cpus.last()};
        ASSERT_TRUE(sleeper.waits(), "a thread that ran and waits");
        Spinners spinners;
        for (usize i = 1; i < cpus.num; ++i) {
            ASSERT_TRUE(spinners.add(cpus.at[i]), "a spinner for each other CPU");
        }
        for (usize i = 0; i < cpus.num; ++i) {
            ASSERT_EQ(held_by(cpus.at[i]), usize{1}, "one thread on each CPU");
        }
        EXPECT_EQ(sleeper.wake(), cpus.last(), "no CPU holds fewer, so where it ran");
    }

    KTEST(Balancer, AWokenThreadTakesAnIdleCpuOfItsNodeBeforeAnother) {
        ActiveCpus const cpus;
        auto const last = cpu_between_peers(cpus);
        if (last == INVALID_CPU_NUM) {
            KTEST_SKIP("it takes two nodes, one of two CPUs that are not the lowest");
        }
        auto const near = active_peer(last, false);
        Still const still{cpus.first()};
        Sleeper sleeper{last};
        ASSERT_TRUE(sleeper.waits(), "a thread that ran and waits");
        Spinners spinners;
        ASSERT_TRUE(spinners.add(last), "its CPU is taken");
        EXPECT_EQ(sleeper.wake(), near, "the idle CPU of the node it ran on");
    }

    KTEST(Balancer, AWokenThreadLeavesItsNodeOnlyForTwoThreadsFewer) {
        ActiveCpus const cpus;
        auto const last = cpu_between_peers(cpus);
        if (last == INVALID_CPU_NUM) {
            KTEST_SKIP("it takes two nodes, one of two CPUs that are not the lowest");
        }
        auto const near = active_peer(last, false);
        // Not this thread's CPU, so that what |far| holds is the spinners alone.
        auto far = INVALID_CPU_NUM;
        for (usize i = 1; i < cpus.num && far == INVALID_CPU_NUM; ++i) {
            auto const other = cpus.at[i];
            if (mm::CpuNodeMap::node_of(other) != mm::CpuNodeMap::node_of(last)) {
                far = other;
            }
        }
        if (far == INVALID_CPU_NUM) {
            KTEST_SKIP("the only CPU of another node is this thread's");
        }
        Still const still{cpus.first()};
        Spinners spinners;
        // Two on every CPU, this thread counted on its own, and one on |far|.
        for (usize i = 0; i < cpus.num; ++i) {
            auto const cpu = cpus.at[i];
            ASSERT_TRUE(spinners.add(cpu), "a spinner");
            if (cpu != cpus.first() && cpu != far) {
                ASSERT_TRUE(spinners.add(cpu), "a second spinner");
            }
        }
        {
            Sleeper sleeper{last};
            ASSERT_TRUE(sleeper.waits(), "a thread that ran and waits");
            ASSERT_EQ(held_by(last), usize{2}, "two on its CPU");
            ASSERT_EQ(held_by(far), usize{1}, "one on the far CPU");
            EXPECT_EQ(sleeper.wake(), last, "one thread fewer does not take it off its node");
        }
        if (auto const *llc = Scheduler::of(last).llc_domain(); llc != nullptr) {
            auto same_node_peers = llc->span() & Scheduler::peek_active_mask();
            same_node_peers.set(last, false);
            same_node_peers.for_each([&spinners](CpuNum const cpu) { auto _ = spinners.add(cpu); });
        }
        ASSERT_TRUE(spinners.add(last), "and a third on its CPU");
        Sleeper sleeper{last};
        ASSERT_TRUE(sleeper.waits(), "a thread that ran and waits");
        ASSERT_EQ(held_by(last), usize{3}, "three on its CPU");
        ASSERT_EQ(held_by(near), usize{3}, "and on the other of its node");
        EXPECT_EQ(sleeper.wake(), far, "two threads fewer does");
    }
} // namespace
} // namespace ours
