/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_OWNED_WAIT_QUEUE_HPP
#define OURS_TASK_OWNED_WAIT_QUEUE_HPP 1

#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/wait_queue_base.hpp>

#include <ustl/collections/intrusive/list.hpp>
#include <ustl/function/function.hpp>
#include <ustl/option.hpp>
#include <ustl/traits/is_same.hpp>

namespace ours::task {
template <typename Upstream, typename Downstream>
concept PropagatingStream = requires {
    (std::is_same_v<Upstream, Thread> && std::is_same_v<Downstream, OwnedWaitQueue>) ||
        (std::is_same_v<Upstream, OwnedWaitQueue> && std::is_same_v<Downstream, Thread>);
};

class OwnedWaitQueue final: public WaitQueueBase {
    using Base = WaitQueueBase;
    using Self = OwnedWaitQueue;

  public:
    enum class NotifyOptions {
        None,
    };

    enum class PropagateOp {
        AddSingleEdge,
        RemoveSingleEdge,
        BaseProfileOverrided,
    };

    /// Asked under the queue's spin lock, so none of the three may allocate:
    /// Function keeps each target inline and refuses at compile time one
    /// larger than 24 bytes.
    struct INotifyRequeueHook {
        ustl::function::Function<auto()->bool> allow;
        ustl::function::Function<auto()->bool> on_notify;
        ustl::function::Function<auto()->bool> on_requeue;
    };

    template <PropagateOp>
    struct PropagateTag {};

    constexpr static auto ADD_SINGLE_EDGE_OP = PropagateTag<PropagateOp::AddSingleEdge>{};

    constexpr static auto REMOVE_SINGLE_EDGE_OP = PropagateTag<PropagateOp::RemoveSingleEdge>{};

    constexpr static auto BASE_PROFILE_OVERRIDED_OP =
        PropagateTag<PropagateOp::BaseProfileOverrided>{};

    static auto default_wake_hook() -> INotifyRequeueHook &;

    static auto disown_all_queues(Thread *thread) -> void;

    static auto override_thread_base_profile(Thread *thread, BaseProfile const &profile) -> void;

    OwnedWaitQueue();

    ~OwnedWaitQueue();

    auto assign_owner(Thread *new_owner) -> Status;

    auto park_and_assign_owner(Thread *const, time::Deadline const &, Interruptible) -> Status;

    /// The two halves of park_and_assign_owner(), for a caller whose reason
    /// to block lives outside the queue and has to be re-read under the
    /// queue's lock -- Mutex decides between taking the mutex and queueing
    /// for it by looking at its state word there.
    ///
    /// park_and_assign_owner() cannot serve such a caller: it enqueues under
    /// a lock it takes and drops by itself, so whatever the caller checked
    /// beforehand can change before the enqueue, and a waker that runs in that
    /// gap sees an empty queue. Same contract as
    /// WaitQueueBase::park_thread_preamble_locked()/park_thread_postamble():
    /// |curr|'s PI lock is held, interrupts and preemption off, across both
    /// halves; the queue lock across the preamble only.
    TA_REQUIRES(get_lock())
    auto park_and_assign_owner_preamble_locked(Thread *const, time::Deadline const &, Interruptible)
        -> Status;

    auto park_and_assign_owner_postamble(Thread *const, time::Deadline const &) -> Status;

    struct ParkAndAssignOwner {
        Thread *new_owner;
    };
    auto lock_for_park_and_assign_owner_or_backoff(Thread *const, Thread *new_owner)
        -> ustl::Option<ParkAndAssignOwner>;

    /// First half of a wake: takes up to |max_notify| waiters off the queue
    /// without waking them. The caller holds get_lock() -- "lock_for" names
    /// the phase, as it does for WaitQueue::lock_for_notify_one() -- so that
    /// whatever it publishes next (Mutex::release_slowpath() writes the new
    /// owner into its state word) is ordered against every waiter that checks
    /// that word under the same lock before enqueueing.
    ///
    /// Nothing is returned for an empty queue.
    template <typename UnparkThreads> // Thread::UnparkList
    TA_REQUIRES(get_lock()) auto lock_for_notify_operation(usize max_notify, INotifyRequeueHook &)
        -> ustl::Option<UnparkThreads>;

    /// Second half: wakes what lock_for_notify_operation() collected.
    ///
    /// Called with the queue lock *dropped*. Waking takes each thread's PI
    /// lock, and in this tree the PI lock is the outer one and the queue lock
    /// the inner, so waking under the queue
    /// lock would take the two in the wrong order. Hence no "_locked" suffix.
    /// Waking under the queue lock becomes possible only once every lock the
    /// wake needs is already held before it starts, taken up front for the
    /// whole chain.
    template <typename UnparkThreads> // Thread::UnparkList
    auto notify_threads(UnparkThreads threads, INotifyRequeueHook &, NotifyOptions) -> void;

  private:
    /// The weight a thread inherits is the sum of the weights that wait behind
    /// it, and each queue's is the sum of its waiters' and passes whole to its
    /// owner:
    ///
    ///     queue.m_ipv     = sum of its waiters' effective weights
    ///     thread.inherited = sum of m_ipv over the queues it owns
    ///     thread.effective = thread.base + thread.inherited
    ///
    /// An edge is a thread waiting in an owned queue (Thread to queue) or a
    /// queue owned by a thread (queue to Thread). Adding or removing one
    /// changes the downstream node by a weight, and the change of a node's
    /// weight is the same change in the next, so one number travels down the
    /// chain, written into each node on the way. Linear sums are what make
    /// this so: with a maximum instead, each hop would have to ask what else
    /// the node has.
    ///
    /// Both functions are called with the chain held, every lock after the
    /// edge's upstream node and the upstream node's own (lock_pi_chain_common()
    /// under the walk's token), and the caller lets it go afterwards. Nothing
    /// here waits.
    ///
    /// begin_propagate() changes the edge itself -- the owner of the queue, or
    /// the waiter's record of what it added -- and works out what the edge
    /// adds and loses. Thread to queue: the waiter's effective weight is what
    /// it adds, and what it lost is its own record, zero if it never added
    /// any. Queue to Thread: what it adds or loses is the queue's m_ipv.
    ///
    /// |cycle_at| is what lock_pi_chain_common<StopAtCycle>() reported: the
    /// node the chain came back to. The weight goes round the loop once and is
    /// not written to the same node twice.
    template <PropagateOp Op, typename Upstream, typename Downstream>
        requires PropagatingStream<Upstream, Downstream>
    static auto begin_propagate(Upstream &, Downstream &, PropagateTag<Op>,
                                void const *cycle_at = nullptr) -> void;

    /// Writes |added| less |lost| into |downstream| and on down the chain from
    /// it, to a node that passes nothing on: a thread that is not waiting in an
    /// owned queue (the one whose run queue place changes), or a queue without
    /// an owner. A thread waiting in a queue passes on its own change, which
    /// is the difference between what it weighs now and what it has added to
    /// the queue, and it records the new figure.
    template <PropagateOp Op, typename Upstream, typename Downstream>
        requires PropagatingStream<Upstream, Downstream>
    static auto complete_propagate(Upstream &, Downstream &, InheritedProfile const *added,
                                   InheritedProfile const *lost, PropagateTag<Op>,
                                   void const *cycle_at) -> void;

    static auto lock_for_owner_replacement(Thread *new_owner, Thread *blocking_thread) -> void;

    /// What a walk down the inheritance chain does on reaching a node it
    /// already holds, which is a chain that loops back on itself.
    enum class LockingBehavior {
        /// An error: the walk lets go of what it took and reports Cycle.
        RefuseCycle,

        /// The end of the walk: the nodes before the one it came back to are
        /// held, and the node is reported in PiChainLock::cycle_at.
        StopAtCycle,
    };

    /// The answer of lock_pi_chain_common().
    struct PiChainLock {
        /// Ok: the walk holds the chain it was asked for. Backoff: a lock on
        /// the way is held by an older walk, and the caller has to let go of
        /// everything it holds, |start| included, and begin again under the
        /// same token. Cycle: RefuseCycle met one. After either of the last
        /// two the walk holds nothing but |start|.
        sync::ChainSpinLock::Result result;

        /// Under StopAtCycle, the node the walk came back to; its lock is
        /// held, from the walk's first visit. Null otherwise.
        void const *cycle_at;
    };

    /// Takes, one after another, the locks of the chain that begins after
    /// |start|, a thread or a queue whose lock the caller holds. Thread, then
    /// the queue it is blocked on, then that queue's owner, and so on to a
    /// thread that is not blocked or a queue with no owner.
    ///
    /// Every lock is taken under the token |start|'s lock was taken under, so
    /// the whole chain is one walk to the locks it meets. Nothing may be
    /// written to the chain until the whole of it is held: backing off cannot
    /// undo a write.
    ///
    /// Safe against another walk: it waits only for a lock a younger walk
    /// holds, and a younger walk gives way. Not yet against a site that holds
    /// a PI lock and then only waits for a queue lock, as Mutex's slow path
    /// does: such a site never gives way, so an older walk waiting for its PI
    /// lock while it waits for the walk's queue lock is a deadlock. Those
    /// sites are made to back off before anything but the tests calls this.
    template <LockingBehavior Behavior, typename Applicant>
    TA_NO_THREAD_SAFETY_ANALYSIS static auto lock_pi_chain_common(Applicant *start) -> PiChainLock;

    /// Releases the locks lock_pi_chain_common() took after |start|, whose own
    /// lock stays the caller's, in the order it took them. Stops before
    /// |stop_point| if the walk reaches it, which leaves that node and what
    /// follows it held; and at the first lock that is not held under the
    /// walk's token, which is where a walk that gave way stopped.
    template <typename Applicant>
    TA_NO_THREAD_SAFETY_ANALYSIS static auto unlock_pi_chain_common(Applicant *start,
                                                                    void const *stop_point) -> void;

    /// The next node of the chain: the queue a thread is blocked on, under the
    /// thread's PI lock, and the owner of a queue, under the queue's lock.
    /// Null at the end of the chain.
    static auto next_in_pi_chain(Thread &thread) -> WaitQueueBase *;

    static auto next_in_pi_chain(WaitQueueBase &queue) -> Thread *;

    auto park_and_assign_owner_locked(Thread *const curr, time::Deadline const &, Interruptible)
        -> Status;

    /// Whether the figure kept equals the sum worked out from the inputs, for
    /// debug assertions: the queue's from its waiters' records, a thread's
    /// from the queues it owns.
    auto ipv_is_the_waiters_sum() const -> bool;

    static auto inherited_is_the_owned_sum(Thread &thread) -> bool;

    /// What a propagation wrote into |thread|, for the tests that check it.
    static auto profile_of(Thread &thread) -> Profile const &;

    auto set_owner(Thread *thread) -> void;

    auto reset_owner() -> void;

    friend class WaitQueueBase;

    /// The chain-walk test builds a chain by hand and calls what is private.
    friend struct OwnedWaitQueueTestAccess;

    FORCE_INLINE
    auto verify_owned() const -> void {
        verify_type(Type::Owned);
    }

    Thread *m_owner;
    InheritedProfile m_ipv;

    ustl::collections::intrusive::ListMemberHook<> m_managed_hook;

  public:
    USTL_DECLARE_HOOK_OPTION(Self, m_managed_hook, ManagedOptions);
    USTL_DECLARE_LIST(Self, List, ManagedOptions);
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_OWNED_WAIT_QUEUE_HPP
