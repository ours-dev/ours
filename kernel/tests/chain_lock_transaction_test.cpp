/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The kernel's chain lock transaction: what a CPU looks like inside an attempt,
// between two of them and after the last, under each state saver.
//
// The back-off is made to happen by holding the second lock under a token drawn
// before the transaction's, and letting it go from between the two attempts.
// The library's own host test covers the protocol; this one covers what only
// the kernel has: the CPU's slot, its interrupt flag and its preemption state,
// and what a park leaves of them.
//
// A park ends its transaction before it leaves the CPU: the thread switched to
// finds none active, the parked one comes back holding nothing, and a walk
// takes its PI lock while it is away.
#include <ours/cpu.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "chain_spin_lock_test_access.hpp"
#include "scheduler_test_access.hpp"
#include "wait_queue_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/interrupt.hpp>
#include <arch/spin_hint.hpp>
#include <concurrent/chain_lock.hpp>
#include <heap/new.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using kconcurrent::ChainLockTransaction;

    struct CpuState {
        bool irqs_off{};
        bool preemption_off{};
        bool transaction_active{};
    };

    auto observe() -> CpuState {
        CpuState state;
        state.irqs_off = arch::irqs_disabled();
        state.preemption_off = !task::Thread::Current::preemption_state().is_preemption_enabled();

        // The slot is read on the CPU it is asked about.
        arch::AutoInterruptDisabler const stay;
        state.transaction_active = ChainLockTransaction::active() != nullptr;
        return state;
    }

    /// What happened between two attempts, and the lock to let go there.
    struct Between {
        u32 count{};
        CpuState state{};
        concurrent::ChainLock<ChainLockTransaction> *held{};
    };

    Between BETWEEN;

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto between_attempts() -> void {
        ++BETWEEN.count;
        BETWEEN.state = observe();
        concurrent::ChainLockTestAccess::drop(*BETWEEN.held);
    }

    /// |Option|'s state saver, watched from between its restore and its save.
    template <auto Option>
    struct Watched {
        static constexpr auto WATCHED = Option;
    };
} // namespace
} // namespace ours

template <auto Option>
    requires requires { Option.WATCHED; }
struct kconcurrent::ChainLockTransaction::StateSaver<Option>
    : kconcurrent::ChainLockTransaction::StateSaver<Option.WATCHED> {
    auto relax() -> void {
        this->restore();
        ours::between_attempts();
        this->save();
    }
};

namespace ours {
namespace {
    template <auto Option>
    TA_NO_THREAD_SAFETY_ANALYSIS auto back_off_once(bool const holds_preemption) -> void {
        concurrent::ChainLock<ChainLockTransaction> first;
        concurrent::ChainLock<ChainLockTransaction> second;

        // Drawn before the transaction begins, so older: it has to give way.
        auto const holder = concurrent::ChainLockTestAccess::draw();
        ASSERT_TRUE(concurrent::ChainLockTestAccess::hold(second, holder) ==
                        concurrent::ChainLock<ChainLockTransaction>::Result::Ok,
                    "a free lock is taken");
        BETWEEN = Between{.held = &second};

        auto const before = observe();
        CpuState inside[2];
        concurrent::ChainLockToken tokens[2];
        auto attempts = 0u;

        ChainLockTransaction::until_done(
            Watched<Option>{}, [&]() -> ChainLockTransaction::Result<> {
                inside[attempts] = observe();
                tokens[attempts] = ChainLockTransaction::active_ref().token();
                ++attempts;

                kconcurrent::ChainLockGuard<> const first_guard{first};
                kconcurrent::ChainLockGuard<> second_guard{second,
                                                           kconcurrent::ChainLockGuard<>::DEFER};
                if (!second_guard.acquire_or_backoff()) {
                    return ChainLockTransaction::Action::Backoff;
                }
                return ChainLockTransaction::Done{};
            });
        auto const after = observe();

        ASSERT_EQ(attempts, 2u, "the older holder sends the first attempt back");
        EXPECT_EQ(BETWEEN.count, 1u, "and the state is restored once between the two");
        EXPECT_TRUE(tokens[0] == tokens[1], "the second attempt has the first one's token");

        for (auto const &state: inside) {
            EXPECT_TRUE(state.irqs_off, "an attempt runs with interrupts off");
            EXPECT_EQ(state.preemption_off, holds_preemption || before.preemption_off,
                      "and preemption off where the saver holds it");
            EXPECT_TRUE(state.transaction_active, "under the CPU's active transaction");
        }

        EXPECT_EQ(BETWEEN.state.irqs_off, before.irqs_off, "between: the caller's interrupts");
        EXPECT_EQ(BETWEEN.state.preemption_off, before.preemption_off,
                  "between: the caller's preemption");
        EXPECT_FALSE(BETWEEN.state.transaction_active, "between: no transaction is active");

        EXPECT_EQ(after.irqs_off, before.irqs_off, "the caller's interrupts come back");
        EXPECT_EQ(after.preemption_off, before.preemption_off, "and its preemption");
        EXPECT_FALSE(after.transaction_active, "and no transaction is left");
        EXPECT_TRUE(first.is_unlocked(), "with both locks free");
        EXPECT_TRUE(second.is_unlocked(), "with both locks free");
    }

    KTEST(ChainLockTransaction, ABackoffRestoresInterrupts) {
        ASSERT_FALSE(arch::irqs_disabled(), "a test runs with interrupts on");
        back_off_once<IrqSave>(false);
    }

    KTEST(ChainLockTransaction, ABackoffRestoresInterruptsAndPreemption) {
        ASSERT_FALSE(arch::irqs_disabled(), "a test runs with interrupts on");
        back_off_once<IrqSaveAndPreemptDisable>(true);
    }

    KTEST(ChainLockTransaction, WithInterruptsAlreadyOffNothingIsSaved) {
        arch::AutoInterruptDisabler const off;
        back_off_once<sync::NoIrqSave>(false);
    }

    using sync::ChainGuard;
    using task::Scheduler;
    using task::Thread;
    using Result = sync::ChainSpinLock::Result;

    KTEST(ChainLockTransaction, AChainLockCountsItselfInTheTransaction) {
        sync::ChainSpinLock lock;
        u32 held = 0;
        u32 left = 1;
        ChainLockTransaction::until_done(
            IrqSave, [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> ChainLockTransaction::Result<> {
                auto &transaction = ChainLockTransaction::active_ref();
                if (lock.acquire_in_chain() == sync::ChainSpinLock::Result::Ok) {
                    held = transaction.num_locks_held();
                    lock.release();
                    left = transaction.num_locks_held();
                }
                return ChainLockTransaction::Done{};
            });
        EXPECT_EQ(held, 1u, "taken without a guard, and counted all the same");
        EXPECT_EQ(left, 0u, "as its release is");
    }

    KTEST(ChainLockTransaction, AGuardOnAChainLockIsATransaction) {
        auto *const curr = Thread::Current::get();
        auto &lock = curr->get_pi_lock();
        EXPECT_FALSE(observe().transaction_active, "none before it");
        {
            Guard<sync::ChainSpinLock, IrqSaveAndPreemptDisable> const guard{lock};
            auto *const transaction = ChainLockTransaction::active();
            ASSERT_NONNULL(transaction, "a guard alone is a transaction");
            auto const token = transaction->token();
            EXPECT_TRUE(sync::ChainSpinLockTestAccess::token_of(lock.lock()) == token,
                        "which holds the lock under its token");
            EXPECT_EQ(transaction->num_locks_held(), 1u, "counted in it");
            EXPECT_TRUE(transaction->is_finalized(), "as the whole of its set");
        }
        EXPECT_FALSE(observe().transaction_active, "and none after it");
    }

    constexpr auto STUCK_AFTER = Seconds(20);
    constexpr auto POLL_INTERVAL = Milliseconds(2);

    /// The CPU the parker parks on. The test's own threads that must run
    /// meanwhile are elsewhere or come after it.
    constexpr CpuNum PARK_CPU = 1;

    /// A thread that parks on a queue, and what it found afterwards.
    struct Park {
        task::WaitQueue queue;
        std::atomic<bool> go{false};
        std::atomic<bool> done{false};

        /// Written by the parker before |done|.
        bool came_back_holding_nothing = false;
        Status status = Status::ShouldWait;
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto parking_routine(void *arg) -> i32 {
        auto &park = *static_cast<Park *>(arg);
        while (!park.go.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        auto *const curr = Thread::Current::get();
        auto const enqueue =
            [&]()
                TA_NO_THREAD_SAFETY_ANALYSIS -> ChainLockTransaction::Result<ustl::Option<Status>> {
            ChainGuard const pi_guard{curr->get_pi_lock().lock()};
            ChainGuard queue_guard{park.queue.get_lock().lock(), ChainGuard::DEFER};
            if (!queue_guard.acquire_or_backoff()) {
                return ChainLockTransaction::Action::Backoff;
            }
            ChainLockTransaction::finalize();
            auto const status = task::WaitQueueTestAccess::enqueue_locked(park.queue, curr);
            if (status != Status::Ok) {
                return ustl::some(status);
            }
            return ustl::none();
        };
        park.status = task::WaitQueueTestAccess::park(curr, time::Deadline::infinite(), enqueue);
        {
            arch::AutoInterruptDisabler const no_interrupts;
            park.came_back_holding_nothing =
                ChainLockTransaction::active() == nullptr && !curr->get_pi_lock().lock().is_held();
        }

        park.done.store(true, std::memory_order_release);
        return 0;
    }

    /// Spawns a detached thread pinned to |cpu|; null if it cannot.
    auto spawn_on(CpuNum const cpu, char const *name, Thread::StartRoutine const routine, void *arg)
        -> Thread * {
        auto *const thread = Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            return nullptr;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        auto _ = thread->detach();
        auto _ = thread->resume();
        return thread;
    }

    template <typename Predicate>
    auto eventually(Predicate &&holds) -> bool {
        auto const started = time::SteadyClock::now();
        while (!holds()) {
            if (time::SteadyClock::now() >= started + STUCK_AFTER) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    auto has_a_waiter(task::WaitQueue &queue) -> bool {
        Guard<sync::ChainSpinLock, IrqSave> const guard{queue.get_lock()};
        return !queue.is_empty();
    }

    auto wake(Park &park) -> void {
        park.queue.notify_one(Status::Ok);
    }

    /// Looks at the slot of the CPU the parker left, then runs a transaction of
    /// its own there.
    struct Visitor {
        std::atomic<bool> done{false};
        bool found_the_slot_empty = false;
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto visiting_routine(void *arg) -> i32 {
        auto &visitor = *static_cast<Visitor *>(arg);
        {
            arch::AutoInterruptDisabler const no_interrupts;
            visitor.found_the_slot_empty = ChainLockTransaction::active() == nullptr;
        }
        // A second transaction on the CPU traps, so only where there is room.
        if (visitor.found_the_slot_empty) {
            auto const attempt =
                []() TA_NO_THREAD_SAFETY_ANALYSIS -> ChainLockTransaction::Result<> {
                ChainGuard const guard{Thread::Current::get()->get_pi_lock().lock()};
                return ChainLockTransaction::Done{};
            };
            ChainLockTransaction::until_done(IrqSaveAndPreemptDisable, attempt);
        }
        visitor.done.store(true, std::memory_order_release);
        return 0;
    }

    KTEST(ChainLockTransaction, AParkedThreadLeavesNoTransactionBehind) {
        if (!Cpu::is_online(PARK_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }
        auto *const park = new (mm::ALLOC_KERNEL) Park{};
        auto *const visitor = new (mm::ALLOC_KERNEL) Visitor{};
        ASSERT_NONNULL(park, "allocate the park");
        ASSERT_NONNULL(visitor, "allocate the visitor");

        park->go.store(true, std::memory_order_release);
        ASSERT_NONNULL(spawn_on(PARK_CPU, "clt-park", parking_routine, park), "spawn the parker");
        if (!eventually([&] { return has_a_waiter(park->queue); })) {
            FAIL("the parker parks; leaking the case");
        }
        ASSERT_NONNULL(spawn_on(PARK_CPU, "clt-visit", visiting_routine, visitor),
                       "spawn the visitor");
        if (!eventually([&] { return visitor->done.load(std::memory_order_acquire); })) {
            FAIL("the visitor ends; leaking the case");
        }
        EXPECT_TRUE(visitor->found_the_slot_empty, "none is left on the CPU the parker parked on");

        wake(*park);
        if (!eventually([&] { return park->done.load(std::memory_order_acquire); })) {
            FAIL("the parker comes back; leaking the case");
        }
        EXPECT_TRUE(park->came_back_holding_nothing, "no transaction and no PI lock");
        EXPECT_EQ(park->status, Status::Ok, "and the park ends with the wake");
        delete visitor;
        delete park;
    }

    KTEST(ChainLockTransaction, AWalkTakesTheLockOfAParkedThread) {
        if (!Cpu::is_online(PARK_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }
        auto *const park = new (mm::ALLOC_KERNEL) Park{};
        ASSERT_NONNULL(park, "allocate the park");

        park->go.store(true, std::memory_order_release);
        auto *const parker = spawn_on(PARK_CPU, "clt-park", parking_routine, park);
        ASSERT_NONNULL(parker, "spawn the parker");
        if (!eventually([&] { return has_a_waiter(park->queue); })) {
            FAIL("the parker parks; leaking the case");
        }

        auto answer = Result::Backoff;
        auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> ChainLockTransaction::Result<> {
            auto &lock = parker->get_pi_lock().lock();
            answer = lock.try_acquire();
            if (answer == Result::Ok) {
                lock.release();
            }
            return ChainLockTransaction::Done{};
        };
        // Not at once: the waiter is in the queue a little before its attempt has let its lock go.
        auto const taken = eventually([&] {
            ChainLockTransaction::until_done(IrqSaveAndPreemptDisable, attempt);
            return answer == Result::Ok;
        });
        EXPECT_TRUE(taken, "nothing holds the lock of a thread that is away");

        wake(*park);
        if (!eventually([&] { return park->done.load(std::memory_order_acquire); })) {
            FAIL("the parker comes back; leaking the case");
        }
        EXPECT_TRUE(park->came_back_holding_nothing, "the parker comes back with nothing");
        delete park;
    }
} // namespace
} // namespace ours
