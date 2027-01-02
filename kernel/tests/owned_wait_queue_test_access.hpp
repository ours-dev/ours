/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_OWNED_WAIT_QUEUE_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_OWNED_WAIT_QUEUE_TEST_ACCESS_HPP 1

#include <ours/sync/chain_lock.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/thread.hpp>

#include <kconcurrent/chain_lock_transaction.hpp>
#include <ustl/option.hpp>

namespace ours::task {
/// Names what OwnedWaitQueue keeps private, for the tests.
struct OwnedWaitQueueTestAccess {
    /// |thread|'s PI lock is taken for the call, as set_owner() asks.
    static auto set_owner(OwnedWaitQueue &queue, Thread *thread) -> void {
        Guard const guard{thread->get_pi_lock(), IrqSave};
        queue.set_owner(thread);
    }

    static auto reset_owner(OwnedWaitQueue &queue) -> void {
        auto *const owner = queue.m_owner;
        if (owner == nullptr) {
            return;
        }
        Guard const guard{owner->get_pi_lock(), IrqSave};
        queue.reset_owner();
    }

    /// Parks |curr|, the running thread, on |queue| and nothing more: its edge is not added and
    /// the owner is not touched, so a wake has nothing to take back but the thread itself. The
    /// tests park this way to build a chain whose edges they add by hand. It takes its locks as
    /// OwnedWaitQueue::park_and_assign_owner() does and gives way to an older walk the same way.
    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto park_without_edge(OwnedWaitQueue &queue, Thread *curr,
                                  time::Deadline const &deadline, Interruptible interruptible)
        -> Status {
        using Transaction = kconcurrent::ChainLockTransaction;
        using sync::ChainGuard;

        queue.verify_owned();
        auto const attempt =
            [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<ustl::Option<Status>> {
            ChainGuard const pi_guard{curr->get_pi_lock().lock()};
            ChainGuard queue_guard{queue.get_lock().lock(), ChainGuard::DEFER};
            if (!queue_guard.acquire_or_backoff()) {
                return Transaction::Action::Backoff;
            }
            Transaction::finalize();

            auto const status = queue.park_thread_preamble_locked(
                curr, deadline, ThreadSignals::None, interruptible);
            if (Status::Ok != status) {
                return ustl::some(status);
            }
            return ustl::none();
        };
        return OwnedWaitQueue::park(curr, deadline, attempt);
    }

    /// Whether `thread` waits in a queue, and the queue's owner has what it passes on.
    static auto has_parked(Thread &thread) -> bool {
        // A parking thread holds this lock from before it reads as parked
        // until the owner has its weight.
        Guard const guard{thread.get_pi_lock(), IrqSave};
        return thread.is_state_parked();
    }

    template <typename Node>
    static auto lock_refusing_cycles(Node *start) {
        return OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::RefuseCycle>(
            start);
    }

    template <typename Node>
    static auto lock_stopping_at_cycles(Node *start) {
        return OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::StopAtCycle>(
            start);
    }

    template <typename Node>
    static auto unlock(Node *start, void const *stop_point) -> void {
        OwnedWaitQueue::unlock_pi_chain_common(start, stop_point);
    }

    /// The edge from |upstream| to |downstream| is added or removed; the
    /// caller holds the chain, and |cycle_at| is what its walk reported.
    template <typename Upstream, typename Downstream>
    static auto add_edge(Upstream &upstream, Downstream &downstream, void const *cycle_at) -> void {
        OwnedWaitQueue::begin_propagate(upstream, downstream, OwnedWaitQueue::ADD_SINGLE_EDGE_OP,
                                        cycle_at);
    }

    template <typename Upstream, typename Downstream>
    static auto remove_edge(Upstream &upstream, Downstream &downstream, void const *cycle_at)
        -> void {
        OwnedWaitQueue::begin_propagate(upstream, downstream, OwnedWaitQueue::REMOVE_SINGLE_EDGE_OP,
                                        cycle_at);
    }

    static auto ipv(OwnedWaitQueue &queue) -> Weight {
        return queue.m_ipv.inherited_weight;
    }

    static auto ipv_profile(OwnedWaitQueue const &queue) -> InheritedProfile const & {
        return queue.m_ipv;
    }

    static auto effective_profile(OwnedWaitQueue const &queue) -> EffectiveProfile const & {
        return queue.m_effective;
    }

    static auto profile_of(Thread &thread) -> Profile const & {
        return OwnedWaitQueue::profile_of(thread);
    }

    /// Read by a test after it has seen the change it made under the queue's
    /// lock, which orders the read after the write.
    static auto owner(OwnedWaitQueue &queue) -> Thread * {
        return queue.m_owner;
    }

    static auto park_give_ways() -> u64 {
        return OwnedWaitQueue::park_give_ways();
    }

    static auto walks_ended_by_a_wake() -> u64 {
        return OwnedWaitQueue::walks_ended_by_a_wake();
    }

    static auto lock_for_park_and_assign_owner_or_backoff(OwnedWaitQueue &queue, Thread *curr,
                                                          Thread *new_owner) {
        return queue.lock_for_park_and_assign_owner_or_backoff(curr, new_owner);
    }

    template <typename Locked>
    static auto cancel_park_and_assign_owner_locked(OwnedWaitQueue &queue, Thread *curr,
                                                    Locked const &locked) -> void {
        queue.cancel_park_and_assign_owner_locked(curr, locked);
    }
};
} // namespace ours::task

#endif // #ifndef OURS_KERNEL_TESTS_OWNED_WAIT_QUEUE_TEST_ACCESS_HPP
