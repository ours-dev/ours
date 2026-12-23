/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// What a release of a contended Mutex leaves behind, and what the thread it wakes finds. A release
// leaves the Mutex free and wakes the waiter at the head of the queue, which competes for it. One
// that finds it held again claims the next release, and that release hands the Mutex over.
//
//   MutexWake.AReleaseLeavesTheMutexFreeWhileTheWaiterIsOnItsWay: the releaser takes it again
//   before the woken thread has run, and wakes no second one when it lets go. What the releaser
//   then carries is MutexPi's, in pi_chain_test.cpp.
//
//   MutexWake.AWokenWaiterThatFindsItHeldKeepsItsPlaceAndGetsTheNextRelease: it parks again ahead
//   of a thread that came after it, and the next release makes it the holder.
//
//   MutexWake.NobodyOvertakesAClaim: a waiter spinning on another CPU has the Mutex before the
//   releaser has it again, however soon that one asks.
//
//   MutexHandoff.SaysWhichCpuTheNewHolderIsOn: a thread waits on the releaser's CPU, or on
//   another, and the Mutex names that CPU once the thread holds it.
//
//   MutexHandoff.TheReleaserDoesNotSpinInTheNewHoldersWay: after a hand-over on one CPU, the one
//   that let go asks again before the other has run. The other cannot run while it spins, so it
//   must not. A contender spins on the bet that the holder runs on another CPU and is about to let
//   go, so the Mutex has to say which CPU the holder is on, whichever way it came to hold it.
//
// Why an in-kernel test: a release wakes a thread, and where and when it runs is the scheduler's.
// The cases on one CPU hold preemption off to keep the woken thread from running, which makes them
// say the same on every boot.
#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <atomic>

#include "mutex_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using sync::MutexTestAccess;
    using task::Thread;
    using time::SteadyClock;

    constexpr CpuNum RELEASERS_CPU = 1;
    constexpr CpuNum OTHER_CPU = 2;

    constexpr usize TRIALS = 20;
    constexpr usize NOT_YET = ~usize{0};
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto JOIN_WITHIN = Seconds(20);

    /// A thread that takes the Mutex once and says what it saw while it held it.
    struct Waiter {
        sync::Mutex *mutex = nullptr;
        std::atomic<usize> *turns = nullptr;
        Thread *thread = nullptr;
        /// Its place among those that took the Mutex, NOT_YET until it has.
        std::atomic<usize> turn{NOT_YET};
        SteadyClock::TimePoint ran;
        CpuNum said = INVALID_CPU_NUM;
    };

    /// The Mutex and what the releaser saw of it. The releaser writes, the test reads once it has
    /// joined it. Freed once every thread is joined.
    struct Case {
        sync::Mutex mutex;
        std::atomic<usize> turns{0};
        Waiter waiter[2];
        CpuNum waiters_cpu = RELEASERS_CPU;

        /// False when a thread could not be started or did not end: it may still read the case.
        bool all_back = true;
        bool left_free = false;
        usize queued_after_release = 0;
        usize queued_after_second_release = 0;
        bool claimed = false;
        Thread const *handed_to = nullptr;
        CpuNum said = INVALID_CPU_NUM;
        usize claims = 0;
        usize overtaken = 0;
        usize trials = 0;
        usize in_the_way = 0;
        Duration longest{0};
    };

    auto nap() -> void {
        auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
    }

    auto queued(sync::Mutex &mutex) -> usize {
        auto &queue = MutexTestAccess::queue(mutex);
        Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{queue.get_lock()};
        return queue.size();
    }

    auto waiter_routine(void *const arg) -> i32 {
        auto &waiter = *static_cast<Waiter *>(arg);
        waiter.mutex->acquire();
        waiter.ran = SteadyClock::now();
        waiter.said = MutexTestAccess::holder_cpu(*waiter.mutex);
        waiter.turn.store(waiter.turns->fetch_add(1, std::memory_order_relaxed),
                          std::memory_order_release);
        waiter.mutex->release();
        return 0;
    }

    auto spawn_on(char const *name, Thread::StartRoutine const entry, void *const arg,
                  CpuNum const cpu, usize const priority) -> Thread * {
        auto *const thread = Thread::spawn(name, entry, arg, priority);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(cpu));
            auto _ = thread->resume();
        }
        return thread;
    }

    auto join(Thread *const thread) -> bool {
        return thread != nullptr &&
               thread->join(nullptr, time::Deadline::at(SteadyClock::now() + JOIN_WITHIN)) ==
                   Status::Ok;
    }

    /// By the holder: starts waiter |i| and returns once |queued_then| threads wait. False if it
    /// did not come to that.
    auto queue_waiter(Case &c, usize const i, usize const priority, usize const queued_then)
        -> bool {
        auto &waiter = c.waiter[i];
        waiter.mutex = &c.mutex;
        waiter.turns = &c.turns;
        waiter.turn.store(NOT_YET, std::memory_order_relaxed);
        waiter.thread = spawn_on("mutex-waiter", waiter_routine, &waiter, c.waiters_cpu, priority);
        if (waiter.thread == nullptr) {
            return false;
        }
        auto const give_up = SteadyClock::now() + JOIN_WITHIN;
        while (queued(c.mutex) != queued_then) {
            if (SteadyClock::now() >= give_up) {
                return false;
            }
            nap();
        }
        return true;
    }

    /// By the holder, with both waiters on its CPU: lets go and takes the Mutex back before the
    /// woken one can run. False, holding nothing, if the release did not leave it free: asking for
    /// it then would park with preemption off.
    TA_NO_THREAD_SAFETY_ANALYSIS auto take_it_back(Case &c) -> bool {
        task::AutoPreemptDisabler const no_preempt;
        c.mutex.release();
        c.left_free = c.mutex.holder() == nullptr;
        c.queued_after_release = queued(c.mutex);
        if (!c.left_free) {
            return false;
        }
        c.mutex.acquire();
        return true;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS auto leaving_it_free_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);

        c.mutex.acquire();
        if (!queue_waiter(c, 0, task::DEFAULT_PRIORITY, 1) ||
            !queue_waiter(c, 1, task::DEFAULT_PRIORITY, 2)) {
            c.all_back = false;
            c.mutex.release();
            return 0;
        }

        if (take_it_back(c)) {
            task::AutoPreemptDisabler const no_preempt;
            c.mutex.release();
            c.queued_after_second_release = queued(c.mutex);
        }
        c.all_back = join(c.waiter[0].thread) && join(c.waiter[1].thread);
        return 0;
    }

    /// Holds the Mutex until the woken waiter has run, found it held and parked again.
    auto wait_for_a_claim(Case &c, usize const queued_then) -> bool {
        auto const give_up = SteadyClock::now() + JOIN_WITHIN;
        while (!MutexTestAccess::claimed(c.mutex) || queued(c.mutex) != queued_then) {
            if (SteadyClock::now() >= give_up) {
                return false;
            }
            nap();
        }
        return true;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS auto keeping_its_place_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);

        c.mutex.acquire();
        if (!queue_waiter(c, 0, task::DEFAULT_PRIORITY, 1) ||
            !queue_waiter(c, 1, task::DEFAULT_PRIORITY, 2)) {
            c.all_back = false;
            c.mutex.release();
            return 0;
        }

        if (take_it_back(c)) {
            c.claimed = wait_for_a_claim(c, 2);
            {
                task::AutoPreemptDisabler const no_preempt;
                c.mutex.release();
                c.handed_to = c.mutex.holder();
                c.said = MutexTestAccess::holder_cpu(c.mutex);
            }
        }
        c.all_back = join(c.waiter[0].thread) && join(c.waiter[1].thread);
        return 0;
    }

    auto claiming_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        auto &waiter = c.waiter[0];
        for (usize trial = 0; trial < TRIALS; ++trial) {
            c.mutex.acquire();
            if (!queue_waiter(c, 0, task::DEFAULT_PRIORITY, 1)) {
                c.all_back = false;
                c.mutex.release();
                return 0;
            }
            c.mutex.release();
            c.mutex.acquire();
            // Not yet: the woken thread is on its way, and finds the Mutex held when it gets there.
            if (waiter.turn.load(std::memory_order_acquire) == NOT_YET) {
                auto const give_up = SteadyClock::now() + JOIN_WITHIN;
                while (!MutexTestAccess::claimed(c.mutex) && SteadyClock::now() < give_up) {
                    arch::spin_hint();
                }
                if (MutexTestAccess::claimed(c.mutex)) {
                    c.claims += 1;
                    c.mutex.release();
                    c.mutex.acquire();
                    if (waiter.turn.load(std::memory_order_acquire) == NOT_YET) {
                        c.overtaken += 1;
                    }
                }
            }
            c.mutex.release();
            if (!join(waiter.thread)) {
                c.all_back = false;
                return 0;
            }
        }
        return 0;
    }

    auto saying_where_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        c.mutex.acquire();
        if (!queue_waiter(c, 0, task::DEFAULT_PRIORITY, 1)) {
            c.all_back = false;
            c.mutex.release();
            return 0;
        }
        c.mutex.release();
        c.all_back = join(c.waiter[0].thread);
        return 0;
    }

    /// Hands the Mutex over to a waiter of this CPU and asks for it again, and notes how long after
    /// that the waiter ran.
    TA_NO_THREAD_SAFETY_ANALYSIS auto asking_again_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        auto &waiter = c.waiter[0];
        for (usize trial = 0; trial < TRIALS; ++trial) {
            c.mutex.acquire();
            if (!queue_waiter(c, 0, task::DEFAULT_PRIORITY, 1)) {
                c.all_back = false;
                c.mutex.release();
                return 0;
            }
            SteadyClock::TimePoint asked;
            bool handed = false;
            if (take_it_back(c)) {
                handed = wait_for_a_claim(c, 1);
                // The woken thread would take this CPU at once; only the park may give it up.
                task::AutoPreemptDisabler const no_preempt;
                c.mutex.release();
                asked = SteadyClock::now();
                c.mutex.acquire();
                c.mutex.release();
            }
            if (!join(waiter.thread)) {
                c.all_back = false;
                return 0;
            }
            // The waiter was done first: nobody was there to be in its way.
            if (!handed || waiter.ran < asked) {
                continue;
            }
            auto const after = waiter.ran - asked;
            c.trials += 1;
            if (after >= sync::Mutex::SPIN_MAX_DURATION) {
                c.in_the_way += 1;
            }
            c.longest = std::max(c.longest, Duration(after));
        }
        return 0;
    }

    /// Runs |releaser| on its CPU to its end. False if it, or a thread it started, could not be
    /// started or did not end: |c| is then leaked.
    auto run(Case &c, Thread::StartRoutine const releaser) -> bool {
        auto *const thread =
            spawn_on("mutex-releaser", releaser, &c, RELEASERS_CPU, task::DEFAULT_PRIORITY);
        return join(thread) && c.all_back;
    }

    KTEST(MutexWake, AReleaseLeavesTheMutexFreeWhileTheWaiterIsOnItsWay) {
        if (!Cpu::is_online(RELEASERS_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        ASSERT_TRUE(run(*c, leaving_it_free_routine), "every thread ends; leaking the case");

        EXPECT_TRUE(c->left_free, "nobody holds the Mutex while the woken thread is on its way");
        EXPECT_EQ(c->queued_after_release, usize{1}, "one waiter is woken");
        EXPECT_EQ(c->queued_after_second_release, usize{1},
                  "a release wakes nobody while a woken thread is still on its way");
        delete c;
    }

    KTEST(MutexWake, AWokenWaiterThatFindsItHeldKeepsItsPlaceAndGetsTheNextRelease) {
        if (!Cpu::is_online(RELEASERS_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        ASSERT_TRUE(run(*c, keeping_its_place_routine), "every thread ends; leaking the case");

        EXPECT_TRUE(c->claimed, "a woken waiter that finds the Mutex held claims the next release");
        EXPECT_TRUE(c->handed_to == c->waiter[0].thread,
                    "which makes it the holder, ahead of the one that came after it");
        EXPECT_EQ(c->said, RELEASERS_CPU, "and names its CPU");
        EXPECT_EQ(c->waiter[0].turn.load(std::memory_order_acquire), usize{0}, "it takes it first");
        EXPECT_EQ(c->waiter[1].turn.load(std::memory_order_acquire), usize{1}, "the other next");
        delete c;
    }

    KTEST(MutexWake, NobodyOvertakesAClaim) {
        if (!Cpu::is_online(RELEASERS_CPU) || !Cpu::is_online(OTHER_CPU)) {
            KTEST_SKIP("needs a third CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        c->waiters_cpu = OTHER_CPU;
        ASSERT_TRUE(run(*c, claiming_routine), "every thread ends; leaking the case");
        auto const claims = c->claims;
        auto const overtaken = c->overtaken;
        delete c;

        log::info("mutexwake: {} of {} woken waiters claimed", claims, TRIALS);
        EXPECT_GT(claims, usize{0}, "a woken waiter found the Mutex held");
        EXPECT_EQ(overtaken, usize{0}, "and had it before the releaser had it again");
    }

    KTEST(MutexHandoff, SaysWhichCpuTheNewHolderIsOn) {
        if (!Cpu::is_online(RELEASERS_CPU) || !Cpu::is_online(OTHER_CPU)) {
            KTEST_SKIP("needs a third CPU");
        }

        for (auto const waiters_cpu: {RELEASERS_CPU, OTHER_CPU}) {
            auto *const c = new (mm::ALLOC_KERNEL) Case{};
            ASSERT_NONNULL(c, "allocate the case");
            c->waiters_cpu = waiters_cpu;
            ASSERT_TRUE(run(*c, saying_where_routine), "both threads end; leaking the case");
            auto const said = c->waiter[0].said;
            delete c;
            EXPECT_EQ(said, waiters_cpu, "the Mutex names the CPU of the thread that holds it");
        }
    }

    KTEST(MutexHandoff, TheReleaserDoesNotSpinInTheNewHoldersWay) {
        if (!Cpu::is_online(RELEASERS_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        ASSERT_TRUE(run(*c, asking_again_routine), "every thread ends; leaking the case");
        auto const trials = c->trials;
        auto const in_the_way = c->in_the_way;
        log::info("mutexhandoff: {} of {} new holders waited out a whole spin, the longest wait "
                  "{} us",
                  in_the_way, trials, c->longest.count() / 1000);
        delete c;

        EXPECT_GT(trials, usize{0}, "the releaser asked again before the new holder was done");
        // A machine that stood still makes a trial long, whatever the Mutex does.
        EXPECT_LE(in_the_way * 2, trials,
                  "the new holder runs as soon as the releaser has to wait");
    }
} // namespace
} // namespace ours
