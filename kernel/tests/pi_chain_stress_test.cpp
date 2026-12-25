/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Chains of chain locks under random load, for the interleavings nobody wrote a
// test for.
//
// Workers take several Mutexes at once, in one order, so that they block on one
// another and priority-inheritance chains form and dissolve. Timed waiters park
// on a queue of their own that names a worker as its owner, and leave at a
// deadline; a disturber replaces those owners, suspends and resumes the timed
// waiters and overrides base priorities. Every one of these walks the chain
// from its own end.
//
// The verdict: nobody stops making progress, two threads are never inside one
// Mutex, and when all of it has stopped no queue has an owner or a weight and
// no thread inherits any. The debug image also checks every weight a walk
// writes against the sum it is made of.
//
// It is a search: a run that passes shows that the interleavings it happened to
// meet were right, not that all of them are. The log says how often the walks
// gave way, which is how much contention a run really had.
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "mutex_test_access.hpp"
#include "owned_wait_queue_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::OwnedWaitQueueTestAccess;
    using task::Thread;

    constexpr usize NUM_MUTEXES = 4;
    constexpr usize NUM_WORKERS = 8;
    constexpr usize NUM_TIMED = 3;
    constexpr usize NUM_THREADS = NUM_WORKERS + NUM_TIMED + 1;

    constexpr auto RUN_FOR = Seconds(3);
    /// A thread that does nothing for this long is taken to be stuck.
    constexpr auto STUCK_AFTER = Seconds(10);
    constexpr auto POLL_INTERVAL = Milliseconds(10);

    /// How far above and below the default a disturbed thread's priority goes.
    constexpr usize PRIORITY_SPREAD = 8;

    /// xorshift64. Each thread has its own, seeded from its index, so a run
    /// draws the same choices as the last; how they interleave does not repeat.
    struct Random {
        u64 state;

        auto below(u64 const limit) -> u64 {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return state % limit;
        }

        auto priority() -> task::BaseProfile {
            auto const priority =
                task::DEFAULT_PRIORITY - PRIORITY_SPREAD + below(2 * PRIORITY_SPREAD + 1);
            return task::BaseProfile{static_cast<i32>(priority)};
        }
    };

    struct Stress;

    struct Member {
        Stress *stress = nullptr;
        usize index = 0;
        Thread *thread = nullptr;
        /// Rounds done, for the watchdog.
        std::atomic<u64> progress{0};
        std::atomic<bool> finished{false};
    };

    struct Stress {
        sync::Mutex mutex[NUM_MUTEXES];
        /// Guarded by the Mutex of the same index, and deliberately not atomic:
        /// two threads inside at once lose increments.
        u64 inside[NUM_MUTEXES] = {};
        std::atomic<u64> taken[NUM_MUTEXES] = {};

        /// Timed waiter i parks on queue[i] alone.
        task::OwnedWaitQueue queue[NUM_TIMED];

        Member member[NUM_THREADS];

        std::atomic<bool> stop{false};
        /// Set once the weights have been read: until then every thread stays.
        std::atomic<bool> release{false};
        std::atomic<usize> gone{0};

        std::atomic<u64> timeouts{0};
        std::atomic<u64> interrupted{0};
        std::atomic<u64> violations{0};
    };

    auto spin(u64 const times) -> void {
        for (u64 i = 0; i < times; ++i) {
            arch::spin_hint();
        }
    }

    /// The end of every thread of the test: says it is done, stays until the
    /// test has looked at it, and touches nothing of the test afterwards.
    auto finish(Member &member) -> void {
        auto &stress = *member.stress;
        member.finished.store(true, std::memory_order_release);
        while (!stress.release.load(std::memory_order_acquire)) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        stress.gone.fetch_add(1, std::memory_order_release);
    }

    /// Takes a few Mutexes, lowest index first, which is what keeps the workers
    /// themselves from deadlocking, holds them a while and lets them go.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto work(Member &member, Random &random) -> void {
        auto &stress = *member.stress;
        auto const set = 1 + random.below((1u << NUM_MUTEXES) - 1);
        u64 before[NUM_MUTEXES] = {};

        for (usize i = 0; i < NUM_MUTEXES; ++i) {
            if (!(set & (1u << i))) {
                continue;
            }
            // Without spinning, every contended acquire parks, and a chain forms.
            if (random.below(2) == 0) {
                stress.mutex[i].acquire(Duration{});
            } else {
                stress.mutex[i].acquire();
            }
            if (stress.mutex[i].holder() != Thread::Current::get()) {
                stress.violations.fetch_add(1, std::memory_order_relaxed);
            }
            before[i] = stress.inside[i];
            // Holding what it has while others run is what makes a chain long.
            if (random.below(8) == 0) {
                Thread::Current::yield();
            }
        }

        spin(random.below(256));

        for (usize i = NUM_MUTEXES; i-- > 0;) {
            if (!(set & (1u << i))) {
                continue;
            }
            stress.inside[i] = before[i] + 1;
            stress.taken[i].fetch_add(1, std::memory_order_relaxed);
            stress.mutex[i].release();
        }
    }

    /// Parks on its own queue behind a worker, until the deadline or a suspend
    /// takes it off.
    auto wait_with_a_deadline(Member &member, Random &random) -> void {
        auto &stress = *member.stress;
        auto &queue = stress.queue[member.index - NUM_WORKERS];
        auto *const owner = stress.member[random.below(NUM_WORKERS)].thread;
        auto const deadline =
            time::Deadline::at(time::SteadyClock::now() + Microseconds(20 + random.below(2000)));

        auto const status = queue.park_and_assign_owner(Thread::Current::get(), owner, deadline,
                                                        task::Interruptible::Yes);
        if (status == Status::TimeOut) {
            stress.timeouts.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (status != Status::InternalIrqRetry) {
            stress.violations.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Every park answers this until the disturber resumes us, so let it run.
        stress.interrupted.fetch_add(1, std::memory_order_relaxed);
        Thread::Current::yield();
    }

    auto disturb(Member &member, Random &random) -> void {
        auto &stress = *member.stress;
        auto &worker = stress.member[random.below(NUM_WORKERS)];
        auto const i = random.below(NUM_TIMED);
        auto &timed = stress.member[NUM_WORKERS + i];

        switch (random.below(4)) {
            case 0:
                worker.thread->override_base_profile(random.priority());
                break;
            case 1:
                timed.thread->override_base_profile(random.priority());
                break;
            case 2: {
                auto _ = timed.thread->suspend();
                spin(random.below(256));
                auto _ = timed.thread->resume();
                break;
            }
            default: {
                auto _ =
                    stress.queue[i].assign_owner(random.below(4) == 0 ? nullptr : worker.thread);
                break;
            }
        }
        Thread::Current::yield();
    }

    auto routine(void *arg) -> i32 {
        auto &member = *static_cast<Member *>(arg);
        auto &stress = *member.stress;
        // Odd, so never the zero xorshift cannot leave.
        Random random{(member.index * 2 + 1) * 0x9e3779b97f4a7c15ull};

        while (!stress.stop.load(std::memory_order_acquire)) {
            if (member.index < NUM_WORKERS) {
                work(member, random);
            } else if (member.index < NUM_WORKERS + NUM_TIMED) {
                wait_with_a_deadline(member, random);
            } else {
                disturb(member, random);
            }
            member.progress.fetch_add(1, std::memory_order_relaxed);
        }

        finish(member);
        return 0;
    }

    /// Logs who has not moved, for a run that is about to be given up.
    auto report(Stress &stress) -> void {
        for (auto &member: stress.member) {
            log::error("pistress: thread {} did {} rounds, finished {}", member.index,
                       member.progress.load(std::memory_order_relaxed),
                       member.finished.load(std::memory_order_relaxed));
        }
        for (usize i = 0; i < NUM_MUTEXES; ++i) {
            log::error("pistress: mutex {} holder {}", i,
                       static_cast<void *>(stress.mutex[i].holder()));
        }
    }

    /// Lets the threads run until |RUN_FOR| is over and every one has stopped.
    /// False as soon as one of them has not moved for |STUCK_AFTER|.
    auto run(Stress &stress) -> bool {
        auto const started = time::SteadyClock::now();
        u64 seen[NUM_THREADS] = {};
        time::SteadyClock::TimePoint moved[NUM_THREADS];
        for (auto &at: moved) {
            at = started;
        }

        while (true) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            auto const now = time::SteadyClock::now();
            if (now >= started + RUN_FOR) {
                stress.stop.store(true, std::memory_order_release);
            }

            usize finished = 0;
            for (usize i = 0; i < NUM_THREADS; ++i) {
                auto &member = stress.member[i];
                if (member.finished.load(std::memory_order_acquire)) {
                    ++finished;
                    continue;
                }
                auto const progress = member.progress.load(std::memory_order_relaxed);
                if (progress != seen[i]) {
                    seen[i] = progress;
                    moved[i] = now;
                } else if (now >= moved[i] + STUCK_AFTER) {
                    return false;
                }
            }
            if (finished == NUM_THREADS) {
                return true;
            }
        }
    }

    KTEST(PiStress, ChainsSettleUnderTimeoutsSuspendsAndNewPriorities) {
        // Heap: a thread that is stuck still points at it after the test.
        auto *const stress = new (mm::ALLOC_KERNEL) Stress{};
        ASSERT_NONNULL(stress, "allocate the stress state");

        auto const give_ways_before = sync::MutexTestAccess::give_ways();
        auto const park_give_ways_before = OwnedWaitQueueTestAccess::park_give_ways();
        auto const ended_before = OwnedWaitQueueTestAccess::walks_ended_by_a_wake();

        auto const num_cpus = Cpu::num_online_cpus();
        for (usize i = 0; i < NUM_THREADS; ++i) {
            auto &member = stress->member[i];
            member.stress = stress;
            member.index = i;
            member.thread = Thread::spawn("pi-stress", routine, &member, task::DEFAULT_PRIORITY);
            // The ones already made are never resumed, so nothing runs.
            ASSERT_NONNULL(member.thread, "spawn thread {}", i);
            member.thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i % num_cpus)));
        }
        // All made first: each thread names others from its first round.
        for (auto &member: stress->member) {
            auto _ = member.thread->detach();
            auto _ = member.thread->resume();
        }

        if (!run(*stress)) {
            report(*stress);
            FAIL("every thread keeps moving; leaking the state");
        }

        for (usize i = 0; i < NUM_TIMED; ++i) {
            EXPECT_EQ(stress->queue[i].assign_owner(nullptr), Status::Ok,
                      "the owner of queue {} is taken away", i);
            EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(stress->queue[i]) == task::Weight{},
                        "queue {} weighs nothing", i);
        }
        for (usize i = 0; i < NUM_MUTEXES; ++i) {
            auto &queue = sync::MutexTestAccess::queue(stress->mutex[i]);
            EXPECT_FALSE(stress->mutex[i].is_locked(), "mutex {} is free", i);
            EXPECT_TRUE(OwnedWaitQueueTestAccess::owner(queue) == nullptr,
                        "the queue of mutex {} has no owner", i);
            EXPECT_TRUE(OwnedWaitQueueTestAccess::ipv(queue) == task::Weight{},
                        "the queue of mutex {} weighs nothing", i);
            EXPECT_EQ(stress->inside[i], stress->taken[i].load(std::memory_order_relaxed),
                      "no two threads were inside mutex {} at once", i);
        }
        for (auto &member: stress->member) {
            auto const &profile = OwnedWaitQueueTestAccess::profile_of(*member.thread);
            EXPECT_TRUE(profile.inherited.inherited_weight == task::Weight{},
                        "thread {} inherits nothing", member.index);
        }
        EXPECT_EQ(stress->violations.load(std::memory_order_relaxed), 0u,
                  "holder() names the thread that just acquired, and a park ends in a timeout or a "
                  "suspend");

        u64 rounds = 0;
        for (usize i = 0; i < NUM_WORKERS; ++i) {
            rounds += stress->member[i].progress.load(std::memory_order_relaxed);
        }
        log::info("pistress: {} worker rounds, {} timeouts, {} parks cut short, {} disturbances",
                  rounds, stress->timeouts.load(std::memory_order_relaxed),
                  stress->interrupted.load(std::memory_order_relaxed),
                  stress->member[NUM_THREADS - 1].progress.load(std::memory_order_relaxed));
        log::info("pistress: gave way: {} mutex, {} park or owner change; {} walks met a wake",
                  sync::MutexTestAccess::give_ways() - give_ways_before,
                  OwnedWaitQueueTestAccess::park_give_ways() - park_give_ways_before,
                  OwnedWaitQueueTestAccess::walks_ended_by_a_wake() - ended_before);

        stress->release.store(true, std::memory_order_release);
        while (stress->gone.load(std::memory_order_acquire) < NUM_THREADS) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        delete stress;
    }
} // namespace
} // namespace ours
