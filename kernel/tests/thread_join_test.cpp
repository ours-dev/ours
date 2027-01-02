/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// ThreadJoin.JoinAndDetachFollowTheirContract: Thread::join() and detach()
// against the contract on their declarations
// (kernel/include/ours/task/thread.hpp) and design option B
// (.agents/tasks/thread-join/DESIGN.md).
//
//   - joining a thread that has already exited returns its return code;
//   - joining a thread that is still running waits for it to exit;
//   - a join that reaches its deadline answers TimeOut and gives its claim
//     back, so a second join succeeds;
//   - while a join is in progress, a second join and a detach() both answer
//     BadState;
//   - joining a detached thread answers BadState;
//   - detach() of a thread that has already exited reaps it.
//
// The `stress` run option adds, per round, one joinable thread per CPU, each
// joined at once, so exits race joins on every CPU; `n=<rounds>` says how
// many, 2000 without it, the count the recorded stress runs used. Run it on
// dbg_1, where lockdep and the PI-lock assertions are compiled in.
//
// Each case is written so that a join() that did not reap its thread leaves
// the shared state leaked rather than freed under a thread that may still use
// it: a broken join() shows up as a failed check, not as a use after free.
//
// An in-kernel test rather than a unit test for the reason mutex.stress
// gives: a join's slow path is the scheduler.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/priv/alloc_failure.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>
#include <string_view>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <ktest/thread_group.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// How long a thread a join waits for runs before it returns: long enough
    /// that the join is certainly parked by then.
    constexpr auto RUN_FOR = Milliseconds(20);
    /// The deadline of a join that is meant to time out.
    constexpr auto SHORT_WAIT = Milliseconds(10);
    /// The stress round count when a run picked `stress` without `n`: the
    /// count every recorded stress run used (2000 rounds of one thread per
    /// CPU took about five seconds on the dbg image).
    constexpr usize DEFAULT_STRESS_ROUNDS = 2000;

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

    auto deadline_after(Duration const delta) -> time::Deadline {
        return time::Deadline::at(time::SteadyClock::now() + delta);
    }

    /// Whether |thread| is Dead. Read under its PI lock, which guards the
    /// state; |thread| must be one nobody can have freed.
    auto is_dead(Thread *const thread) -> bool {
        Guard const guard{thread->get_pi_lock(), IrqSave};
        return thread->state() == Thread::State::Dead;
    }

    /// Whether |thread| is parked. Same rule as is_dead().
    auto is_parked(Thread *const thread) -> bool {
        Guard const guard{thread->get_pi_lock(), IrqSave};
        return thread->is_state_parked();
    }

    /// What a joinable thread of this test does, in order: optionally wait on
    /// |release|, optionally run for RUN_FOR, record when it returns, and
    /// return |retcode|. On the heap, and freed only once the thread is
    /// known to be reaped -- or leaked.
    struct Target {
        i32 retcode = 0;
        bool wait_for_release = false;
        bool run_a_while = false;
        sync::Event release;
        TimePoint<> returning_at;
        std::atomic<bool> returning{false};
    };

    auto target_routine(void *arg) -> i32 {
        auto &t = *static_cast<Target *>(arg);
        if (t.wait_for_release) {
            auto _ = t.release.wait();
        }
        if (t.run_a_while) {
            auto _ = Thread::Current::sleep_for(RUN_FOR, task::Interruptible::No);
        }
        // Read before |returning| is published: a detached thread's state is
        // freed by the test as soon as it sees that, so nothing may read |t|
        // after it.
        auto const retcode = t.retcode;
        t.returning_at = time::SteadyClock::now();
        t.returning.store(true, std::memory_order_release);
        return retcode;
    }

    /// Spawns a joinable thread running |target|: not detached, resumed.
    auto spawn_joinable(Target *const target, CpuNum const cpu = INVALID_CPU_NUM) -> Thread * {
        auto *const thread =
            Thread::spawn("join-test", target_routine, target, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            return nullptr;
        }
        if (cpu != INVALID_CPU_NUM) {
            thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        }
        auto _ = thread->resume();
        return thread;
    }

    /// Frees |target| if |reaped|, which says its thread is gone; otherwise
    /// the thread may still use it, and it is leaked.
    auto settle(Target *const target, bool const reaped) -> void {
        if (reaped) {
            delete target;
            return;
        }
        log::error("threadjoin:   the thread was not reaped; leaking its state");
    }

    auto check_join_after_exit() -> void {
        auto *const target = new (mm::ALLOC_KERNEL) Target{};
        target->retcode = 42;
        auto *const thread = spawn_joinable(target);
        if (thread == nullptr) {
            delete target;
            FAIL("spawn a joinable thread");
        }
        auto const exited = poll_until([thread] { return is_dead(thread); });
        EXPECT_TRUE(exited, "the thread exits");
        if (!exited) {
            settle(target, false);
            return;
        }

        i32 retcode = -1;
        auto const status = thread->join(&retcode, time::Deadline::infinite());
        log::info("threadjoin:   join after exit answered {}, retcode {}", to_string(status),
                  retcode);
        EXPECT_TRUE(status == Status::Ok && retcode == 42,
                    "joining a thread that has exited returns its return code");
        settle(target, status == Status::Ok);
    }

    auto check_join_waits() -> void {
        auto *const target = new (mm::ALLOC_KERNEL) Target{};
        target->retcode = 7;
        target->run_a_while = true;
        auto *const thread = spawn_joinable(target);
        if (thread == nullptr) {
            delete target;
            FAIL("spawn a joinable thread");
        }

        i32 retcode = -1;
        auto const status = thread->join(&retcode, time::Deadline::infinite());
        auto const joined_at = time::SteadyClock::now();
        auto const waited = status == Status::Ok &&
                            target->returning.load(std::memory_order_acquire) &&
                            joined_at >= target->returning_at;
        EXPECT_TRUE(waited && retcode == 7,
                    "joining a running thread waits for it to exit, then returns its return code");
        settle(target, status == Status::Ok);
    }

    auto check_join_times_out() -> void {
        auto *const target = new (mm::ALLOC_KERNEL) Target{};
        target->retcode = 3;
        target->wait_for_release = true;
        auto *const thread = spawn_joinable(target);
        if (thread == nullptr) {
            delete target;
            FAIL("spawn a joinable thread");
        }

        i32 retcode = -1;
        auto const started = time::SteadyClock::now();
        auto const first = thread->join(&retcode, deadline_after(SHORT_WAIT));
        auto const elapsed = time::SteadyClock::now() - started;
        EXPECT_TRUE(first == Status::TimeOut && retcode == -1 && elapsed >= SHORT_WAIT,
                    "a join that reaches its deadline answers TimeOut and leaves retcode alone");

        target->release.signal();
        auto const second = thread->join(&retcode, time::Deadline::infinite());
        EXPECT_TRUE(second == Status::Ok && retcode == 3,
                    "and gives its claim back: a second join reaps the thread");
        settle(target, second == Status::Ok);
    }

    /// The joiner of check_one_reaper(): detached, so it frees itself.
    struct Joiner {
        Thread *target_thread = nullptr;
        Status status = Status::Ok;
        i32 retcode = -1;
        std::atomic<bool> joining{false};
        std::atomic<bool> done{false};
    };

    auto joiner_routine(void *arg) -> i32 {
        auto &j = *static_cast<Joiner *>(arg);
        j.joining.store(true, std::memory_order_release);
        j.status = j.target_thread->join(&j.retcode, time::Deadline::infinite());
        // Last touch of |j|: once the test sees this, it frees it.
        j.done.store(true, std::memory_order_release);
        return 0;
    }

    auto check_one_reaper() -> void {
        auto *const target = new (mm::ALLOC_KERNEL) Target{};
        auto *const joiner = new (mm::ALLOC_KERNEL) Joiner{};
        target->retcode = 4;
        target->wait_for_release = true;

        auto *const thread = spawn_joinable(target);
        if (thread == nullptr) {
            delete target;
            delete joiner;
            FAIL("spawn a joinable thread");
        }
        joiner->target_thread = thread;
        auto *const joiner_thread =
            Thread::spawn("join-test-joiner", joiner_routine, joiner, task::DEFAULT_PRIORITY);
        if (joiner_thread == nullptr) {
            target->release.signal();
            settle(target, false);
            delete joiner;
            FAIL("spawn the joiner");
        }
        auto _ = joiner_thread->detach();
        auto _ = joiner_thread->resume();

        // The joiner parks only inside join(), and only once it holds the
        // claim. It is alive while parked there: |thread| has not exited.
        auto const parked = poll_until([joiner, joiner_thread] {
            return joiner->done.load(std::memory_order_acquire) ||
                   (joiner->joining.load(std::memory_order_acquire) && is_parked(joiner_thread));
        });
        auto const claimed = parked && !joiner->done.load(std::memory_order_acquire);
        EXPECT_TRUE(claimed, "the joiner waits in join()");

        if (claimed) {
            i32 retcode = -1;
            auto const second = thread->join(&retcode, deadline_after(SHORT_WAIT));
            EXPECT_TRUE(second == Status::BadState,
                        "a second join while one is in progress answers BadState");
            EXPECT_TRUE(thread->detach() == Status::BadState,
                        "and so does detach(): the joiner holds the claim");
        }

        target->release.signal();
        auto const finished =
            poll_until([joiner] { return joiner->done.load(std::memory_order_acquire); });
        auto const reaped = finished && joiner->status == Status::Ok;
        EXPECT_TRUE(reaped && joiner->retcode == 4, "the joiner reaps the thread");
        settle(target, reaped);
        if (finished) {
            delete joiner;
        }
    }

    auto check_join_of_detached() -> void {
        auto *const target = new (mm::ALLOC_KERNEL) Target{};
        target->wait_for_release = true;
        auto *const thread = spawn_joinable(target);
        if (thread == nullptr) {
            delete target;
            FAIL("spawn a joinable thread");
        }
        auto const detached = thread->detach();
        EXPECT_TRUE(detached == Status::Ok, "a running thread can be detached");

        i32 retcode = -1;
        auto const status = thread->join(&retcode, deadline_after(SHORT_WAIT));
        EXPECT_TRUE(status == Status::BadState, "joining a detached thread answers BadState");

        // Detached, it frees itself once released, and stops reading
        // |target| once it says it is returning.
        target->release.signal();
        auto const returned =
            poll_until([target] { return target->returning.load(std::memory_order_acquire); });
        settle(target, returned);
    }

    auto check_detach_after_exit() -> void {
        auto *const target = new (mm::ALLOC_KERNEL) Target{};
        auto *const thread = spawn_joinable(target);
        if (thread == nullptr) {
            delete target;
            FAIL("spawn a joinable thread");
        }
        auto const exited = poll_until([thread] { return is_dead(thread); });
        EXPECT_TRUE(exited, "the thread exits");
        if (!exited) {
            settle(target, false);
            return;
        }
        auto const status = thread->detach();
        EXPECT_TRUE(status == Status::Ok, "detach() of a thread that has exited reaps it");
        settle(target, status == Status::Ok);
    }

    /// Per round, one joinable thread per CPU, joined in spawn order as soon
    /// as all are spawned: the early ones have exited, the late ones are still
    /// starting, so both join paths run, and exits race joins on every CPU.
    auto check_stress(usize const rounds) -> void {
        auto const num_cpus = Cpu::num_online_cpus();
        constexpr usize MAX_CPUS = 64;
        auto width = num_cpus;
        if (width > MAX_CPUS) {
            width = MAX_CPUS;
        }

        usize bad = 0;
        auto const started = time::SteadyClock::now();
        for (usize round = 0; round < rounds && bad == 0; ++round) {
            Target *targets[MAX_CPUS] = {};
            Thread *threads[MAX_CPUS] = {};
            for (usize i = 0; i < width; ++i) {
                targets[i] = new (mm::ALLOC_KERNEL) Target{};
                targets[i]->retcode = static_cast<i32>(round * width + i);
                threads[i] = spawn_joinable(targets[i], static_cast<CpuNum>(i));
            }
            for (usize i = 0; i < width; ++i) {
                if (threads[i] == nullptr) {
                    bad += 1;
                    delete targets[i];
                    continue;
                }
                i32 retcode = -1;
                auto const status = threads[i]->join(&retcode, time::Deadline::infinite());
                if (status != Status::Ok || retcode != targets[i]->retcode) {
                    bad += 1;
                }
                settle(targets[i], status == Status::Ok);
            }
        }
        auto const elapsed = time::SteadyClock::now() - started;
        log::info("threadjoin:   stress: {} round(s) x {} thread(s) in {} ms, {} bad", rounds,
                  width, duration_cast<Milliseconds>(elapsed).count(), bad);
        EXPECT_TRUE(bad == 0, "every stressed join reaps its thread with its return code");
    }

    /// What the counter |name| stands at, over every CPU.
    auto total_of(std::string_view const name) -> isize {
        for (auto const &descriptor: gktl::Counter::descriptors()) {
            if (name == descriptor.name) {
                return gktl::Counter{&descriptor}.sum_across_all_cpus();
            }
        }
        ADD_FAILURE("there is no counter {}", name);
        return 0;
    }

    auto made_so_far() -> isize {
        return total_of("thread.spawn");
    }

    auto destroyed_so_far() -> isize {
        return total_of("thread.destroy");
    }

    auto return_at_once(void *) -> i32 {
        return 0;
    }

    KTEST(ThreadJoin, EveryThreadIsDestroyedOnce) {
        constexpr auto NUM_THREADS = isize{32};
        auto const made = made_so_far();
        auto const destroyed = destroyed_so_far();

        for (auto i = isize{0}; i < NUM_THREADS; ++i) {
            auto *const thread =
                Thread::spawn("join-test/once", return_at_once, nullptr, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(thread, "spawn a thread");
            auto const detached = i % 2 == 0;
            if (detached) {
                EXPECT_OK(thread->detach());
            }
            auto _ = thread->resume();
            if (!detached) {
                EXPECT_OK(thread->join(nullptr, deadline_after(LOST_AFTER)));
            }
        }
        EXPECT_TRUE(poll_until([&] { return destroyed_so_far() - destroyed >= NUM_THREADS; }),
                    "every thread is destroyed");
        EXPECT_EQ(destroyed_so_far() - destroyed, made_so_far() - made, "and once");
    }

#if MM_TEST_ALLOC_FAILURE
    KTEST(ThreadJoin, ASpawnThatFailsLeavesNoThread) {
        auto const made = made_so_far();
        auto const destroyed = destroyed_so_far();
        {
            // The thread itself is the first object, its stack's are after it.
            mm::test::AllocationFailure const failure{mm::test::AllocationSite::Object, 1};
            EXPECT_TRUE(Thread::spawn("join-test/fails", return_at_once, nullptr,
                                      task::DEFAULT_PRIORITY) == nullptr,
                        "there is no memory for its stack");
            EXPECT_TRUE(failure.triggered(), "which is what failed");
        }
        EXPECT_EQ(made_so_far() - made, 1, "a thread was made");
        EXPECT_EQ(destroyed_so_far() - destroyed, 1, "and destroyed");
    }
#endif

    /// A thread that exits while another CPU holds its run queue's lock, which keeps it on its
    /// stack between its exit and the switch away from it.
    struct HeldExit {
        /// Ends an attempt whose thread was stopped short of its exit, by a tick of its CPU that
        /// wanted the same lock.
        static constexpr auto HOLD_LIMIT = Milliseconds(50);
        /// Long enough for a join that does not wait for the switch to be back.
        static constexpr auto HELD_PAST_THE_NEWS = Milliseconds(5);

        CpuNum exits_on;
        std::atomic<bool> at_its_end{false};
        std::atomic<bool> held{false};
        std::atomic<bool> told{false};
        std::atomic<bool> let_go{false};
    };

    auto exit_once_held(void *arg) -> i32 {
        auto &exit = *static_cast<HeldExit *>(arg);
        exit.at_its_end.store(true, std::memory_order_release);
        while (!exit.held.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 11;
    }

    auto hold_the_switch(void *arg) -> i32 {
        auto &exit = *static_cast<HeldExit *>(arg);
        while (!exit.at_its_end.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        task::SchedulerTestAccess::with_run_queue_held(exit.exits_on, [&exit] {
            exit.held.store(true, std::memory_order_release);
            auto const spin_until = [](TimePoint<> const end, auto const &condition) {
                while (!condition() && time::SteadyClock::now() < end) {
                    arch::spin_hint();
                }
            };
            spin_until(time::SteadyClock::now() + HeldExit::HOLD_LIMIT,
                       [&exit] { return exit.told.load(std::memory_order_acquire); });
            spin_until(time::SteadyClock::now() + HeldExit::HELD_PAST_THE_NEWS,
                       [] { return false; });
            exit.let_go.store(true, std::memory_order_release);
        });
        return 0;
    }

    /// The exit itself tells the joiner, and the joiner frees the thread only once it is off its
    /// stack.
    KTEST(ThreadJoin, AJoinerToldOfTheExitWaitsForTheSwitch) {
        constexpr auto ATTEMPTS = 10;
        auto const online = CpuMask(Cpu::online_mask());
        if (Cpu::num_online_cpus() < 3) {
            KTEST_SKIP("needs a CPU each for the exit, the lock's holder and the joiner");
        }
        CpuNum cpus[3]{};
        auto found = 0_usize;
        online.for_each([&](CpuNum const cpu) {
            if (found < 3) {
                cpus[found++] = cpu;
            }
        });
        Thread::Current::migrate_to(cpus[0]);

        auto told_on_its_stack = false;
        for (auto attempt = 0; attempt < ATTEMPTS && !told_on_its_stack; ++attempt) {
            HeldExit exit{.exits_on = cpus[1]};
            ktest::ThreadGroup threads;
            auto *const holder =
                threads.spawn("join-test/holder", hold_the_switch, &exit, task::DEFAULT_PRIORITY);
            auto *const thread =
                threads.spawn("join-test/held", exit_once_held, &exit, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(holder);
            ASSERT_NONNULL(thread);
            holder->set_cpu_affinity_hard(CpuMask::of(cpus[2]));
            thread->set_cpu_affinity_hard(CpuMask::of(cpus[1]));
            auto _ = holder->resume();
            auto _ = thread->resume();

            // A wait whose deadline has passed is a look at the event.
            auto &exited = task::SchedulerTestAccess::exited(*thread);
            while (!exit.let_go.load(std::memory_order_acquire) && !told_on_its_stack) {
                told_on_its_stack = exited.wait(time::Deadline::at(time::SteadyClock::now()),
                                                task::Interruptible::No) == Status::Ok &&
                                    !exit.let_go.load(std::memory_order_acquire);
            }
            exit.told.store(true, std::memory_order_release);

            auto retcode = i32{-1};
            EXPECT_OK(threads.join(thread, &retcode));
            EXPECT_EQ(retcode, 11);
            EXPECT_TRUE(exit.let_go.load(std::memory_order_acquire),
                        "the join is back while the thread is on its stack");
            EXPECT_OK(threads.join(holder));
        }
        Thread::Current::get()->set_cpu_affinity_hard(online);
        EXPECT_TRUE(told_on_its_stack, "the exit told its joiner ahead of the switch");
    }

    KTEST(ThreadJoin, JoinAndDetachFollowTheirContract) {
        check_join_after_exit();
        check_join_waits();
        check_join_times_out();
        check_one_reaper();
        check_join_of_detached();
        check_detach_after_exit();
        // The old command ran the stress rounds only when the console line
        // said `stress ROUNDS`; the option keeps that, with `n` for the round
        // count.
        if (ktest::options().get_usize("stress", 0) != 0) {
            check_stress(ktest::options().get_usize("n", DEFAULT_STRESS_ROUNDS));
        }
    }
} // namespace
} // namespace ours
