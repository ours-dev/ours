/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// MutexHandoff: what a contender finds after a release has handed a Mutex to a thread that waited.
// A contender spins on the bet that the holder runs on another CPU and is about to let go, so the
// Mutex has to say which CPU the holder is on, whichever way it came to hold it.
//
//   MutexHandoff.SaysWhichCpuTheNewHolderIsOn: a thread waits on the releaser's CPU, or on
//   another, and the Mutex names that CPU once it is handed over.
//
//   MutexHandoff.TheReleaserDoesNotSpinInTheNewHoldersWay: two threads of one CPU, and the one that
//   let go asks again before the other has let go. The other cannot run while it spins, so it must
//   not.
//
// Why an in-kernel test: a hand-off is a wake, and where a thread is woken is the scheduler's.
#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <atomic>

#include "mutex_test_access.hpp"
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
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto JOIN_WITHIN = Seconds(20);

    /// The Mutex, handed by the releaser to the waiter |TRIALS| times over. Freed once both threads
    /// are joined.
    struct Case {
        sync::Mutex mutex;
        /// The releaser holds the Mutex, so the waiter may ask for it.
        std::atomic<bool> held{false};
        /// The waiter may let go of what it was handed.
        std::atomic<bool> may_let_go{false};

        /// Each written by one thread and read once it is joined, or while the Mutex orders the two.
        CpuNum said = INVALID_CPU_NUM;
        SteadyClock::TimePoint waiter_ran;
        usize in_the_way = 0;
        usize trials = 0;
        Duration longest{0};
    };

    auto nap() -> void {
        auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
    }

    auto wait_for(std::atomic<bool> const &flag) -> void {
        while (!flag.load(std::memory_order_acquire)) {
            nap();
        }
    }

    auto wait_until_somebody_waits(sync::Mutex &mutex) -> void {
        auto &queue = MutexTestAccess::queue(mutex);
        while (true) {
            {
                Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{queue.get_lock()};
                if (queue.size() != 0) {
                    return;
                }
            }
            nap();
        }
    }

    auto waiter_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        wait_for(c.held);
        c.mutex.acquire();
        wait_for(c.may_let_go);
        c.mutex.release();
        return 0;
    }

    auto releaser_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        c.mutex.acquire();
        c.held.store(true, std::memory_order_release);
        wait_until_somebody_waits(c.mutex);
        c.mutex.release();
        c.said = MutexTestAccess::holder_cpu(c.mutex);
        c.may_let_go.store(true, std::memory_order_release);
        return 0;
    }

    /// Takes the Mutex as often as it is handed over, and gives up the CPU once while it holds it:
    /// a scheduler that runs a woken thread at once would otherwise have it done before the releaser
    /// asks again.
    auto asking_waiter_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        for (usize trial = 0; trial < TRIALS; ++trial) {
            while (!c.held.exchange(false, std::memory_order_acq_rel)) {
                nap();
            }
            c.mutex.acquire();
            Thread::Current::yield();
            c.waiter_ran = SteadyClock::now();
            c.mutex.release();
        }
        return 0;
    }

    /// Lets go of the Mutex and asks for it again, and notes how long after that the waiter ran.
    auto asking_releaser_routine(void *const arg) -> i32 {
        auto &c = *static_cast<Case *>(arg);
        c.mutex.acquire();
        for (usize trial = 0; trial < TRIALS; ++trial) {
            c.held.store(true, std::memory_order_release);
            wait_until_somebody_waits(c.mutex);
            c.mutex.release();
            auto const asked = SteadyClock::now();
            c.mutex.acquire();
            // The waiter was done first: nobody was there to be in its way.
            if (c.waiter_ran < asked) {
                continue;
            }
            auto const after = c.waiter_ran - asked;
            c.trials += 1;
            c.in_the_way += after >= sync::Mutex::SPIN_MAX_DURATION ? 1 : 0;
            c.longest = std::max(c.longest, Duration(after));
        }
        c.mutex.release();
        return 0;
    }

    auto start(Case &c, Thread::StartRoutine const entry, CpuNum const cpu) -> Thread * {
        auto *const thread = Thread::spawn("mutex-handoff", entry, &c, task::DEFAULT_PRIORITY);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(cpu));
            auto _ = thread->resume();
        }
        return thread;
    }

    /// Runs the two threads to their end. False if one could not be started or did not end: it may
    /// still read |c|, which is then leaked.
    auto run(Case &c, Thread::StartRoutine const releaser, Thread::StartRoutine const waiter,
             CpuNum const waiters_cpu) -> bool {
        Thread *const threads[] = {start(c, waiter, waiters_cpu),
                                   start(c, releaser, RELEASERS_CPU)};
        for (auto *const thread: threads) {
            if (thread == nullptr ||
                thread->join(nullptr, time::Deadline::at(SteadyClock::now() + JOIN_WITHIN)) !=
                    Status::Ok) {
                return false;
            }
        }
        return true;
    }

    KTEST(MutexHandoff, SaysWhichCpuTheNewHolderIsOn) {
        if (!Cpu::is_online(RELEASERS_CPU) || !Cpu::is_online(OTHER_CPU)) {
            KTEST_SKIP("needs a third CPU");
        }

        for (auto const waiters_cpu: {RELEASERS_CPU, OTHER_CPU}) {
            auto *const c = new (mm::ALLOC_KERNEL) Case{};
            ASSERT_NONNULL(c, "allocate the case");
            ASSERT_TRUE(run(*c, releaser_routine, waiter_routine, waiters_cpu),
                        "both threads end; leaking the case");
            auto const said = c->said;
            delete c;
            EXPECT_EQ(said, waiters_cpu, "the Mutex names the CPU of the thread it was handed to");
        }
    }

    KTEST(MutexHandoff, TheReleaserDoesNotSpinInTheNewHoldersWay) {
        if (!Cpu::is_online(RELEASERS_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }

        auto *const c = new (mm::ALLOC_KERNEL) Case{};
        ASSERT_NONNULL(c, "allocate the case");
        ASSERT_TRUE(run(*c, asking_releaser_routine, asking_waiter_routine, RELEASERS_CPU),
                    "both threads end; leaking the case");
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
