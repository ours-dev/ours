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
template <typename Upstream, typename Downstream>
concept PropagatingStream =
    (std::is_same_v<Upstream, Thread> && std::is_same_v<Downstream, OwnedWaitQueue>) ||
    (std::is_same_v<Upstream, OwnedWaitQueue> && std::is_same_v<Downstream, Thread>);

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

    enum class PropagateOp {
        AddSingleEdge,
        RemoveSingleEdge,
        BaseProfileOverrided,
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

    template <PropagateOp>
    struct PropagateTag {};

    constexpr static auto ADD_SINGLE_EDGE_OP = PropagateTag<PropagateOp::AddSingleEdge>{};

    constexpr static auto REMOVE_SINGLE_EDGE_OP = PropagateTag<PropagateOp::RemoveSingleEdge>{};

    constexpr static auto BASE_PROFILE_OVERRIDED_OP =
        PropagateTag<PropagateOp::BaseProfileOverrided>{};

    static auto default_wake_hook() -> INotifyRequeueHook &;

    /// Takes every queue |thread| owns away from it.
    ///
    /// Behavior: a queue given to it meanwhile is taken too; one that is Dying is given none.
    static auto disown_all_queues(Thread *thread) -> void;

    static auto override_thread_base_profile(Thread *thread, BaseProfile const &profile) -> void;

    OwnedWaitQueue();

    ~OwnedWaitQueue();

    /// Makes |new_owner| the owner of this queue, or takes the owner away when it is null, and
    /// carries the queue's weight from the old owner's chain to the new one's.
    ///
    /// Returns:
    ///   - Ok: |new_owner| owns the queue.
    ///   - BadState: nothing changed: |new_owner| waits on this queue, directly or down a chain, or
    ///     is past its exit (Thread::State::Dying).
    auto assign_owner(Thread *new_owner) -> Status;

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

    /// What a park_with() caller decides under |curr|'s PI lock and this queue's lock.
    struct ParkDecision {
        enum class Action : u8 {
            /// End the attempt without parking and return |status|.
            Done,
            /// Assign the running thread as owner of this unowned queue, invoke |on_commit|, and
            /// return Ok without parking.
            ClaimOwner,
            /// Lock |owner|'s chain, finalize the transaction, invoke |on_commit|, and park |curr|.
            Park,
        };

        Action action = Action::Done;
        Status status = Status::Ok;
        Thread *owner = nullptr;
        WaiterState::Place const *place = nullptr;
        WaitMode mode = WaitMode::Exclusive;

        [[nodiscard]]
        static constexpr auto done(Status const status = Status::Ok) -> ParkDecision {
            return ParkDecision{.action = Action::Done, .status = status};
        }

        [[nodiscard]]
        static constexpr auto claim_owner() -> ParkDecision {
            return ParkDecision{.action = Action::ClaimOwner};
        }

        [[nodiscard]]
        static constexpr auto park(Thread *const owner,
                                   WaiterState::Place const *const place = nullptr,
                                   WaitMode const mode = WaitMode::Exclusive) -> ParkDecision {
            return ParkDecision{
                .action = Action::Park,
                .owner = owner,
                .place = place,
                .mode = mode,
            };
        }
    };

    using ParkDecide = ustl::function::FunctionRef<auto()->ParkDecision>;
    using ParkCommit = ustl::function::FunctionRef<auto()->void>;
    using OnBackoff = ustl::function::FunctionRef<auto()->void>;

    /// Decides under |curr|'s PI lock and this queue's lock whether to finish, claim ownership of
    /// an unowned queue, or park |curr| behind an owner, owning the entire ChainLockTransaction.
    ///
    /// Behavior: runs inside one transaction (PI lock then queue lock, backing off on contention
    /// and calling |on_backoff|). |decide| runs before finalize() and must not mutate PI state;
    /// |on_commit| runs after finalize() once every required chain lock is held.
    ///
    /// Returns:
    ///   - the status from ParkDecision::done(), Ok for ClaimOwner, or what ended the wait.
    auto park_with(Thread *curr, time::Deadline const &, Interruptible, ParkDecide decide,
                   ParkCommit on_commit = {}, OnBackoff on_backoff = {}) -> Status;

    /// What a wake_with() caller asks to wake under this queue's lock.
    struct WakePlan {
        usize max_wake = 0;
        INotifyRequeueHook *hook = nullptr;
    };

    /// The locked waiters a wake_with() commit callback inspects before waking them.
    struct WakeBatchView {
        usize count = 0;
        Thread *front = nullptr;

        [[nodiscard]]
        auto empty() const -> bool {
            return count == 0;
        }
    };

    using WakePlanFn = ustl::function::FunctionRef<auto()->WakePlan>;
    using WakeCommitFn = ustl::function::FunctionRef<auto(WakeBatchView const &)->WakeOption>;
    using AfterWakeFn = ustl::function::FunctionRef<auto(CpuNum)->void>;

    /// Wakes waiters under one ChainLockTransaction without exposing lock acquisition, finalize(),
    /// or internal waiter lists to callers.
    ///
    /// Behavior: acquires this queue's lock, calls |plan| to choose |max_wake| and the hook, locks
    /// the owner's chain and up to |max_wake| eligible waiters (calling |on_backoff| on backoff),
    /// finalizes the transaction, calls |commit| to publish caller state and pick |WakeOption|,
    /// wakes the waiters, optionally calls |after_wake(woken_onto)| while the queue's lock is still
    /// held, and releases the queue's lock as its final touch on |this|.
    ///
    /// Returns:
    ///   - how many threads were woken.
    auto wake_with(WakePlanFn plan, WakeCommitFn commit, AfterWakeFn after_wake = {},
                   OnBackoff on_backoff = {}) -> usize;

    /// Wakes up to |max_wake| eligible waiters without caller-side state publishing.
    ///
    /// Returns:
    ///   - how many threads were woken.
    auto wake_threads(usize max_wake, INotifyRequeueHook &, WakeOption) -> usize;

  private:
    /// What a replacement of the queue's owner holds once it has every lock it
    /// writes under.
    struct OwnerReplacement {
        /// The owner the queue gets: the one asked for, or null when that one
        /// would have closed a loop, is the thread that parks or has exited.
        Thread *new_owner;

        /// Where releasing the old owner's chain stops: the node at which it
        /// meets the new owner's, whose release takes the rest, or the thread
        /// that parks, which is its caller's. Null when the old chain is
        /// released to its end.
        void const *stop_point;
    };

    using ParkAndAssignOwner = OwnerReplacement;

    auto lock_for_park_and_assign_owner_or_backoff(Thread *const curr, Thread *new_owner)
        -> ustl::Option<ParkAndAssignOwner>;

    auto lock_for_park_and_assign_owner_locked(Thread *const curr, Thread *new_owner)
        -> ustl::Option<ParkAndAssignOwner>;

    auto park_and_assign_owner_locked(Thread *const curr, time::Deadline const &,
                                      ParkAndAssignOwner const &, Interruptible,
                                      WaiterState::Place const *place = nullptr,
                                      WaitMode mode = WaitMode::Exclusive) -> ustl::Option<Status>;

    auto cancel_park_and_assign_owner_locked(Thread *const curr, ParkAndAssignOwner const &)
        -> void;

    template <typename UnparkThreads>
    TA_REQUIRES(get_lock())
    auto lock_for_wake_operation_locked(usize max_wake, INotifyRequeueHook &)
        -> ustl::Option<UnparkThreads>;

    template <typename UnparkThreads>
    TA_REQUIRES(get_lock())
    auto wake_threads_locked(UnparkThreads threads, INotifyRequeueHook &, WakeOption) -> CpuNum;
    /// The weight a thread inherits is the sum of the weights that wait behind it, and each queue's
    /// is the sum of its waiters' and passes whole to its owner:
    ///
    ///     queue.m_ipv     = sum of its waiters' effective weights
    ///     thread.inherited = sum of m_ipv over the queues it owns
    ///     thread.effective = thread.base + thread.inherited
    ///
    /// An edge is a thread waiting in an owned queue (Thread to queue) or a queue owned by a thread
    /// (queue to Thread). Adding or removing one changes the downstream node by a weight, and that
    /// change is the same change in the next node, so one number travels down the chain, written
    /// into each node on the way. Linear sums make this so: with a maximum, each hop would have to
    /// ask what else the node has.
    ///
    /// Both functions are called with the chain held, every lock after the edge's upstream node and
    /// the upstream node's own (lock_pi_chain_common() in the caller's transaction), and the caller lets
    /// it go afterwards. Nothing here waits.
    ///
    /// begin_propagate() changes the edge itself and works out what it adds and loses. Thread to
    /// queue: the waiter's effective weight is what it adds, and what it lost is its own record,
    /// zero if it never added any. Queue to Thread: what it adds or loses is the queue's m_ipv.
    /// |cycle_at| is what lock_pi_chain_common<StopAtCycle>() reported, the node the chain came
    /// back to: the weight goes round the loop once and is not written to the same node twice.
    template <PropagateOp Op, typename Upstream, typename Downstream>
        requires PropagatingStream<Upstream, Downstream>
    static auto begin_propagate(Upstream &, Downstream &, PropagateTag<Op>,
                                void const *cycle_at = nullptr) -> void;

    /// Writes |added| less |lost| into |downstream| and on down the chain from it, to a node that
    /// passes nothing on: a thread not waiting in an owned queue (the one whose run queue place
    /// changes), or a queue without an owner. A thread waiting in a queue passes on the difference
    /// between what it weighs now and what it has added to the queue, and records the new figure.
    template <PropagateOp Op, typename Upstream, typename Downstream>
        requires PropagatingStream<Upstream, Downstream>
    static auto complete_propagate(Upstream &, Downstream &, InheritedProfile const *added,
                                   InheritedProfile const *lost, PropagateTag<Op>,
                                   void const *cycle_at) -> void;

    /// What lock_for_owner_replacement() does with a new owner that cannot own this queue: it
    /// waits, down a chain, on the queue or on the thread that parks, or it is Dying or Dead.
    enum class UnfitOwner {
        /// Leaves the queue without an owner: a park goes on all the same.
        NoOwner,

        /// Answers Unfit, having changed and taken nothing: assign_owner()
        /// reports it.
        Refuse,
    };

    /// Why lock_for_owner_replacement() holds nothing.
    enum class ReplacementError {
        /// An older walk holds a lock on the way: the caller lets go and backs off.
        Backoff,

        /// The new owner cannot own the queue, under UnfitOwner::Refuse.
        Unfit,
    };

    /// Takes, in the transaction that holds this queue's lock, every lock a
    /// change of this queue's owner to |new_owner| writes under: the new
    /// owner's PI lock and the chain after it, and the old owner's and the
    /// chain after it, as far as it does not meet the new one or
    /// |blocking_thread|. |blocking_thread| is the thread that parks on this
    /// queue, whose PI lock the caller holds in the same transaction; null for
    /// a change of owner alone.
    ///
    /// After an error, nothing taken here is still held.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto lock_for_owner_replacement(Thread *new_owner, Thread const *blocking_thread,
                                    UnfitOwner unfit)
        -> ustl::Result<OwnerReplacement, ReplacementError>;

    /// The old owner's half of a replacement: removes the edge to it, carries
    /// the loss down its chain, and lets go of what lock_for_owner_replacement()
    /// took for it. Nothing when the owner does not change.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto drop_old_owner_locked(OwnerReplacement const &, Thread const *blocking_thread) -> void;

    /// The new owner's half: adds the edge to it, carries the gain down its
    /// chain, and lets go of the chain. When the owner does not change, only
    /// lets go of its chain.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto take_new_owner_locked(OwnerReplacement const &, bool owner_changes) -> void;

    /// Counts the times park_and_assign_owner() found a lock held by an older walk and gave
    /// everything back, and walks that met a thread a wake had just taken off its queue. Read by the tests, which need to know that the path they aimed at was the one
    /// taken.
    static auto park_give_ways() -> u64;

    static auto walks_ended_by_a_wake() -> u64;

    /// What a walk down the inheritance chain does on reaching a node it
    /// already holds, which is a chain that loops back on itself.
    enum class LockingBehavior {
        /// An error: the walk lets go of what it took and reports Cycle.
        RefuseCycle,

        /// The end of the walk: the nodes before the one it came back to are
        /// held, and the node is reported in PiChainLock::cycle_at.
        StopAtCycle,
    };

    /// Whether a walk waits for a lock a younger walk holds.
    enum class Waiting {
        /// It does: a younger walk gives way when it needs what this one
        /// holds, so waiting for it ends.
        ForYounger,

        /// It never does: a lock anybody holds sends it back, as Backoff. For a walk taken while
        /// the caller holds another chain, which may end in a lock a site that never gives way is
        /// waiting for (the lock of a queue a thread entering a wait asks for under its own PI
        /// lock): if that site holds a lock of
        /// this walk's, waiting for it is waiting for ever.
        Never,
    };

    /// The answer of lock_pi_chain_common().
    struct PiChainLock {
        /// Ok: the walk holds the chain it was asked for. Backoff: a lock on
        /// the way is held by an older walk, and the caller has to let go of
        /// everything it holds, |start| included, and back off. Cycle: RefuseCycle met one. After either of the last
        /// two the walk holds nothing but |start|.
        sync::ChainLock::Result result;

        /// Under StopAtCycle, the node the walk came back to; its lock is
        /// held, from the walk's first visit. Null otherwise.
        void const *cycle_at;

        /// Whether the walk took |cycle_at|'s lock itself, on the visit before; then releasing the
        /// walk releases it with the rest. When it is |start|, or a lock the caller took before the
        /// walk in the same transaction, it is the caller's, and the release has to stop at it.
        bool walk_took_cycle_node;

        /// What to give unlock_pi_chain_common() as its stop point.
        [[nodiscard]]
        auto stop_point() const -> void const * {
            if (walk_took_cycle_node) {
                return nullptr;
            }
            return cycle_at;
        }
    };

    /// Takes, one after another, the locks of the chain that begins after |start|, a thread or a
    /// queue whose lock the caller holds: a thread, the queue it is blocked on, that queue's owner,
    /// and so on to a thread that is not blocked or a queue with no owner.
    ///
    /// Every lock is taken in the transaction that holds |start|'s, so the whole chain is
    /// one walk to the locks it meets. Nothing may be written to the chain until the whole of it is
    /// held: backing off cannot undo a write.
    ///
    /// The queue a thread waits in is read under the thread's lock. A plain queue's notify takes a
    /// waiter off under the queue's lock alone, so the thread may have left a plain queue by the
    /// time the walk holds it; the walk reads it again then, and a thread no longer in the queue
    /// ends the chain: the walk lets go of the queue and stops at the thread.
    ///
    /// Safe against another walk: it waits only for a lock a younger walk holds, and a younger walk
    /// gives way; under Waiting::Never it waits for nothing. Not against a site that holds a PI
    /// lock and then only waits for an owned queue's lock: such a site never gives way, so an older
    /// walk waiting for its PI lock while it waits for the walk's queue lock is a deadlock. So
    /// every site that takes the two takes the queue's as part of a walk, and backs off.
    template <LockingBehavior Behavior, typename Applicant>
    TA_NO_THREAD_SAFETY_ANALYSIS static auto lock_pi_chain_common(Applicant *start,
                                                                  Waiting = Waiting::ForYounger)
        -> PiChainLock;

    /// Releases the locks lock_pi_chain_common() took after |start|, whose own
    /// lock stays the caller's, in the order it took them. Stops before
    /// |stop_point| if the walk reaches it, which leaves that node and what
    /// follows it held; and at the first lock that is not held under the
    /// transaction's token, which is where a walk that gave way stopped.
    template <typename Applicant>
    TA_NO_THREAD_SAFETY_ANALYSIS static auto unlock_pi_chain_common(Applicant *start,
                                                                    void const *stop_point) -> void;

    /// What a propagation wrote into |thread|, for the tests that check it.
    static auto profile_of(Thread &thread) -> Profile const &;

    auto set_owner(Thread *thread) -> void;

    auto reset_owner() -> void;

    friend class Scheduler;
    friend class WaitQueueBase;

    /// The chain-walk test builds a chain by hand and calls what is private.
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
