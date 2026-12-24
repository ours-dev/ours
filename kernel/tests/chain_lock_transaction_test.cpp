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
// and the context switch a park inside an attempt makes.
//
// A park takes the CPU's slot with it: the thread switched to finds none
// active, and the parked one finds its own again, on whatever CPU wakes it.
// While the switch is under way the parking thread's PI lock is held under the
// CPU's reserved token, which every walk gives way to. The switch is held in
// the middle by holding the PI lock of the thread switched to, the idle one.
#include <ours/cpu.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/idle_thread.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "chain_spin_lock_test_access.hpp"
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

    /// |Tag|'s state saver, watched from between its restore and its save.
    template <typename Tag>
    struct Watched {};
} // namespace
} // namespace ours

template <typename Tag>
struct kconcurrent::ChainLockTransaction::StateSaver<ours::Watched<Tag>>
    : kconcurrent::ChainLockTransaction::StateSaver<Tag> {
    auto relax() -> void {
        this->restore();
        ours::between_attempts();
        this->save();
    }
};

namespace ours {
namespace {
    template <typename Tag>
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

        ChainLockTransaction::until_done(Watched<Tag>{}, [&]() -> ChainLockTransaction::Result<> {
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

    using task::Scheduler;
    using task::Thread;
    using ChainGuard = kconcurrent::ChainLockGuard<sync::ChainSpinLock>;
    using Result = sync::ChainSpinLock::Result;

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto reschedule_under_its_own_lock(Thread *curr) -> void {
        Scheduler::Current::reschedule(curr);
    }

    KTEST(ChainLockTransaction, AChainLockCountsItselfInTheTransaction) {
        sync::ChainSpinLock lock;
        u32 held = 0;
        u32 left = 1;
        ChainLockTransaction::until_done(
            IrqSave{}, [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> ChainLockTransaction::Result<> {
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

            // Across a reschedule, whoever had the CPU in between.
            reschedule_under_its_own_lock(curr);
            EXPECT_TRUE(ChainLockTransaction::active() == transaction,
                        "it is still the active one");
            EXPECT_TRUE(transaction->token() == token, "under the same token");
            EXPECT_TRUE(sync::ChainSpinLockTestAccess::token_of(lock.lock()) == token,
                        "which the lock is back under");
        }
        EXPECT_FALSE(observe().transaction_active, "and none after it");
    }

    constexpr auto STUCK_AFTER = Seconds(20);
    constexpr auto HELD_SWITCH_PATIENCE = Seconds(2);
    constexpr auto POLL_INTERVAL = Milliseconds(2);

    /// The CPU the parker parks on. The test's own threads that must run
    /// meanwhile are elsewhere or come after it.
    constexpr CpuNum PARK_CPU = 1;

    /// A thread that parks inside a transaction, and what it found afterwards.
    struct Park {
        task::WaitQueue queue;
        std::atomic<bool> go{false};
        std::atomic<bool> done{false};

        /// Written by the parker before |done|.
        bool kept_its_transaction = false;
        bool kept_its_token = false;
        bool holds_its_lock = false;
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto parking_routine(void *arg) -> i32 {
        auto &park = *static_cast<Park *>(arg);
        while (!park.go.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        auto *const curr = Thread::Current::get();
        auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> ChainLockTransaction::Result<> {
            auto &pi_lock = curr->get_pi_lock().lock();
            ChainGuard const pi_guard{pi_lock};
            {
                ChainGuard queue_guard{park.queue.get_lock().lock(), ChainGuard::DEFER};
                if (!queue_guard.acquire_or_backoff()) {
                    return ChainLockTransaction::Action::Backoff;
                }
                // What a reschedule asks of its caller: the set is complete.
                ChainLockTransaction::finalize();
                auto _ = park.queue.park_thread_preamble_locked(curr, time::Deadline::infinite(),
                                                                task::ThreadSignals::None,
                                                                task::Interruptible::No);
            }
            auto *const transaction = &ChainLockTransaction::active_ref();
            auto const token = transaction->token();

            auto _ = park.queue.park_thread_postamble(curr, time::Deadline::infinite());

            park.kept_its_transaction = ChainLockTransaction::active() == transaction;
            park.kept_its_token = transaction->token() == token;
            park.holds_its_lock = pi_lock.is_held_by_transaction();
            return ChainLockTransaction::Done{};
        };
        ChainLockTransaction::until_done(IrqSaveAndPreemptDisable{}, attempt);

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
            ChainLockTransaction::until_done(IrqSaveAndPreemptDisable{}, attempt);
        }
        visitor.done.store(true, std::memory_order_release);
        return 0;
    }

    KTEST(ChainLockTransaction, AParkTakesItsTransactionOffTheCpuAndBringsItBack) {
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
        EXPECT_TRUE(visitor->found_the_slot_empty, "the parked thread's transaction left with it");

        wake(*park);
        if (!eventually([&] { return park->done.load(std::memory_order_acquire); })) {
            FAIL("the parker comes back; leaking the case");
        }
        EXPECT_TRUE(park->kept_its_transaction, "its own transaction is active again");
        EXPECT_TRUE(park->kept_its_token, "under the token it left with");
        EXPECT_TRUE(park->holds_its_lock, "which its PI lock is held under");
        delete visitor;
        delete park;
    }

    /// A walk that reaches the parker while its switch is held in the middle.
    struct Walk {
        Park *park = nullptr;
        Thread *parker = nullptr;
        std::atomic<bool> done{false};

        /// Written by the walker before |done|.
        bool saw_the_reserved_token = false;
        Result answer = Result::Ok;
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto walking_routine(void *arg) -> i32 {
        auto &walk = *static_cast<Walk *>(arg);
        {
            arch::AutoInterruptDisabler const no_interrupts;
            // Older than the transaction the parker begins once it is let go, so
            // that only a reserved token sends this walk back.
            ChainLockTransaction transaction;
            // Nothing else runs on the parker's CPU: its switch is to this one.
            auto &idle_lock =
                task::IdleThread::Current::get(PARK_CPU).thread().get_pi_lock().lock();
            idle_lock.acquire_first_in_chain();
            walk.park->go.store(true, std::memory_order_release);

            auto &lock = walk.parker->get_pi_lock().lock();
            auto const give_up = time::SteadyClock::now() + HELD_SWITCH_PATIENCE;
            while (!sync::ChainSpinLockTestAccess::token_of(lock).is_reserved() &&
                   time::SteadyClock::now() < give_up) {
                arch::spin_hint();
            }
            walk.saw_the_reserved_token =
                sync::ChainSpinLockTestAccess::token_of(lock).is_reserved();
            walk.answer = lock.try_acquire();
            if (walk.answer == Result::Ok) {
                lock.release();
            }
            idle_lock.release();
        }
        walk.done.store(true, std::memory_order_release);
        return 0;
    }

    KTEST(ChainLockTransaction, AWalkBacksOffFromAThreadThatIsSwitchingOut) {
        if (!Cpu::is_online(PARK_CPU)) {
            KTEST_SKIP("needs a second CPU");
        }
        auto *const park = new (mm::ALLOC_KERNEL) Park{};
        auto *const walk = new (mm::ALLOC_KERNEL) Walk{};
        ASSERT_NONNULL(park, "allocate the park");
        ASSERT_NONNULL(walk, "allocate the walk");

        walk->park = park;
        walk->parker = spawn_on(PARK_CPU, "clt-park", parking_routine, park);
        ASSERT_NONNULL(walk->parker, "spawn the parker");
        // The parker has to be running when the walker takes the idle
        // thread's lock: a CPU running its idle thread may want that lock.
        ASSERT_TRUE(eventually([&] { return walk->parker->is_state_running(); }),
                    "the parker runs");
        ASSERT_NONNULL(spawn_on(0, "clt-walk", walking_routine, walk), "spawn the walker");

        if (!eventually([&] {
                return walk->done.load(std::memory_order_acquire) && has_a_waiter(park->queue);
            })) {
            FAIL("the walk ends and the parker parks; leaking the case");
        }
        wake(*park);
        if (!eventually([&] { return park->done.load(std::memory_order_acquire); })) {
            FAIL("the parker comes back; leaking the case");
        }

        EXPECT_TRUE(walk->saw_the_reserved_token, "a switching thread's lock is reserved");
        EXPECT_TRUE(walk->answer == Result::Backoff, "and a walk gives way to it");
        EXPECT_TRUE(park->holds_its_lock, "the parker has its own token back");
        delete walk;
        delete park;
    }
} // namespace
} // namespace ours
