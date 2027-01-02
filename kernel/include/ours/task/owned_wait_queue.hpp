/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_OWNED_WAIT_QUEUE_HPP
#define OURS_TASK_OWNED_WAIT_QUEUE_HPP 1

#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/wait_queue.hpp>

#include <ustl/collections/intrusive/list.hpp>
#include <ustl/function/function.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace ours::task {
/// A wait queue that may be owned by a thread for priority inheritance.
///
/// Owns per-queue owner and PI profile state, one-shot operations (`assign_owner()`,
/// `park_and_assign_owner()`, `wake_threads()`), and two-phase locked primitives for sync types
/// (`Mutex`, `RwLock`) that co-own a `ChainLockTransaction`. Whole-graph chain walking and
/// propagation live in `PiGraph`.
class OwnedWaitQueue final: public WaitQueueBase {
    using Base = WaitQueueBase;
    using Self = OwnedWaitQueue;

  public:
    /// What a wake does with the queue's owner. Either way the owner it had
    /// goes; AssignOwner makes the thread it wakes the new one, while others
    /// still wait.
    enum class WakeOption {
        None,
        AssignOwner,
    };

    /// What a wake does with one waiter it looks at.
    enum class WakeChoice : u8 {
        /// Wakes it.
        Take,
        /// Leaves it in the queue and looks at the next.
        Skip,
        /// Leaves it and every waiter after it.
        Stop,
    };

    /// Asked under the queue's spin lock, so none of the three may allocate:
    /// Function keeps each target inline and refuses at compile time one
    /// larger than 24 bytes.
    struct INotifyRequeueHook {
        ustl::function::Function<auto(WaiterState const &)->WakeChoice> allow;
        ustl::function::Function<auto()->bool> on_notify;
        ustl::function::Function<auto()->bool> on_requeue;
    };

    static auto default_wake_hook() -> INotifyRequeueHook &;

    OwnedWaitQueue();

    ~OwnedWaitQueue();

    /// The thread that inherits the weight of this queue's waiters, or null when unowned.
    TA_REQUIRES(get_lock())
    [[nodiscard]]
    FORCE_INLINE
    auto owner() -> Thread * {
        return m_owner;
    }

    /// Makes |new_owner| the owner of this queue, or takes the owner away when it is null, and
    /// carries the queue's weight from the old owner's chain to the new one's.
    ///
    /// Returns:
    ///   - Ok: |new_owner| owns the queue.
    ///   - BadState: nothing changed: |new_owner| waits on this queue, directly or down a chain, or
    ///     is past its exit (Thread::State::Dying).
    auto assign_owner(Thread *new_owner) -> Status;

    /// Makes |curr|, the running thread, the owner of this unowned queue under the locks already
    /// held by the active finalized transaction.
    ///
    /// Pre:
    ///   - |curr| is the running thread and waits on no queue.
    ///   - this queue has no owner.
    ///   - the finalized transaction holds |curr|'s PI lock and this queue's lock.
    TA_REQUIRES(get_lock())
    auto claim_owner_locked(Thread *curr) -> void;

    /// Parks |curr|, the running thread, on this queue and makes |new_owner| the queue's owner as
    /// one step.
    ///
    /// Behavior: the edge from |curr| to the queue and the one from the queue to its owner are
    /// written with every lock they change held, and the weight they add travels down the chain
    /// from the owner. A |new_owner| that waits, down a chain, on |curr| would close a loop, so the
    /// queue is left without an owner instead; so for one that is |curr| or is past its exit. The
    /// park itself never fails for it.
    ///
    /// Returns:
    ///   - what ended the wait: the status of the wake, the timeout or the signal.
    auto park_and_assign_owner(Thread *const curr, Thread *new_owner, time::Deadline const &,
                               Interruptible) -> Status;

    using WaitQueueBase::park;

    /// What a replacement of the queue's owner holds once it has every lock it writes under.
    struct OwnerReplacement {
        /// The owner the queue gets: the one asked for, or null when that one would have closed a
        /// loop, is the thread that parks or has exited.
        Thread *new_owner;

        /// Where releasing the old owner's chain stops: the node at which it meets the new owner's,
        /// whose release takes the rest, or the thread that parks, which is its caller's. Null when
        /// the old chain is released to its end.
        void const *stop_point;
    };

    /// The locking half of park_and_assign_owner(), in two forms, for a caller that decides between
    /// parking and not under the queue's lock (a mutex or rwlock looks at its state word there).
    using ParkAndAssignOwner = OwnerReplacement;

    /// Acquires this queue's lock and the chains of the old and new owners under |curr|'s PI lock.
    ///
    /// Returns:
    ///   - the locked replacement if every lock was taken, or none on backoff (leaving only
    ///     |curr|'s PI lock held).
    ///
    /// Pre:
    ///   - |curr|'s PI lock is held as the active transaction's first lock.
    auto lock_for_park_and_assign_owner_or_backoff(Thread *const curr, Thread *new_owner)
        -> ustl::Option<ParkAndAssignOwner>;

    /// Acquires the chains of the old and new owners when this queue's lock is already held.
    ///
    /// Returns:
    ///   - the locked replacement if every chain lock was taken, or none on backoff (leaving
    ///     |curr|'s PI lock and this queue's lock held for the caller to release).
    ///
    /// Pre:
    ///   - |curr|'s PI lock and this queue's lock are held in the active transaction.
    auto lock_for_park_and_assign_owner_locked(Thread *const curr, Thread *new_owner)
        -> ustl::Option<ParkAndAssignOwner>;

    /// Writes the owner change, enqueues |curr|, and releases the owner chains.
    ///
    /// Returns:
    ///   - an immediate status when the wait could not start, or none once |curr| is queued.
    ///
    /// Pre:
    ///   - the finalized transaction holds |curr|'s PI lock, this queue's lock, and |locked|'s
    ///     chains.
    auto park_and_assign_owner_locked(Thread *const curr, time::Deadline const &,
                                      ParkAndAssignOwner const &locked, Interruptible,
                                      WaiterState::Place const *place = nullptr, u8 tag = 0)
        -> ustl::Option<Status>;

    /// Releases the owner chains taken by lock_for_park_and_assign_owner_*() without parking.
    ///
    /// Pre:
    ///   - |curr|'s PI lock, this queue's lock, and |locked|'s chains are held.
    auto cancel_park_and_assign_owner_locked(Thread *const curr, ParkAndAssignOwner const &locked)
        -> void;

    /// Locks the owner's chain and up to |max_wake| eligible waiters for a wake transaction.
    ///
    /// Returns:
    ///   - the locked waiter list, or none on backoff (leaving only this queue's lock held).
    ///
    /// Pre:
    ///   - this queue's lock is held in the active transaction.
    template <typename UnparkThreads>
    TA_REQUIRES(get_lock())
    auto lock_for_wake_operation_locked(usize max_wake, INotifyRequeueHook &)
        -> ustl::Option<UnparkThreads>;

    /// Removes the old owner, dequeues and unparks |threads|, and optionally assigns the woken
    /// thread as the new owner while releasing every lock taken by the locking half.
    ///
    /// Returns:
    ///   - the CPU the last woken thread was placed on, or INVALID_CPU_NUM when nobody was woken.
    ///
    /// Pre:
    ///   - the finalized transaction holds this queue's lock, the old owner's chain, and every
    ///     thread's PI lock in |threads|.
    template <typename UnparkThreads>
    TA_REQUIRES(get_lock())
    auto wake_threads_locked(UnparkThreads threads, INotifyRequeueHook &, WakeOption) -> CpuNum;

    /// Wakes up to |max_wake| eligible waiters without caller-side state publishing.
    ///
    /// Returns:
    ///   - how many threads were woken.
    auto wake_threads(usize max_wake, INotifyRequeueHook &, WakeOption) -> usize;

  private:
    /// What lock_for_owner_replacement() does with a new owner that cannot own this queue.
    enum class UnfitOwner {
        /// Leaves the queue without an owner: a park goes on all the same.
        NoOwner,

        /// Answers Unfit, having changed and taken nothing: assign_owner() reports it.
        Refuse,
    };

    /// Why lock_for_owner_replacement() holds nothing.
    enum class ReplacementError {
        /// An older walk holds a lock on the way: the caller lets go and backs off.
        Backoff,

        /// The new owner cannot own the queue, under UnfitOwner::Refuse.
        Unfit,
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto lock_for_owner_replacement(Thread *new_owner, Thread const *blocking_thread,
                                    UnfitOwner unfit)
        -> ustl::Result<OwnerReplacement, ReplacementError>;

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto drop_old_owner_locked(OwnerReplacement const &, Thread const *blocking_thread) -> void;

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto take_new_owner_locked(OwnerReplacement const &, bool owner_changes) -> void;

    /// Counts how many times park_and_assign_owner() backed off for an older walk.
    static auto park_give_ways() -> u64;

    auto set_owner(Thread *thread) -> void;

    auto reset_owner() -> void;

    friend class Scheduler;
    friend class PiGraph;

    /// The tests build chains by hand and inspect private state.
    friend struct OwnedWaitQueueTestAccess;

    FORCE_INLINE
    auto verify_owned() const -> void {
        verify_type(Type::Owned);
    }

    Thread *m_owner;
    InheritedProfile m_ipv{};
    EffectiveProfile m_effective{};
    DeadlineDynamicState m_dynamic_deadline{};

    ustl::collections::intrusive::ListMemberHook<> m_managed_hook;

  public:
    USTL_DECLARE_HOOK_OPTION(Self, m_managed_hook, ManagedOptions);
    USTL_DECLARE_LIST(Self, List, ManagedOptions);
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_OWNED_WAIT_QUEUE_HPP
