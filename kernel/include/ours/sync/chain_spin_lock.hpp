/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_CHAIN_SPIN_LOCK_HPP
#define OURS_SYNC_CHAIN_SPIN_LOCK_HPP 1

#include <ours/assert.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/types.hpp>

#include <atomic>
#include <optional>

#include <concurrent/chain_lock.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/lock_traits.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::sync {
/// A spin lock whose word is a chain-lock token (`concurrent::ChainLock`): the lock of a node in a
/// graph walked node by node in an order nobody knows beforehand, a thread's PI lock.
///
/// Held alone, through a Guard below, exactly as a SpinLock: the Guard is a chain lock transaction
/// of this one lock, so the caller holds no other chain lock and waits for any holder; it never
/// backs off. Held in a chain, through acquire_in_chain() with the token the whole walk shares: it
/// answers "back off" when its holder is older than the walk, and the walk releases everything and
/// restarts under the same token.
///
/// As with a SpinLock, it counts as a spin lock held (`SpinLock::num_held_cpu()`) and its Guards
/// keep interrupts off for as long as it is held, and preemption too when asked
/// (`IrqSaveAndPreemptDisable`). It is held by a CPU and may be released by another thread running
/// on that CPU, since a context switch hands the outgoing thread's lock across; so release() checks
/// the CPU, in the word beside the token, not who drew the token.
class TA_CAPABILITY("ChainSpinLock") ChainSpinLock {
    using Self = ChainSpinLock;

  public:
    constexpr ChainSpinLock() = default;

    ~ChainSpinLock();

    /// Waits for the lock and takes it, under a token drawn for this
    /// acquisition. Never backs off: see the class comment.
    TA_ACQUIRE() auto acquire() -> void;

    /// One attempt. Draws a token only when the lock looks free, so a lock
    /// that is busy costs a load and not a shared counter.
    TA_TRY_ACQUIRE(true) auto try_acquire() -> bool;

    using Token = concurrent::ChainLockToken;
    using Result = concurrent::ChainLock::Result;

    /// Takes the lock for a walk, under the walk's |token|: one attempt per answer, spinning only
    /// while the walk is older than the holder.
    ///
    ///  - Ok: held, and counted as a spin lock held.
    ///  - Backoff: the holder is older. The walk must release every lock it holds and start again
    ///    under the same token, which is what makes it older each time round.
    ///  - Cycle: |token| already holds this lock; nothing changed.
    ///
    /// Interrupts are off for the whole walk. Whether a walk may wait for a lock at all is its own
    /// business: see OwnedWaitQueue::lock_pi_chain_common().
    [[nodiscard]]
    auto acquire_in_chain(Token token) -> Result;

    /// One attempt of acquire_in_chain() that answers Retry rather than waiting for a younger
    /// holder, for a walk that must not wait for anybody.
    [[nodiscard]]
    auto try_acquire_in_chain(Token token) -> Result;

    /// Takes the first lock of a walk under the walk's |token|, the one it keeps from attempt to
    /// attempt, and waits for it whoever holds it: with nothing else held there is nothing to give
    /// up. A |token| that holds the lock already is the caller's mistake, and traps.
    auto acquire_first_in_chain(Token token) -> void;

    /// acquire_first_in_chain() in the form kconcurrent::ChainLockGuard asks for.
    ///
    /// Behavior: the relax the guard passes is not used, since the lock waits its own way.
    template <typename Relax>
    TA_ACQUIRE()
    auto acquire_first_in_chain(Token token, Relax &&) -> void {
        acquire_first_in_chain(token);
    }

    /// acquire_in_chain() for a transaction, which has no use for Cycle and traps on it.
    ///
    /// Returns:
    ///   - true: held.
    ///   - false: the holder is older.
    template <typename Relax>
    [[nodiscard]]
    TA_TRY_ACQUIRE(true) auto acquire_or_backoff(Token token, Relax &&) -> bool {
        auto const result = acquire_in_chain(token);
        ASSERT(result != Result::Cycle, "a transaction takes a chain lock once");
        return result == Result::Ok;
    }

    /// try_acquire_in_chain(), under the name the guard uses.
    ///
    /// Returns:
    ///   - the answer of try_acquire_in_chain().
    [[nodiscard]]
    auto try_acquire(Token token) -> Result {
        return try_acquire_in_chain(token);
    }

    /// release(), checking that |token| is the holder's.
    TA_RELEASE()
    auto release(Token token) -> void {
        DEBUG_ASSERT(held_token() == token);
        release();
    }

    /// Puts |token| in the word of a lock this CPU holds, which a context switch does to the two
    /// PI locks it carries across.
    auto sync_token(Token token) -> void;

    /// The token of whoever holds the lock, invalid while it is free.
    [[nodiscard]]
    auto held_token() const -> Token;

    /// Releases a lock held by this CPU, whichever thread took it.
    TA_RELEASE() auto release() -> void;

    auto is_locked() const -> bool;

    /// Whether this CPU holds the lock.
    auto is_held() const -> bool;

    /// TA_ASSERT: tells the analysis the lock is held from here on, for code
    /// that inherits a lock it cannot prove it holds.
    TA_ASSERT() auto assert_held() const -> void;

    USTL_NO_MOVEABLE_AND_COPYABLE(ChainSpinLock);

  private:
    /// Taken and dropped around the word, so the holder is never named while
    /// the lock is free: see is_held().
    auto record_holder() -> void;

    auto forget_holder() -> void;

    concurrent::ChainLock m_chain;

    /// One plus the number of the CPU that holds the lock, or zero: a chain lock's word is a token,
    /// which says how old the holder's claim is, not where it runs. Kept at every debug level so a
    /// Thread's layout does not change.
    std::atomic<usize> m_holder{0};
};

/// The policy of a Guard on a chain lock: a transaction of the one lock, for as long as the Guard
/// holds it. |Tag| names what of the CPU's state it saves, as for a SpinLock. A thread that
/// reschedules holding such a Guard takes the transaction with it.
///
/// Such a Guard does not nest: a second lock is taken in a transaction of the caller's own
/// (kconcurrent::ChainLockTransaction::until_done()).
template <typename Tag>
struct ChainGuardPolicy {
    using Transaction = kconcurrent::ChainLockTransaction;

    struct State {
        /// Declared first, so that the state is saved before the transaction is the active one and
        /// restored after it no longer is.
        std::optional<Transaction::StateSaver<Tag>> saver;
        std::optional<Transaction> transaction;
    };

    using ValidationGuard = lockdep::NullValidationGuard;

    static auto pre_validate(ChainSpinLock &, State &state) -> void {
        state.saver.emplace();
        state.transaction.emplace();
    }

    TA_ACQUIRE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(ChainSpinLock &lock, State &state) -> bool {
        lock.acquire_first_in_chain(state.transaction->token());
        state.transaction->note_acquired();
        Transaction::finalize();
        return true;
    }

    TA_RELEASE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto release(ChainSpinLock &lock, State &state) -> void {
        lock.release(state.transaction->token());
        state.transaction->note_released();
        state.transaction.reset();
        // Last: preemption coming back on may run a reschedule, which begins a transaction.
        state.saver.reset();
    }
};

/// The two ways a thread's PI lock is held: with interrupts off, and with preemption off as well
/// where the scope reaches reschedule_common() or wakes a thread.
auto lockdep_policy(ChainSpinLock *, lockdep::IrqSave *) -> ChainGuardPolicy<lockdep::IrqSave>;

auto lockdep_policy(ChainSpinLock *, lockdep::IrqSaveAndPreemptDisable *)
    -> ChainGuardPolicy<lockdep::IrqSaveAndPreemptDisable>;

/// Makes `Guard guard{lock}` a compile error, as for a SpinLock: the Guard must name how the lock
/// is held.
auto lockdep_option_required(ChainSpinLock *) -> void;

LOCK_DEP_TRAITS(ChainSpinLock, lockdep::ValidationOptions::IrqSafe)

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_CHAIN_SPIN_LOCK_HPP
