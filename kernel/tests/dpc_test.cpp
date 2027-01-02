/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Dpc.StopsAndStartsWorkers: a CPU's Dpc workers stopped and started again
// (DpcRunner::stop_workers(), step 1 of .agents/tasks/archive/2610/cpu-hotplug/PLAN.md),
// on the highest online CPU, which taking a CPU offline will do first. What
// it checks, in order:
//
//   - a Dpc enqueued on the CPU runs there, before anything is stopped;
//   - the workers stop, and a second stop finds none (BadState);
//   - a Dpc enqueued while they are stopped stays queued and does not run;
//   - a thread that exits on the CPU meanwhile is joined: the switch off it
//     tells its joiner, with no Dpc in between;
//   - once the workers are started again, the queued Dpc runs there, once;
//   - with the workers stopped again, another CPU takes over a Dpc queued
//     there (DpcRunner::take_over_from(), what taking the CPU offline does
//     once it has stopped), and runs it.
//
// The others check what cancel() and cancel_sync() answer for a Dpc that is
// queued, running, released by its callback, or on its way to another CPU.
//
// Why an in-kernel test: the workers are threads, and what is checked is
// where and whether the scheduler runs them.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/dpc.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <atomic>

#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <ktest/thread_group.hpp>
#include <ktl/vec.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::Thread;

    /// How long a Dpc or a thread may take before the test calls it lost:
    /// under QEMU's TCG every wake is a pair of context switches on emulated
    /// CPUs.
    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// How long the test waits to see that something did not happen.
    constexpr auto SETTLE = Milliseconds(20);
    /// What the thread that exits while the workers are stopped returns.
    constexpr i32 RETCODE = 7;

    auto deadline_after(Duration const delta) -> time::Deadline {
        return time::Deadline::at(time::SteadyClock::now() + delta);
    }

    /// Polls |condition| until it holds or LOST_AFTER has passed.
    template <typename Condition>
    auto poll_until(Condition const &condition) -> bool {
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!condition()) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// What one probe Dpc saw: how many times it ran, and on which CPU.
    struct Probe {
        std::atomic<u32> runs{0};
        std::atomic<CpuNum> ran_on{INVALID_CPU_NUM};
    };

    auto probe_routine(Dpc *const dpc) -> void {
        auto &probe = *dpc->arg<Probe>();
        probe.ran_on.store(Cpu::id(), std::memory_order_relaxed);
        probe.runs.fetch_add(1, std::memory_order_release);
    }

    /// The test's state, on the heap: a Dpc must not be destroyed while it
    /// is queued, so a run that fails with one still queued leaks this
    /// rather than freeing it.
    struct State {
        Probe before;
        Dpc before_dpc{probe_routine, &before};
        Probe stopped;
        Dpc stopped_dpc{probe_routine, &stopped};
        Probe moved;
        Dpc moved_dpc{probe_routine, &moved};
        /// The CPU a take-over runs on, and the CPU taken over.
        CpuNum taker = INVALID_CPU_NUM;
        CpuNum taken = INVALID_CPU_NUM;
        /// Set by an enqueuer once its Dpc is queued; nothing touches the
        /// state through it after.
        std::atomic<bool> enqueued{false};
        Dpc *to_enqueue = nullptr;
    };

    auto enqueue_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        auto _ = DpcRunner::enqueue(*state.to_enqueue, DpcRunner::Level::Normal);
        state.enqueued.store(true, std::memory_order_release);
        return 0;
    }

    auto exit_routine(void *) -> i32 {
        return RETCODE;
    }

    auto take_over_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        DpcRunner::take_over_from(state.taken);
        return 0;
    }

    /// A thread pinned to |cpu| running |routine| on |arg|, started; null
    /// when it could not be made.
    auto spawn_on(CpuNum const cpu, char const *const name, Thread::StartRoutine const routine,
                  void *const arg, bool const detached) -> Thread * {
        auto *const thread = Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            return nullptr;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        // detach() fails only for a thread that is Dead or claimed by a
        // join(), and one just spawned is neither; resume() answers only Ok.
        if (detached) {
            auto _ = thread->detach();
        }
        auto _ = thread->resume();
        return thread;
    }

    /// Enqueues |dpc| on |cpu|, from a detached thread pinned there, and
    /// waits until it is queued.
    auto enqueue_on(State &state, CpuNum const cpu, Dpc &dpc) -> bool {
        state.to_enqueue = &dpc;
        state.enqueued.store(false, std::memory_order_relaxed);
        if (spawn_on(cpu, "dpc.test/enqueue", enqueue_routine, &state, true) == nullptr) {
            return false;
        }
        return poll_until([&state] { return state.enqueued.load(std::memory_order_acquire); });
    }

    KTEST(Dpc, StopsAndStartsWorkers) {
        auto target = CpuNum{0};
        Cpu::online_mask().for_each([&target](CpuNum const cpu) { target = cpu; });
        log::info("Dpc: stopping the Dpc workers of CPU {}", target);

        auto *const state = new (mm::ALLOC_KERNEL) State();
        ASSERT_NONNULL(state, "allocate the test's state");

        auto ok = true;
        auto const first_ran = enqueue_on(*state, target, state->before_dpc) && poll_until([state] {
                                   return state->before.runs.load(std::memory_order_acquire) == 1;
                               }) &&
                               state->before.ran_on.load(std::memory_order_relaxed) == target;
        EXPECT_TRUE(first_ran, "a Dpc enqueued on the CPU runs there");
        ok = ok && first_ran;

        // If the stop fails, the CPU's Dpc workers may still hold a Dpc from
        // |state|, so this failure path leaks the state rather than freeing it
        // under them.
        ASSERT_OK(DpcRunner::stop_workers(target, deadline_after(LOST_AFTER)), "its workers stop");

        auto const second_stopped = DpcRunner::stop_workers(target, deadline_after(LOST_AFTER));
        EXPECT_EQ(second_stopped, Status::BadState, "a second stop finds no workers");
        ok = ok && second_stopped == Status::BadState;

        auto const queued = enqueue_on(*state, target, state->stopped_dpc);
        EXPECT_TRUE(queued, "a Dpc is enqueued on it while they are stopped");
        ok = ok && queued;
        auto _ = Thread::Current::sleep_for(SETTLE, task::Interruptible::No);
        auto const stayed_queued = state->stopped.runs.load(std::memory_order_acquire) == 0 &&
                                   state->stopped_dpc.state() == Dpc::State::Queued;
        EXPECT_TRUE(stayed_queued, "and stays queued, not run");
        ok = ok && stayed_queued;

        // The switch off a thread tells its joiner, not a Dpc.
        auto *const exiting = spawn_on(target, "dpc.test/exit", exit_routine, nullptr, false);
        auto retcode = i32{0};
        auto const joined = exiting != nullptr &&
                            exiting->join(&retcode, deadline_after(LOST_AFTER)) == Status::Ok &&
                            retcode == RETCODE;
        EXPECT_TRUE(joined, "a thread that exits there meanwhile is joined");
        ok = ok && joined;

        DpcRunner::start_workers(target);
        auto const queued_ran = poll_until([state] {
                                    return state->stopped.runs.load(std::memory_order_acquire) != 0;
                                }) &&
                                state->stopped.ran_on.load(std::memory_order_relaxed) == target;
        EXPECT_TRUE(queued_ran, "once they start again, the queued Dpc runs there");
        ok = ok && queued_ran;
        auto _ = Thread::Current::sleep_for(SETTLE, task::Interruptible::No);
        auto const ran_once = state->stopped.runs.load(std::memory_order_acquire) == 1;
        EXPECT_TRUE(ran_once, "once");
        ok = ok && ran_once;
        // Another CPU to take over from this one, if there is one.
        Cpu::online_mask().for_each([state, target](CpuNum const cpu) {
            if (cpu != target && state->taker == INVALID_CPU_NUM) {
                state->taker = cpu;
            }
        });
        if (state->taker != INVALID_CPU_NUM) {
            state->taken = target;
            auto const moved_queued =
                DpcRunner::stop_workers(target, deadline_after(LOST_AFTER)) == Status::Ok &&
                enqueue_on(*state, target, state->moved_dpc);
            EXPECT_TRUE(moved_queued, "with the workers stopped again, a Dpc is queued there");
            ok = ok && moved_queued;
            auto *const taker =
                spawn_on(state->taker, "dpc.test/take-over", take_over_routine, state, false);
            auto const taken = taker != nullptr &&
                               taker->join(nullptr, deadline_after(LOST_AFTER)) == Status::Ok &&
                               poll_until([state] {
                                   return state->moved.runs.load(std::memory_order_acquire) == 1;
                               }) &&
                               state->moved.ran_on.load(std::memory_order_relaxed) == state->taker;
            EXPECT_TRUE(taken, "and another CPU takes it over and runs it");
            ok = ok && taken;
            DpcRunner::start_workers(target);
        }

        if (!ok) {
            // A Dpc may still be queued on |state|, so the test leaks it rather
            // than freeing it under the worker that runs it.
            FAIL("a check failed; leaking the test's state");
        }
        // Each has run, and its callback may still be returning.
        for (auto *const dpc: {&state->before_dpc, &state->stopped_dpc, &state->moved_dpc}) {
            auto _ = DpcRunner::cancel_sync(*dpc);
        }
        delete state;
    }

    /// A Dpc whose callback stays in it until told to leave.
    class HeldDpc {
      public:
        HeldDpc() = default;
        HeldDpc(HeldDpc const &) = delete;
        auto operator=(HeldDpc const &) -> HeldDpc & = delete;
        ~HeldDpc() {
            leave();
            auto _ = DpcRunner::cancel_sync(m_dpc);
        }

        auto dpc() -> Dpc & {
            return m_dpc;
        }

        auto wait_until_entered() const -> bool {
            return poll_until([this] { return m_entered.load(std::memory_order_acquire); });
        }

        auto leave() -> void {
            m_leave.store(true, std::memory_order_release);
        }

        auto has_left() const -> bool {
            return m_left.load(std::memory_order_acquire);
        }

      private:
        static auto run(Dpc *const dpc) -> void {
            auto &self = *dpc->arg<HeldDpc>();
            self.m_entered.store(true, std::memory_order_release);
            while (!self.m_leave.load(std::memory_order_acquire)) {
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            self.m_left.store(true, std::memory_order_release);
        }

        std::atomic<bool> m_entered{false};
        std::atomic<bool> m_leave{false};
        std::atomic<bool> m_left{false};
        Dpc m_dpc{&HeldDpc::run, this};
    };

    KTEST(Dpc, CancelOfARunningOneIsBadState) {
        HeldDpc held;
        EXPECT_TRUE(DpcRunner::cancel(held.dpc()) == Status::NotFound, "nothing to cancel yet");
        ASSERT_OK(DpcRunner::enqueue(held.dpc(), DpcRunner::Level::Low));
        ASSERT_TRUE(held.wait_until_entered(), "its callback starts");

        EXPECT_TRUE(held.dpc().state() == Dpc::State::Running, "it is Running");
        EXPECT_TRUE(DpcRunner::cancel(held.dpc()) == Status::BadState, "and cannot be cancelled");

        held.leave();
        EXPECT_TRUE(poll_until([&held] { return held.dpc().state() == Dpc::State::Idle; }),
                    "once its callback returns it is Idle");
        EXPECT_TRUE(held.has_left(), "and not before");
        EXPECT_TRUE(DpcRunner::cancel(held.dpc()) == Status::NotFound, "with nothing to cancel");
    }

    KTEST(Dpc, CancelSyncWaitsForTheCallback) {
        HeldDpc held;
        EXPECT_TRUE(DpcRunner::cancel_sync(held.dpc()) == Status::NotFound, "nothing to wait for");
        ASSERT_OK(DpcRunner::enqueue(held.dpc(), DpcRunner::Level::Low));
        ASSERT_TRUE(held.wait_until_entered(), "its callback starts");

        struct Canceller {
            HeldDpc &held;
            std::atomic<bool> returned{false};
            bool left_first = false;
            Status status = Status::Ok;

            static auto run(void *const arg) -> i32 {
                auto &self = *static_cast<Canceller *>(arg);
                self.status = DpcRunner::cancel_sync(self.held.dpc());
                self.left_first = self.held.has_left();
                self.returned.store(true, std::memory_order_release);
                return 0;
            }
        };
        Canceller cancellers[2] = {{.held = held}, {.held = held}};
        {
            ktest::ThreadGroup threads{[&held] { held.leave(); }};
            for (auto &canceller: cancellers) {
                auto *const thread = threads.spawn("dpc.test/cancel", &Canceller::run, &canceller,
                                                   task::DEFAULT_PRIORITY);
                ASSERT_NONNULL(thread);
                auto _ = thread->resume();
            }
            auto _ = Thread::Current::sleep_for(SETTLE, task::Interruptible::No);
            for (auto const &canceller: cancellers) {
                EXPECT_FALSE(canceller.returned.load(std::memory_order_acquire),
                             "a canceller waits while the callback runs");
            }
        }
        for (auto const &canceller: cancellers) {
            EXPECT_TRUE(canceller.left_first, "and returns after it");
            EXPECT_TRUE(canceller.status == Status::NotFound, "having cancelled nothing");
        }
    }

    KTEST(Dpc, CancelSyncWaitsForNoOtherDpc) {
        // So that both are on one queue.
        Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(Cpu::id()));
        HeldDpc first;
        HeldDpc second;
        ASSERT_OK(DpcRunner::enqueue(first.dpc(), DpcRunner::Level::Low));
        ASSERT_TRUE(first.wait_until_entered(), "one callback runs");
        ASSERT_OK(DpcRunner::enqueue(second.dpc(), DpcRunner::Level::Low));
        first.leave();
        auto const status = DpcRunner::cancel_sync(first.dpc());
        EXPECT_TRUE(status == Status::NotFound, "the first has run");
        EXPECT_TRUE(second.wait_until_entered(), "and the second runs after it");
        EXPECT_FALSE(second.has_left(), "which the first canceller did not wait for");
    }

    /// A Dpc that frees what it is in, or enqueues itself again, from its callback.
    struct Released {
        static inline std::atomic<u32> ALIVE{0};

        u32 runs_left;
        Dpc dpc{&Released::run, this};

        explicit Released(u32 const runs) : runs_left(runs) {
            ALIVE.fetch_add(1, std::memory_order_relaxed);
        }
        Released(Released const &) = delete;
        auto operator=(Released const &) -> Released & = delete;
        ~Released() {
            ALIVE.fetch_sub(1, std::memory_order_release);
        }

        static auto run(Dpc *const dpc) -> void {
            auto *const self = dpc->arg<Released>();
            DpcRunner::release(*dpc);
            self->runs_left -= 1;
            if (self->runs_left != 0) {
                auto _ = DpcRunner::enqueue(*dpc, DpcRunner::Level::Normal);
                return;
            }
            delete self;
        }
    };

    KTEST(Dpc, AReleasedOneMayGoOrRunAgain) {
        for (auto const runs: {1U, 2U, 50U}) {
            auto *const released = new (mm::ALLOC_KERNEL) Released(runs);
            ASSERT_NONNULL(released);
            ASSERT_OK(DpcRunner::enqueue(released->dpc, DpcRunner::Level::Normal));
            ASSERT_TRUE(
                poll_until([] { return Released::ALIVE.load(std::memory_order_acquire) == 0; }),
                "it runs {} time(s) and frees itself", runs);
        }
    }

    /// Dpcs queued on a CPU without workers, cancelled by two threads, each every other one, while
    /// another CPU takes them over and runs them: each is cancelled or run, never both and never
    /// neither. Two, because what a cancel under the wrong queue's lock breaks is a neighbour's
    /// unlinking, by the taking CPU's worker or by another cancel.
    struct Race {
        static constexpr usize BATCH = 64;
        static constexpr u32 ROUNDS = 200;
        static constexpr usize MAX_BEHIND = 16;

        struct Entry {
            std::atomic<u32> runs{0};
            u32 cancelled = 0;
            Dpc dpc{[](Dpc *const dpc) {
                        dpc->arg<Entry>()->runs.fetch_add(1, std::memory_order_relaxed);
                    },
                    this};
        };

        CpuNum target = INVALID_CPU_NUM;
        std::atomic<bool> stop{false};
        /// The round the queueing thread works on, and how many of its Dpcs are queued.
        std::atomic<u32> round{0};
        std::atomic<usize> num_queued{0};
        /// The last round whose odd entries the second canceller is through with.
        std::atomic<u32> odd_done{0};
        Entry entries[BATCH];

        /// Cancels every other entry from |first| on, each once it is queued. Further behind the
        /// queueing each round, so that what is cancelled is on either CPU's queue or between them.
        auto cancel_from(usize const first, u32 const in_round) -> void {
            auto const behind = usize{in_round} % MAX_BEHIND;
            for (auto i = first; i < BATCH; i += 2) {
                auto const wanted = std::min(i + behind + 1, BATCH);
                while (num_queued.load(std::memory_order_acquire) < wanted) {
                    arch::spin_hint();
                }
                entries[i].cancelled = DpcRunner::cancel(entries[i].dpc) == Status::Ok ? 1 : 0;
            }
        }

        /// Waits for the round after |done|; false when there is none.
        auto wait_for_round_after(u32 const done) const -> bool {
            while (round.load(std::memory_order_acquire) == done) {
                if (stop.load(std::memory_order_acquire)) {
                    return false;
                }
                arch::spin_hint();
            }
            return true;
        }

        static auto cancel_odd(void *const arg) -> i32 {
            auto &self = *static_cast<Race *>(arg);
            for (auto done = u32{0}; self.wait_for_round_after(done);) {
                done += 1;
                self.cancel_from(1, done);
                self.odd_done.store(done, std::memory_order_release);
            }
            return 0;
        }

        static auto queue_them(void *const arg) -> i32 {
            auto &self = *static_cast<Race *>(arg);
            for (auto done = u32{0}; self.wait_for_round_after(done);) {
                done += 1;
                for (auto &entry: self.entries) {
                    auto _ = DpcRunner::enqueue(entry.dpc, DpcRunner::Level::Normal);
                    self.num_queued.fetch_add(1, std::memory_order_release);
                }
            }
            return 0;
        }

        static auto take_them(void *const arg) -> i32 {
            auto &self = *static_cast<Race *>(arg);
            while (!self.stop.load(std::memory_order_acquire)) {
                DpcRunner::take_over_from(self.target);
                // This CPU's worker takes its turn.
                Thread::Current::yield();
            }
            return 0;
        }
    };

    KTEST(Dpc, CancelMeetsATakeOver) {
        static Race RACE;
        ktl::Vec<CpuNum> cpus;
        Cpu::online_mask().for_each(
            [&cpus](CpuNum const cpu) { EXPECT_TRUE(cpus.try_push_back(cpu).is_ok()); });
        if (cpus.size() < 4) {
            KTEST_SKIP("needs a CPU each to queue, to take over, and to cancel twice");
        }
        RACE.target = cpus[3];
        RACE.stop.store(false, std::memory_order_relaxed);
        RACE.round.store(0, std::memory_order_relaxed);
        RACE.odd_done.store(0, std::memory_order_relaxed);
        Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(cpus[0]));

        ASSERT_OK(DpcRunner::stop_workers(RACE.target, deadline_after(LOST_AFTER)));
        auto num_cancelled = u32{0};
        auto num_ran = u32{0};
        {
            ktest::ThreadGroup threads{[] { RACE.stop.store(true, std::memory_order_release); }};
            auto const start = [&threads](char const *const name,
                                          Thread::StartRoutine const routine, CpuNum const cpu) {
                auto *const thread = threads.spawn(name, routine, &RACE, task::DEFAULT_PRIORITY);
                if (thread == nullptr) {
                    return false;
                }
                thread->set_cpu_affinity_hard(CpuMask::of(cpu));
                return thread->resume() == Status::Ok;
            };
            auto const started = start("dpc.test/queue", &Race::queue_them, RACE.target) &&
                                 start("dpc.test/cancel", &Race::cancel_odd, cpus[2]) &&
                                 start("dpc.test/take", &Race::take_them, cpus[1]);
            EXPECT_TRUE(started);
            for (auto round = u32{1}; started && round <= Race::ROUNDS; ++round) {
                for (auto &entry: RACE.entries) {
                    entry.runs.store(0, std::memory_order_relaxed);
                    entry.cancelled = 0;
                }
                RACE.num_queued.store(0, std::memory_order_relaxed);
                RACE.round.store(round, std::memory_order_release);
                RACE.cancel_from(0, round);
                while (RACE.odd_done.load(std::memory_order_acquire) != round) {
                    arch::spin_hint();
                }
                auto num_wrong = usize{0};
                for (auto &entry: RACE.entries) {
                    entry.cancelled += DpcRunner::cancel_sync(entry.dpc) == Status::Ok ? 1 : 0;
                    auto const runs = entry.runs.load(std::memory_order_relaxed);
                    num_wrong += entry.cancelled + runs == 1 ? 0 : 1;
                    num_cancelled += entry.cancelled;
                    num_ran += runs;
                }
                EXPECT_EQ(num_wrong, 0U, "round {}: each is cancelled or run", round);
            }
        }
        DpcRunner::start_workers(RACE.target);
        log::info("Dpc: {} cancelled, {} taken over and run", num_cancelled, num_ran);
    }

    KTEST(Dpc, ReleaseAndCrossTierReenqueueRacesCancel) {
        constexpr auto TARGET_RUNS = u32{80};
        struct HopState {
            std::atomic<u32> runs{0};
            std::atomic<bool> stop{false};
            Dpc dpc{&HopState::callback, this};

            static auto callback(Dpc *const self_dpc) -> void {
                auto *const st = self_dpc->arg<HopState>();
                auto const n = st->runs.fetch_add(1, std::memory_order_acq_rel) + 1;
                DpcRunner::release(*self_dpc);
                if (!st->stop.load(std::memory_order_acquire) && n < TARGET_RUNS) {
                    auto const next_tier =
                        (n % 2 == 0) ? DpcRunner::Level::Low : DpcRunner::Level::Normal;
                    auto _ = DpcRunner::enqueue(*self_dpc, next_tier);
                }
            }
        };

        auto *const state = new (mm::ALLOC_KERNEL) HopState();
        ASSERT_NONNULL(state);
        {
            ktest::ThreadGroup threads{
                [state] { state->stop.store(true, std::memory_order_release); }};
            auto *const canceller = threads.spawn(
                "dpc.test/hop-cancel",
                [](void *const arg) -> i32 {
                    auto *const st = static_cast<HopState *>(arg);
                    while (!st->stop.load(std::memory_order_acquire)) {
                        if (DpcRunner::cancel(st->dpc) == Status::Ok) {
                            auto _ = DpcRunner::enqueue(st->dpc, DpcRunner::Level::Low);
                        }
                        Thread::Current::yield();
                    }
                    return 0;
                },
                state, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(canceller);
            auto _ = canceller->resume();
            auto _ = DpcRunner::enqueue(state->dpc, DpcRunner::Level::Low);
            auto const finished = poll_until(
                [state] { return state->runs.load(std::memory_order_acquire) >= TARGET_RUNS; });
            state->stop.store(true, std::memory_order_release);
            EXPECT_TRUE(finished, "cross-tier release+reenqueue completed under cancel races");
        }
        auto _ = DpcRunner::cancel_sync(state->dpc);
        EXPECT_EQ(state->dpc.state(), Dpc::State::Idle, "dpc is idle after cancel_sync");
        delete state;
    }

} // namespace
} // namespace ours
