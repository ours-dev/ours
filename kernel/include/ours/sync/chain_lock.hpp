/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_CHAIN_LOCK_HPP
#define OURS_SYNC_CHAIN_LOCK_HPP 1

#include <ours/assert.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/types.hpp>

#include <atomic>
#include <optional>

#include <concurrent/chain_lock.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/lock_traits.hpp>

namespace ours::sync {
/// A spin lock whose word is a chain-lock token (`concurrent::ChainLock`): the lock of a node in a
/// graph walked node by node in an order nobody knows beforehand, a thread's PI lock.
///
/// Held alone, through a Guard below, exactly as a SpinLock: the Guard is a chain lock transaction
/// of this one lock, so the caller holds no other chain lock and waits for any holder; it never
/// backs off. Held in a chain, inside a transaction of the caller's own, through
/// acquire_in_chain(): it answers "back off" when its holder is older than the transaction, and the
/// caller releases everything and restarts under the same token.
///
/// Whichever way, it is taken and released in the transaction active on the CPU, whose token it
/// holds and which counts it: see concurrent::ChainLock.
///
/// As with a SpinLock, it counts as a spin lock held (`SpinLock::num_held_cpu()`) and its Guards
/// keep interrupts off for as long as it is held, and preemption too when asked
/// (`IrqSaveAndPreemptDisable`). It is held by a CPU, so release() checks the CPU, in the word
/// beside the token, and that the active transaction is the one that took it.
class TA_CAPABILITY("ChainLock") ChainLock {
    using Self = ChainLock;

  public:
    constexpr ChainLock() = default;

    ~ChainLock();

    using Transaction = kconcurrent::ChainLockTransaction;
    using Result = concurrent::ChainLock<Transaction>::Result;

    /// Takes the lock for a walk, one attempt per answer, spinning only while the walk is older than
    /// the holder.
    ///
    /// Returns:
    ///   - Ok: held, and counted as a spin lock held.
    ///   - Backoff: the holder is older. The walk releases every lock it holds and starts again
    ///     under the same token, which is what makes it older each time round.
    ///   - Cycle: the transaction holds this lock already; nothing changed.
    ///
    /// Pre:
    ///   - interrupts are off. Whether a walk may wait for a lock at all is its own business: see
    ///     OwnedWaitQueue::lock_pi_chain_common().
    [[nodiscard]]
    auto acquire_in_chain() -> Result;

    /// One attempt of acquire_in_chain() that answers Retry rather than waiting for a younger
    /// holder, for a walk that must not wait for anybody.
    [[nodiscard]]
    auto try_acquire() -> Result;

    /// Takes the first lock of the transaction's set, waiting for it whoever holds it.
    ///
    /// Behavior: with nothing else held there is nothing to give up. A transaction that holds a
    /// chain lock already is the caller's mistake, and traps.
    TA_ACQUIRE() auto acquire_first_in_chain() -> void;

    /// acquire_in_chain() for a caller that cannot meet a cycle, and traps on one.
    ///
    /// Returns:
    ///   - true: held.
    ///   - false: the holder is older.
    [[nodiscard]]
    TA_TRY_ACQUIRE(true) auto acquire_or_backoff() -> bool {
        auto const result = acquire_in_chain();
        ASSERT(result != Result::Cycle, "a transaction takes a chain lock once");
        return result == Result::Ok;
    }

    /// Whether the active transaction is the one that holds the lock.
    [[nodiscard]]
    auto is_held_by_transaction() const -> bool;

    /// Releases a lock held by this CPU and by the active transaction.
    TA_RELEASE() auto release() -> void;

    auto is_locked() const -> bool;

    /// Whether this CPU holds the lock.
    auto is_held() const -> bool;

    /// TA_ASSERT: tells the analysis the lock is held from here on, for code
    /// that inherits a lock it cannot prove it holds.
    TA_ASSERT() auto assert_held() const -> void;

    ChainLock(ChainLock const &) = delete ("a lock is the one object all its users share");
    auto operator=(ChainLock const &)
        -> ChainLock & = delete ("a lock is the one object all its users share");

  private:
    /// Taken and dropped around the word, so the holder is never named while
    /// the lock is free: see is_held().
    auto record_holder() -> void;

    auto forget_holder() -> void;

    friend struct ChainLockTestAccess;

    concurrent::ChainLock<kconcurrent::ChainLockTransaction> m_chain;

    /// One plus the number of the CPU that holds the lock, or zero: a chain lock's word is a token,
    /// which says how old the holder's claim is, not where it runs. Kept at every debug level so a
    /// Thread's layout does not change.
    std::atomic<usize> m_holder{0};
};

/// A chain lock held for a scope inside a transaction of the caller's own
/// (kconcurrent::ChainLockTransaction::until_done()). A lock held alone takes a Guard instead.
using ChainGuard = kconcurrent::ChainLockGuard<ChainLock>;

/// The policy of a Guard on a chain lock: a transaction of the one lock, for as long as the Guard
/// holds it. |Option| names what of the CPU's state it saves, as for a SpinLock. A thread that
/// reschedules holding such a Guard takes the transaction with it.
///
/// Such a Guard does not nest: a second lock is taken in a transaction of the caller's own
/// (kconcurrent::ChainLockTransaction::until_done()).
template <auto Option>
struct ChainGuardPolicy {
    using Transaction = kconcurrent::ChainLockTransaction;

    struct State {
        /// Declared first, so that the state is saved before the transaction is the active one and
        /// restored after it no longer is.
        std::optional<Transaction::StateSaver<Option>> saver;
        std::optional<Transaction> transaction;
    };

    using ValidationGuard = lockdep::NullValidationGuard;

    static auto pre_validate(ChainLock &, State &state) -> void {
        state.saver.emplace();
        state.transaction.emplace();
    }

    TA_ACQUIRE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(ChainLock &lock, State &state) -> bool {
        lock.acquire_first_in_chain();
        Transaction::finalize();
        return true;
    }

    TA_RELEASE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto release(ChainLock &lock, State &state) -> void {
        lock.release();
        state.transaction.reset();
        // Last: preemption coming back on may run a reschedule, which begins a transaction.
        state.saver.reset();
    }
};

/// The ways a thread's PI lock is held: NoIrqSave by a caller that has interrupts off already,
/// IrqSave by one that may not, and IrqSaveAndPreemptDisable where the scope reaches
/// reschedule_common() or wakes a thread.
auto lockdep_policy(ChainLock *, lockdep::OptionTag<NoIrqSave> *) -> ChainGuardPolicy<NoIrqSave>;

auto lockdep_policy(ChainLock *, lockdep::OptionTag<lockdep::IrqSave> *)
    -> ChainGuardPolicy<lockdep::IrqSave>;

auto lockdep_policy(ChainLock *, lockdep::OptionTag<lockdep::IrqSaveAndPreemptDisable> *)
    -> ChainGuardPolicy<lockdep::IrqSaveAndPreemptDisable>;

/// Makes `Guard guard{lock}` a compile error, as for a SpinLock: the Guard must name how the lock
/// is held.
auto lockdep_option_required(ChainLock *) -> void;

LOCK_DEP_TRAITS(ChainLock, lockdep::ValidationOptions::IrqSafe)

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_CHAIN_LOCK_HPP
