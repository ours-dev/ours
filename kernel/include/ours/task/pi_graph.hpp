/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_PI_GRAPH_HPP
#define OURS_TASK_PI_GRAPH_HPP 1

#include <ours/status.hpp>
#include <ours/sync/chain_lock.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/types.hpp>
#include <ours/time/timer.hpp>

#include <type_traits>

namespace ours::task {
template <typename Upstream, typename Downstream>
concept PropagatingStream =
    (std::is_same_v<Upstream, Thread> && std::is_same_v<Downstream, OwnedWaitQueue>) ||
    (std::is_same_v<Upstream, OwnedWaitQueue> && std::is_same_v<Downstream, Thread>);

/// Per-thread node state in the priority-inheritance graph.
///
/// Consolidates both sides of a thread's PI graph edges: its outgoing owned wait queues and the
/// upstream profile contribution recorded when it blocks on an owned wait queue. Guarded by the
/// owning thread's PI lock (and the wait queue's lock while mutating the upstream edge).
class PiNodeState final {
  public:
    PiNodeState() = default;

    /// Whether this thread currently contributes its profile down an owned wait queue edge.
    [[nodiscard]]
    FORCE_INLINE
    auto has_upstream_edge() const noexcept -> bool {
        return m_has_upstream_edge;
    }

    /// The weight this thread has contributed to the owned queue it waits in, or zero.
    [[nodiscard]]
    FORCE_INLINE
    auto contribution_weight() const noexcept -> Weight {
        return m_contribution.inherited_weight;
    }

    /// Whether this thread owns no wait queues.
    [[nodiscard]]
    FORCE_INLINE
    auto owns_no_queues() const noexcept -> bool {
        return m_owned_wait_queues.empty();
    }

  private:
    friend class OwnedWaitQueue;
    friend class PiGraph;

    /// The wait queues this thread owns: outgoing edges of this node in the PI graph. Guarded by
    /// the thread's PI lock so chain walks take only one lock class per hop.
    OwnedWaitQueue::List m_owned_wait_queues{};
    /// What this thread has added to the inherited profile of the owned queue it waits in, kept
    /// here so edge removal subtracts the exact profile that was added.
    InheritedProfile m_contribution{};
    bool m_has_upstream_edge = false;
};

/// Priority-inheritance graph engine over `Thread` and `WaitQueueBase` / `OwnedWaitQueue` nodes.
///
/// Sits above both queue types so `WaitQueueBase` remains pure queue storage with no downward
/// dependency on `OwnedWaitQueue`. Owns cross-node chain locking, edge propagation, waiter unpark,
/// base-profile override, and exit disowning.
class PiGraph final {
    using Self = PiGraph;

  public:
    enum class PropagateOp {
        AddSingleEdge,
        RemoveSingleEdge,
        BaseProfileOverrided,
    };

    template <PropagateOp>
    struct PropagateTag {};

    constexpr static auto ADD_SINGLE_EDGE_OP = PropagateTag<PropagateOp::AddSingleEdge>{};
    constexpr static auto REMOVE_SINGLE_EDGE_OP = PropagateTag<PropagateOp::RemoveSingleEdge>{};
    constexpr static auto BASE_PROFILE_OVERRIDED_OP =
        PropagateTag<PropagateOp::BaseProfileOverrided>{};

    /// What a walk down the inheritance chain does on reaching a node it already holds.
    enum class LockingBehavior {
        /// An error: the walk lets go of what it took and reports Cycle.
        RefuseCycle,

        /// The end of the walk: the nodes before the one it came back to are held, and the node is
        /// reported in PiChainLock::cycle_at.
        StopAtCycle,
    };

    /// Whether a walk waits for a lock a younger walk holds.
    enum class Waiting {
        /// Waits for younger holders, which give way when they meet this walk.
        ForYounger,

        /// Never waits: any held lock answers Backoff.
        Never,
    };

    /// The result of lock_chain().
    struct PiChainLock {
        /// Ok: the walk holds the chain it was asked for. Backoff: an older holder was met. Cycle:
        /// RefuseCycle met a loop. After Backoff or Cycle the walk holds nothing but |start|.
        sync::ChainLock::Result result;

        /// Under StopAtCycle, the node the walk came back to; null otherwise.
        void const *cycle_at;

        /// Whether the walk itself took |cycle_at|'s lock on the earlier visit.
        bool walk_took_cycle_node;

        /// What to give unlock_chain() as its stop point.
        [[nodiscard]]
        auto stop_point() const -> void const * {
            if (walk_took_cycle_node) {
                return nullptr;
            }
            return cycle_at;
        }
    };

    /// Downcasts |queue| to OwnedWaitQueue when |queue| is an owned wait queue, or returns null.
    [[nodiscard]]
    static auto as_owned(WaitQueueBase *queue) -> OwnedWaitQueue *;

    /// Returns the owner of |queue|, or null when |queue| is a plain WaitQueue or has no owner.
    ///
    /// Pre:
    ///   - The caller holds |queue|'s lock.
    TA_REQUIRES(queue.get_lock())
    [[nodiscard]]
    static auto owner_of(WaitQueueBase &queue) -> Thread *;

    /// Takes every owned wait queue |thread| owns away from it.
    ///
    /// Behavior: queues assigned concurrently before the thread becomes Dying are disowned as well.
    static auto disown_all_queues(Thread *thread) -> void;

    /// Installs |profile| as |thread|'s base profile, re-keying its wait queue and propagating PI.
    static auto override_thread_base_profile(Thread *thread, BaseProfile const &profile) -> void;

    /// Wakes |thread| out of the wait queue it is parked in, if it is still queued.
    ///
    /// Behavior: acquires the queue lock and (for an owned queue) its downstream PI chain under the
    /// active transaction that holds |thread|'s PI lock, taking back any PI edge before waking.
    ///
    /// Returns:
    ///   - true: |thread| was woken, or was already off its queue.
    ///   - false: an older walk held a lock on the way; nothing changed and the caller backs off.
    ///
    /// Pre:
    ///   - The caller holds |thread|'s PI lock in an active ChainLockTransaction with IRQs and
    ///     preemption disabled.
    [[nodiscard]]
    static auto try_unpark_waiter(Thread *thread, Status status = Status::Ok) -> bool;

    /// Counts how many times try_unpark_waiter() backed off for an older walk.
    [[nodiscard]]
    static auto unpark_give_ways() -> u64;

    /// Counts how many chain walks stopped early because a concurrent wake dequeued the waiter.
    [[nodiscard]]
    static auto walks_ended_by_a_wake() -> u64;

    /// Timer callback waking a waiter whose deadline has expired with Status::TimeOut.
    static auto handle_timeout(time::Timer *timer, Thread *thread) -> void;

  private:
    friend class OwnedWaitQueue;
    friend struct OwnedWaitQueueTestAccess;

    /// One attempt at |lock|: waits only for a younger holder when |wait_for_younger| is true,
    /// otherwise answers Backoff whenever anybody holds it.
    [[nodiscard]]
    static auto acquire_chain_lock(sync::ChainLock &lock, bool wait_for_younger)
        -> sync::ChainLock::Result;

    /// Takes the locks of the PI chain beginning after |start| in the active transaction.
    template <LockingBehavior Behavior, typename Applicant>
    TA_NO_THREAD_SAFETY_ANALYSIS static auto lock_chain(Applicant *start,
                                                        Waiting = Waiting::ForYounger)
        -> PiChainLock;

    /// Releases the locks lock_chain() took after |start|, stopping before |stop_point|.
    template <typename Applicant>
    TA_NO_THREAD_SAFETY_ANALYSIS static auto unlock_chain(Applicant *start, void const *stop_point)
        -> void;

    /// Releases |head|'s PI lock and the chain locked after it, stopping before |stop_point|.
    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto unlock_chain_from(Thread &head, void const *stop_point) -> void;

    /// Mutates a single PI edge between |upstream| and |downstream| and propagates the delta.
    template <PropagateOp Op, typename Upstream, typename Downstream>
        requires PropagatingStream<Upstream, Downstream>
    static auto begin_propagate(Upstream &, Downstream &, PropagateTag<Op>,
                                void const *cycle_at = nullptr) -> void;

    /// Propagates |added| less |lost| down the locked PI chain starting at |downstream|.
    template <PropagateOp Op, typename Upstream, typename Downstream>
        requires PropagatingStream<Upstream, Downstream>
    static auto complete_propagate(Upstream &, Downstream &, InheritedProfile const *added,
                                   InheritedProfile const *lost, PropagateTag<Op>,
                                   void const *cycle_at) -> void;

    /// Returns |thread|'s scheduling profile for propagation tests.
    static auto profile_of(Thread &thread) -> Profile const &;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_PI_GRAPH_HPP
