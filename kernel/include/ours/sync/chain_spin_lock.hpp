/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_CHAIN_SPIN_LOCK_HPP
#define OURS_SYNC_CHAIN_SPIN_LOCK_HPP 1

#include <ours/assert.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/types.hpp>

#include <atomic>

#include <concurrent/chain_lock.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/lock_traits.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::sync {
/// A spin lock whose word is a chain-lock token (`concurrent::ChainLock`), the
/// lock of a node in a graph that is walked, node by node, in an order nobody
/// knows before the walk starts: a thread's PI lock.
///
/// It is used in two ways, and this class is the first:
///
///  - **Alone**, through acquire()/try_acquire()/release() and the Guards
///    below, exactly as a SpinLock is used. The caller holds no other chain
///    lock, so nothing it waits for can be waiting for it, and it needs no
///    arbitration: it draws a token of its own, which is younger than the
///    holder's, and waits for the holder to let go. A lock taken this way
///    never backs off.
///  - **In a chain**, where the holder of one node's lock reaches for the
///    next's, through a token the whole walk shares: acquire_in_chain(). A
///    lock taken this way answers "back off" when its holder is older than
///    the walk, and the walk gives up every lock it holds and starts again
///    under the same token. release() is the same for both.
///
/// What it does not change from a SpinLock, because the code around it
/// relies on each:
///
///  - It counts as a spin lock held (`SpinLock::num_held_cpu()`), so the page
///    fault path, the lockup report and the reschedule's assertion that a lock
///    is held read the same as they did.
///  - It is held *by a CPU*, and may be released by another thread running on
///    that CPU. A context switch hands the outgoing thread's lock and the
///    incoming thread's across: the thread that resumes on the far side
///    releases the one it left behind. So release() takes no token and does
///    not ask who drew the one in the word; the CPU is what is checked, in the
///    word beside it, which a chain lock's own state does not record.
///  - Its Guards leave interrupts off for as long as it is held, and
///    preemption too when asked (`IrqSaveAndPreemptDisable`).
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

    /// Takes the lock for a walk, under the walk's |token|: one attempt per
    /// answer, spinning only while the walk is older than the holder.
    ///
    ///  - Ok: held, and counted as a spin lock held.
    ///  - Backoff: the holder is older. The walk must release every lock it
    ///    holds, this one's predecessors included, and start again under the
    ///    same token; keeping it is what makes the walk older each time round.
    ///  - Cycle: |token| already holds this lock, so the walk has come back to
    ///    a node it took. Nothing changed.
    ///
    /// Interrupts are off for the whole of the walk, as for any spin lock.
    /// Whether a walk may wait for a lock at all is the walk's business, not
    /// this lock's: see OwnedWaitQueue::lock_pi_chain_common().
    [[nodiscard]]
    auto acquire_in_chain(Token token) -> Result;

    /// One attempt of acquire_in_chain(), which answers Retry rather than
    /// waiting for a younger holder: for a walk that must not wait for
    /// anybody, because what it already holds may be what a site that never
    /// gives way is waiting for.
    [[nodiscard]]
    auto try_acquire_in_chain(Token token) -> Result;

    /// Takes the first lock of a walk under the walk's |token|, the one it
    /// keeps from one attempt to the next, and waits for it whoever holds it:
    /// with nothing else held there is nothing to give up, so "back off" means
    /// only "wait until it is free". What makes the walk older each time round
    /// is that the token stays the same, which a lone acquire() cannot do; it
    /// draws a fresh one every time.
    ///
    /// A |token| that holds the lock already is the caller's mistake, and
    /// traps.
    auto acquire_first_in_chain(Token token) -> void;

    /// The token of whoever holds the lock, invalid while it is free. A walk
    /// starts from a lock its caller holds, and takes the rest under that
    /// lock's token; and a walk that is releasing what it took asks whether
    /// the next lock is its own.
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

    /// One plus the number of the CPU that holds the lock, or zero. A chain
    /// lock's word is a token, which says how old the holder's claim is and
    /// not where it runs, and "is this CPU the holder" is what every
    /// assert_held() in the scheduler's lock paths asks.
    ///
    /// Kept whatever the debug level is, so that the layout of a Thread does
    /// not change with it.
    std::atomic<usize> m_holder{0};
};

/// The two ways a thread's PI lock is held: with interrupts off, and with
/// preemption off as well where the scope reaches reschedule_common() or wakes
/// a thread. Both are the policies a SpinLock uses, which are written for any
/// lock with acquire() and release().
auto lockdep_policy(ChainSpinLock *, lockdep::IrqSave *) -> spinlock::IrqSavePolicy<ChainSpinLock>;

auto lockdep_policy(ChainSpinLock *, lockdep::IrqSaveAndPreemptDisable *)
    -> spinlock::IrqSaveAndPreemptDisablePolicy<ChainSpinLock>;

/// Makes `Guard guard{lock}` a compile error, as it is for a SpinLock: the
/// lock leaves interrupts and preemption to the Guard, and a Guard that names
/// neither holds it with both on.
auto lockdep_option_required(ChainSpinLock *) -> void;

LOCK_DEP_TRAITS(ChainSpinLock, lockdep::ValidationOptions::IrqSafe)

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_CHAIN_SPIN_LOCK_HPP
