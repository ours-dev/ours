/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// WaitQueue.WakesByTimeoutAndSuspend: wake a parked thread the two ways that
// pick one particular thread out of a wait queue, rather than whoever is at
// its head, and check that the waiter comes back, with the status that says
// why:
//
//   - its own timeout: a wait with a deadline that nothing signals, which
//     WaitQueueBase::handle_timeout() ends from the timer interrupt, and which
//     answers TimeOut;
//   - a suspend from another thread while it waits interruptibly, which
//     Thread::suspend_or_kill() ends through its Parked branch, and which
//     answers InternalIrqRetry -- not Ok, which would tell the waiter it got
//     what it waited for.
//
// Both reach WaitQueueBase::try_unpark_thread() holding the woken thread's PI lock,
// and until 2026-10-03 that function took the same lock again: dbg_1 would
// stop on SpinLock::acquire()'s !is_held() assertion, and a build without
// assertions would spin for good with interrupts off. Nothing in a normal
// boot parks with a deadline or suspends a parked thread -- object_wait_one
// refuses finite deadlines and no system call suspends -- which is how it
// stayed unseen. This makes both happen.
//
// Why an in-kernel test: a wait queue's slow path is the scheduler, so a host
// test can neither park a thread nor end its park from a timer interrupt, and
// the suspend path needs another thread to run while this one is parked.
//
// WaitQueue.A*GivesWayToAnOlderWalk: the same two wakes, met by a walk along
// the priority inheritance chain that is older than they are. The walk holds
// the waiter's queue and reaches for the waiter's PI lock, the other way
// round from the wake, which holds the PI lock and reaches for the queue. A
// wake that waited for the queue would be waiting for the walk while the walk
// waited for it, on two CPUs, with nothing in the kernel to end it but the
// lockup detector. The wake must instead let go of the PI lock, and finish
// once the walk has done.
//
// WaitQueue.*HoldsNothing* and AWakeThatBeatsTheSwitch: the park that lets go of
// every lock before it enters the scheduler. A wake may then take the waiter's PI
// lock while the waiter is still on its CPU, and has to wait for the CPU to be
// off its stack before it writes anything.
#include <ours/cpu.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "owned_wait_queue_test_access.hpp"
#include "wait_queue_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    /// How long a wake may take before the test calls it lost. Generous for
    /// the reason mutex.stress's STUCK_AFTER is: under QEMU's TCG every park
    /// and wake is a pair of context switches on emulated CPUs.
    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto TIMEOUT = Milliseconds(5);

    /// Polls |condition| until it holds or LOST_AFTER has passed.
    template <typename Condition>
    auto poll_until(Condition const &condition) -> bool {
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!condition()) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// A wait nobody ends but its own deadline.
    auto check_timeout() -> void {
        sync::Event event;
        auto const started = time::SteadyClock::now();
        auto const status = event.wait(time::Deadline::at(started + TIMEOUT));
        auto const elapsed = time::SteadyClock::now() - started;

        log::info("WaitQueue:   timed wait answered {} after {} us", to_string(status),
                  duration_cast<Microseconds>(elapsed).count());
        EXPECT_EQ(status, Status::TimeOut, "a wait that nothing signals times out");
        EXPECT_TRUE(elapsed >= TIMEOUT, "and not before its deadline");
    }

    /// What a park's check saw when it ran.
    struct CheckSeen {
        task::WaitQueue &queue;
        task::Thread &current;
        usize runs = 0;
        bool under_both_locks = false;
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto look(CheckSeen &seen) -> void {
        ++seen.runs;
        seen.under_both_locks =
            seen.queue.get_lock().lock().is_held() && seen.current.get_pi_lock().lock().is_held();
    }

    KTEST(WaitQueue, AParkWhoseCheckAnswersDoesNotPark) {
        task::WaitQueue queue;
        auto *const current = task::Thread::Current::get();
        CheckSeen seen{queue, *current};
        auto const status =
            queue.park_thread(current, time::Deadline::infinite(), task::ThreadSignals::None,
                              task::Interruptible::No, [&seen]() -> ustl::Option<Status> {
                                  look(seen);
                                  return ustl::some(Status::ShouldWait);
                              });

        EXPECT_EQ(status, Status::ShouldWait, "the wait ends with what the check answered");
        EXPECT_EQ(seen.runs, 1u);
        EXPECT_TRUE(seen.under_both_locks, "the check runs under both locks");
        EXPECT_TRUE(current->waiter_state().wait_queue() == nullptr, "nothing was queued");
    }

    KTEST(WaitQueue, AParkWhoseCheckAnswersNothingParks) {
        task::WaitQueue queue;
        auto *const current = task::Thread::Current::get();
        CheckSeen seen{queue, *current};
        auto const deadline = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        auto const status =
            queue.park_thread(current, deadline, task::ThreadSignals::None, task::Interruptible::No,
                              [&seen]() -> ustl::Option<Status> {
                                  look(seen);
                                  return ustl::none();
                              });

        EXPECT_EQ(status, Status::TimeOut, "the wait ends at its deadline");
        EXPECT_EQ(seen.runs, 1u);
        EXPECT_TRUE(current->waiter_state().wait_queue() == nullptr, "the back-pointer is clear");
    }

    KTEST(WaitQueue, OwnedWaitTimesOut) {
        task::OwnedWaitQueue queue;
        auto *const current = task::Thread::Current::get();
        auto const deadline = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        auto const status = task::OwnedWaitQueueTestAccess::park_without_edge(
            queue, current, deadline, task::Interruptible::No);

        EXPECT_EQ(status, Status::TimeOut, "the owned wait ends at its deadline");
        EXPECT_TRUE(current->waiter_state().wait_queue() == nullptr, "the back-pointer is clear");
        Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{queue.get_lock()};
        EXPECT_TRUE(queue.is_empty(), "the timer removed the waiter from the owned queue");
    }

    /// Shared between the test and the waiter it suspends. On the heap: a
    /// waiter that is never woken still points at it after the test has given
    /// up, so on that path it is leaked rather than popped.
    struct SuspendCase {
        /// Never signalled while the test passes: the suspend is what ends
        /// the waiter's wait on it.
        sync::Event wait_here;
        /// Ends the waiter's second wait, once the test has resumed it.
        sync::Event release;
        /// Written by the waiter before |woken|, read after it.
        Status woken_status = Status::Ok;
        std::atomic<bool> woken{false};
        std::atomic<bool> done{false};
    };

    auto suspended_waiter(void *arg) -> i32 {
        auto &c = *static_cast<SuspendCase *>(arg);

        c.woken_status = c.wait_here.wait(time::Deadline::infinite());
        c.woken.store(true, std::memory_order_release);

        // Not interruptible: the Suspend signal is still pending -- a kernel
        // thread never reaches process_pending_signals() to act on it -- and
        // an interruptible wait would return at once on it.
        auto _ = c.release.wait();

        // Last touch of |c|: once the test sees this, it frees it.
        c.done.store(true, std::memory_order_release);
        return 0;
    }

    /// Whether |thread| is parked, interruptibly, in a wait queue. Read
    /// under its PI lock, which is what suspend_or_kill() decides by.
    auto is_parked_interruptibly(task::Thread *const thread) -> bool {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{thread->get_pi_lock()};
        auto &waiter = thread->waiter_state();
        return thread->is_state_parked() && waiter.wait_queue() != nullptr &&
               waiter.is_interruptible();
    }

    KTEST(WaitQueue, WakesByTimeoutAndSuspend) {
        check_timeout();

        auto *const c = new (mm::ALLOC_KERNEL) SuspendCase{};
        ASSERT_NONNULL(c, "allocate the suspend case");

        auto *const waiter =
            task::Thread::spawn("waitqueue-test", suspended_waiter, c, task::DEFAULT_PRIORITY);
        if (waiter == nullptr) {
            delete c;
            FAIL("spawn the waiter");
        }
        auto _ = waiter->detach();
        auto _ = waiter->resume();

        // |waiter| is alive from here until it sets |done|: it parks on
        // |wait_here| and then on |release|, and nothing else ends it.
        if (!poll_until([waiter] { return is_parked_interruptibly(waiter); })) {
            // It never parked, so it may yet: signal both, and leak |c|.
            c->wait_here.signal();
            c->release.signal();
            FAIL("the waiter parks interruptibly; leaking its state");
        }

        auto _ = waiter->suspend();
        auto const woken = poll_until([c] { return c->woken.load(std::memory_order_acquire); });
        EXPECT_TRUE(woken, "suspending a parked interruptible waiter wakes it");
        if (!woken) {
            // Release it the ordinary way, so it is not left parked for good.
            c->wait_here.signal();
            if (!poll_until([c] { return c->woken.load(std::memory_order_acquire); })) {
                log::error("WaitQueue:   the waiter is lost; leaking its state");
                return;
            }
        }
        log::info("WaitQueue:   the suspended wait answered {}", to_string(c->woken_status));
        EXPECT_EQ(c->woken_status, Status::InternalIrqRetry,
                  "the suspended wait answers InternalIrqRetry, not Ok");

        // The other half of the protocol: drop the Suspend signal, then let
        // the waiter finish.
        auto _ = waiter->resume();
        c->release.signal();
        if (!poll_until([c] { return c->done.load(std::memory_order_acquire); })) {
            log::error("WaitQueue:   the waiter did not finish; leaking its state");
            FAIL("the waiter finishes once released");
        }
        delete c;
    }

    using Result = sync::ChainSpinLock::Result;

    /// How long the walk waits for the wake to meet the lock it holds. The
    /// wake needs a timer or a thread to be scheduled, which under QEMU's TCG
    /// takes a while.
    constexpr auto WALK_WAITS_FOR_THE_WAKE = Seconds(4);
    /// How long the waiter of the timed case waits: long enough for the walk
    /// to take the queue before the timer fires, which it is spawned to do.
    constexpr auto TIMED_WAIT = Milliseconds(400);

    /// One waiter parked on a queue, one older walk holding that queue, and
    /// one wake aimed at the waiter. On the heap, as SuspendCase is: a thread
    /// that never comes back still points here.
    struct GiveWayCase {
        task::OwnedWaitQueue queue;
        /// The waiter's wait ends at its deadline, which nothing else ends
        /// (timed), or is interruptible and for ever, and the test suspends it.
        bool timed = false;

        task::Thread *waiter = nullptr;
        Status woken_status = Status::Ok;
        std::atomic<bool> woken{false};
        std::atomic<bool> may_exit{false};
        std::atomic<bool> done{false};

        /// The walk has taken, or tried to take, the queue: the wake that is
        /// not the timer's may begin.
        std::atomic<bool> walk_began{false};
        std::atomic<bool> walk_done{false};
        u64 give_ways_before = 0;
        Result queue_result = Result::Cycle;
        Result thread_result = Result::Cycle;
        bool walk_saw_wake_give_way = false;
        bool thread_lock_is_the_walks = false;

        std::atomic<bool> suspend_done{false};
    };

    auto give_way_waiter(void *arg) -> i32 {
        auto &c = *static_cast<GiveWayCase *>(arg);

        auto deadline = time::Deadline::infinite();
        auto interruptible = task::Interruptible::Yes;
        if (c.timed) {
            deadline = time::Deadline::at(time::SteadyClock::now() + TIMED_WAIT);
            interruptible = task::Interruptible::No;
        }
        c.woken_status = task::OwnedWaitQueueTestAccess::park_without_edge(
            c.queue, task::Thread::Current::get(), deadline, interruptible);
        c.woken.store(true, std::memory_order_release);

        // Not interruptible, as in suspended_waiter(): the Suspend signal is
        // still pending until the test resumes the thread.
        while (!c.may_exit.load(std::memory_order_acquire)) {
            auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        c.done.store(true, std::memory_order_release);
        return 0;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto release_lock(sync::ChainSpinLock &lock) -> void {
        lock.release();
    }

    /// The older walk of a chain that goes through the waiter: its queue
    /// first, then the waiter's own PI lock, both in a transaction begun before
    /// the wake's own. It waits, with both CPUs' interrupts as they are, for
    /// the wake to find the queue held, so that "the wake gave way" is what
    /// let it have the thread's lock and not luck.
    auto older_walk(void *arg) -> i32 {
        auto &c = *static_cast<GiveWayCase *>(arg);

        {
            arch::AutoInterruptDisabler const no_interrupts;
            kconcurrent::ChainLockTransaction transaction;
            auto &queue_lock = c.queue.get_lock().lock();
            auto &thread_lock = c.waiter->get_pi_lock().lock();

            c.queue_result = queue_lock.acquire_in_chain();
            c.walk_began.store(true, std::memory_order_release);

            if (c.queue_result == Result::Ok) {
                auto const give_up = time::SteadyClock::now() + WALK_WAITS_FOR_THE_WAKE;
                while (task::WaitQueueBase::unpark_give_ways() == c.give_ways_before &&
                       time::SteadyClock::now() < give_up) {
                    arch::spin_hint();
                }
                c.walk_saw_wake_give_way =
                    task::WaitQueueBase::unpark_give_ways() != c.give_ways_before;

                // The wake holds this lock and has asked for the queue, or
                // is about to hold it. It is younger, so it must give way.
                c.thread_result = thread_lock.acquire_in_chain();
                if (c.thread_result == Result::Ok) {
                    c.thread_lock_is_the_walks = thread_lock.is_held_by_transaction();
                    release_lock(thread_lock);
                }
                release_lock(queue_lock);
            }
        }

        c.walk_done.store(true, std::memory_order_release);
        return 0;
    }

    /// The suspend, on a CPU of its own, begun once the walk has the queue.
    auto suspender(void *arg) -> i32 {
        auto &c = *static_cast<GiveWayCase *>(arg);
        while (!c.walk_began.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        auto _ = c.waiter->suspend();
        c.suspend_done.store(true, std::memory_order_release);
        return 0;
    }

    /// Whether |thread| is parked in a queue, however it waits.
    auto is_parked_in_a_queue(task::Thread *const thread) -> bool {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{thread->get_pi_lock()};
        return thread->is_state_parked() && thread->waiter_state().wait_queue() != nullptr;
    }

    auto spawn_on(char const *name, task::Thread::StartRoutine routine, void *arg, CpuNum cpu)
        -> task::Thread * {
        auto *const thread = task::Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            return nullptr;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        auto _ = thread->detach();
        return thread;
    }

    /// What the test has to say about one run, copied out of the case before
    /// it is freed.
    struct GiveWayOutcome {
        bool finished = false;
        Result queue_result = Result::Cycle;
        Result thread_result = Result::Cycle;
        bool walk_saw_wake_give_way = false;
        bool thread_lock_is_the_walks = false;
        Status woken_status = Status::Ok;
        u64 give_ways = 0;
    };

    /// Parks a waiter on CPU 1, takes its queue with a walk on CPU 0, and
    /// aims one wake at the waiter: its own timeout when |timed|, a suspend
    /// from a third thread otherwise.
    auto run_give_way_case(bool const timed) -> GiveWayOutcome {
        GiveWayOutcome outcome;
        constexpr auto WALK_CPU = static_cast<CpuNum>(0);
        constexpr auto WAKE_CPU = static_cast<CpuNum>(1);

        auto *const c = new (mm::ALLOC_KERNEL) GiveWayCase{};
        if (c == nullptr) {
            return outcome;
        }
        c->timed = timed;

        c->waiter = spawn_on("give-way-waiter", give_way_waiter, c, WAKE_CPU);
        if (c->waiter == nullptr) {
            delete c;
            return outcome;
        }
        auto _ = c->waiter->resume();
        if (!poll_until([c] { return is_parked_in_a_queue(c->waiter); })) {
            log::error("WaitQueue:   the waiter never parked; leaking its state");
            return outcome;
        }

        c->give_ways_before = task::WaitQueueBase::unpark_give_ways();

        // Start the suspender before the walk: suspender spins on walk_began,
        // whereas older_walk runs on WALK_CPU (CPU 0) with interrupts disabled
        // and would starve this test thread on CPU 0 if resumed first.
        if (!timed) {
            auto *const site = spawn_on("give-way-suspend", suspender, c, WAKE_CPU);
            if (site == nullptr) {
                log::error("WaitQueue:   no thread for the suspend; leaking the state");
                return outcome;
            }
            auto _ = site->resume();
        }

        // The walk takes the queue before the wake can, drawing an older token.
        auto *const walk = spawn_on("give-way-walk", older_walk, c, WALK_CPU);
        if (walk == nullptr) {
            log::error("WaitQueue:   no thread for the walk; leaking the waiter's state");
            return outcome;
        }
        auto _ = walk->resume();

        auto const finished = poll_until([c, timed] {
            return c->walk_done.load(std::memory_order_acquire) &&
                   c->woken.load(std::memory_order_acquire) &&
                   (timed || c->suspend_done.load(std::memory_order_acquire));
        });
        if (!finished) {
            log::error("WaitQueue:   the walk and the wake did not both finish; leaking the state");
            return outcome;
        }

        outcome.queue_result = c->queue_result;
        outcome.thread_result = c->thread_result;
        outcome.walk_saw_wake_give_way = c->walk_saw_wake_give_way;
        outcome.thread_lock_is_the_walks = c->thread_lock_is_the_walks;
        outcome.woken_status = c->woken_status;
        outcome.give_ways = task::WaitQueueBase::unpark_give_ways() - c->give_ways_before;

        if (!timed) {
            auto _ = c->waiter->resume();
        }
        c->may_exit.store(true, std::memory_order_release);
        if (!poll_until([c] { return c->done.load(std::memory_order_acquire); })) {
            log::error("WaitQueue:   the waiter did not finish; leaking its state");
            return outcome;
        }
        outcome.finished = true;
        delete c;
        return outcome;
    }

    auto check_give_way(GiveWayOutcome const &outcome) -> void {
        ASSERT_TRUE(outcome.finished, "the walk, the wake and the waiter all finish");
        EXPECT_TRUE(outcome.queue_result == Result::Ok, "the walk takes the queue");
        EXPECT_TRUE(outcome.walk_saw_wake_give_way, "the wake finds the queue held and gives way");
        EXPECT_TRUE(outcome.thread_result == Result::Ok,
                    "the older walk takes the waiter's PI lock the wake let go of");
        EXPECT_TRUE(outcome.thread_lock_is_the_walks, "and holds it under its own token");
        EXPECT_TRUE(outcome.give_ways >= 1, "the give-way is counted");
        log::info("WaitQueue:   the wake gave way {} times", outcome.give_ways);
    }

    KTEST(WaitQueue, ATimeoutGivesWayToAnOlderWalk) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        auto const outcome = run_give_way_case(true);
        check_give_way(outcome);
        EXPECT_EQ(outcome.woken_status, Status::TimeOut,
                  "and the wait still ends in its timeout, after the walk");
    }

    KTEST(WaitQueue, ASuspendGivesWayToAnOlderWalk) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        auto const outcome = run_give_way_case(false);
        check_give_way(outcome);
        EXPECT_EQ(outcome.woken_status, Status::InternalIrqRetry,
                  "and the wait still ends in the suspend, after the walk");
    }

    using ParkAnswer = kconcurrent::ChainLockTransaction::Result<ustl::Option<Status>>;

    /// One attempt of a park that holds nothing while it waits: the current thread onto |queue|.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto queue_current(task::WaitQueue &queue) -> ParkAnswer {
        using Transaction = kconcurrent::ChainLockTransaction;
        auto *const current = task::Thread::Current::get();
        sync::ChainGuard const pi_guard{current->get_pi_lock().lock()};
        sync::ChainGuard queue_guard{queue.get_lock().lock(), sync::ChainGuard::DEFER};
        if (!queue_guard.acquire_or_backoff()) {
            return Transaction::Action::Backoff;
        }
        Transaction::finalize();
        auto const status = task::WaitQueueTestAccess::enqueue_locked(queue, current);
        if (status != Status::Ok) {
            return ustl::some(status);
        }
        return ustl::none();
    }

    /// Whether the caller has no PI lock of its own and no transaction, with interrupts on.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto holds_nothing() -> bool {
        task::AutoPreemptDisabler const no_preemption;
        return !task::Thread::Current::get()->get_pi_lock().lock().is_held() &&
               kconcurrent::ChainLockTransaction::active() == nullptr && !arch::irqs_disabled();
    }

    KTEST(WaitQueue, AParkThatHoldsNothingAndIsAnsweredDoesNotPark) {
        auto *const current = task::Thread::Current::get();
        auto const status = task::WaitQueueTestAccess::park(
            current, time::Deadline::infinite(),
            []() -> ParkAnswer { return ustl::some(Status::ShouldWait); });

        EXPECT_EQ(status, Status::ShouldWait, "the wait ends with what the attempt answered");
        EXPECT_TRUE(holds_nothing());
    }

    KTEST(WaitQueue, AParkThatHoldsNothingEndsAtItsDeadline) {
        task::WaitQueue queue;
        auto *const current = task::Thread::Current::get();
        auto const deadline = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        auto const status = task::WaitQueueTestAccess::park(
            current, deadline, [&queue] { return queue_current(queue); });

        EXPECT_EQ(status, Status::TimeOut, "the timer takes the waiter out");
        EXPECT_TRUE(holds_nothing(), "and it comes back holding nothing");
        EXPECT_TRUE(current->waiter_state().wait_queue() == nullptr, "the back-pointer is clear");
    }

    /// The longest a thread keeps its CPU, interrupts off, for a waker that does not come.
    constexpr auto HELD_AT_MOST = Seconds(1);
    /// Long enough for a waker that did not wait for the CPU to have written its thread's state.
    constexpr auto TIME_TO_WRITE = Milliseconds(1);

    /// On the heap: a thread that never comes back still points at it, so then it is leaked.
    struct EarlyWake {
        task::WaitQueue queue;
        std::atomic<bool> queued{false};
        std::atomic<bool> woken{false};
        std::atomic<bool> notified{false};
        /// Written by the parker before |woken|.
        bool waker_had_the_lock = false;
        bool stayed_parked = false;
        Status status = Status::ShouldWait;
    };

    /// Parks in the halves that park() is made of and keeps its CPU between them, so that the wake
    /// finds it asleep, holding nothing, and not yet switched out.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto early_parker(void *arg) -> i32 {
        auto &park = *static_cast<EarlyWake *>(arg);
        auto *const current = task::Thread::Current::get();
        {
            // As park() keeps them, from its attempt's unlock to the switch.
            arch::AutoInterruptDisabler const no_interrupts;
            task::AutoPreemptDisabler const no_preemption;

            auto _ = kconcurrent::ChainLockTransaction::until_done(
                ours::sync::NoIrqSave{}, [&park] { return queue_current(park.queue); });
            park.queued.store(true, std::memory_order_release);

            auto const &pi_lock = current->get_pi_lock().lock();
            auto const give_up = time::SteadyClock::now() + HELD_AT_MOST;
            while (!pi_lock.is_locked() && time::SteadyClock::now() < give_up) {
                arch::spin_hint();
            }
            park.waker_had_the_lock = pi_lock.is_locked();
            auto const written_by = time::SteadyClock::now() + TIME_TO_WRITE;
            while (time::SteadyClock::now() < written_by) {
                arch::spin_hint();
            }
            park.stayed_parked = current->is_state_parked();

            park.status =
                task::WaitQueueTestAccess::park_queued(current, time::Deadline::infinite());
        }
        park.woken.store(true, std::memory_order_release);
        return 0;
    }

    auto early_waker(void *arg) -> i32 {
        auto &park = *static_cast<EarlyWake *>(arg);
        while (!park.queued.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        park.queue.notify_one(Status::Ok);
        park.notified.store(true, std::memory_order_release);
        return 0;
    }

    KTEST(WaitQueue, AWakeThatBeatsTheSwitchWaitsForIt) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        auto *const park = new (mm::ALLOC_KERNEL) EarlyWake{};
        ASSERT_TRUE(park != nullptr);
        auto *const waker = spawn_on("early-waker", early_waker, park, static_cast<CpuNum>(0));
        auto *const parker = spawn_on("early-parker", early_parker, park, static_cast<CpuNum>(1));
        ASSERT_TRUE(waker != nullptr && parker != nullptr);
        auto _ = waker->resume();
        auto _ = parker->resume();

        ASSERT_TRUE(poll_until([park] {
                        return park->woken.load(std::memory_order_acquire) &&
                               park->notified.load(std::memory_order_acquire);
                    }),
                    "the wake is not lost");
        EXPECT_TRUE(park->waker_had_the_lock, "nothing keeps the sleeper's PI lock from its waker");
        EXPECT_TRUE(park->stayed_parked,
                    "which writes nothing while a CPU is on the thread's stack");
        EXPECT_EQ(park->status, Status::Ok, "and the park ends with that wake");
        delete park;
    }

} // namespace
} // namespace ours
