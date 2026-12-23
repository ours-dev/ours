/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The kernel's chain lock transaction: what a CPU looks like inside an attempt,
// between two of them and after the last, under each state saver.
//
// The back-off is made to happen by holding the second lock under a token drawn
// before the transaction's, and letting it go from between the two attempts.
// The library's own host test covers the protocol; this one covers what only
// the kernel has: the CPU's slot, its interrupt flag and its preemption state.
#include <ours/lockdep.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/thread.hpp>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/interrupt.hpp>
#include <concurrent/chain_lock.hpp>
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
        concurrent::ChainLock *held{};
        concurrent::ChainLockToken holder{};
    };

    Between BETWEEN;

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto between_attempts() -> void {
        ++BETWEEN.count;
        BETWEEN.state = observe();
        BETWEEN.held->release(BETWEEN.holder);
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
        concurrent::ChainLock first;
        concurrent::ChainLock second;

        auto const holder = concurrent::ChainLockTokenGenerator::next();
        ASSERT_TRUE(second.try_acquire(holder) == concurrent::ChainLock::Result::Ok,
                    "a free lock is taken");
        BETWEEN = Between{.held = &second, .holder = holder};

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
} // namespace
} // namespace ours
