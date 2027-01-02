/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/pi_graph.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <atomic>
#include <utility>

#include <kconcurrent/chain_lock_transaction.hpp>

using ours::sync::ChainGuard;

namespace ours::task {
namespace {
    using Transaction = kconcurrent::ChainLockTransaction;

    /// OwnedWaitQueue::park_give_ways().
    std::atomic<u64> PARK_GIVE_WAYS{0};

    auto node_lock(Thread &thread) -> sync::ChainLock & {
        return thread.get_pi_lock().lock();
    }

    auto node_lock(WaitQueueBase &queue) -> sync::ChainLock & {
        return queue.get_lock().lock();
    }

    /// One shared instance at namespace scope rather than a function-local static -- a local one
    /// would need a guard variable and run its constructor on first use, which is not something to
    /// do underneath a lock.
    OwnedWaitQueue::INotifyRequeueHook DEFAULT_WAKE_HOOK{
        .allow = [](WaiterState const &) { return OwnedWaitQueue::WakeChoice::Take; },
        .on_notify = [] { return true; },
        .on_requeue = [] { return false; },
    };
} // namespace

OwnedWaitQueue::OwnedWaitQueue() : Base(Type::Owned), m_owner(), m_managed_hook() {}

OwnedWaitQueue::~OwnedWaitQueue() {
    DEBUG_ASSERT(m_owner == nullptr);
}

auto OwnedWaitQueue::default_wake_hook() -> INotifyRequeueHook & {
    return DEFAULT_WAKE_HOOK;
}

/// The owner's chain first, from the queue, as a walk takes it: a wake changes
/// the owner whoever it wakes, so the chain is taken even when nobody is
/// woken. Then the waiters, front first, which is the order the queue keeps
/// them in, and each is left in the queue until the writing half.
template <typename UnparkThreads>
TA_NO_THREAD_SAFETY_ANALYSIS auto
OwnedWaitQueue::lock_for_wake_operation_locked(usize const max_wake, INotifyRequeueHook &hook)
    -> ustl::Option<UnparkThreads> {
    using Result = sync::ChainLock::Result;
    verify_owned();
    auto &queue_lock = node_lock(*this);
    DEBUG_ASSERT(queue_lock.is_held(), "a wake is locked from the queue's lock");

    auto const chain = PiGraph::lock_chain<PiGraph::LockingBehavior::StopAtCycle>(this);
    if (chain.result != Result::Ok) {
        return ustl::none();
    }
    ASSERT(chain.cycle_at == nullptr, "an owner does not wait, down a chain, on its own queue");

    bool const wait_for_younger = m_owner == nullptr || m_owner == Thread::Current::get();

    UnparkThreads threads;
    usize taken = 0;
    for (auto &waiter: m_waiters) {
        if (taken == max_wake) {
            break;
        }
        auto const choice = hook.allow(waiter);
        if (choice == WakeChoice::Stop) {
            break;
        }
        if (choice == WakeChoice::Skip) {
            continue;
        }

        auto *const thread = Thread::of(&waiter);
        auto const result = PiGraph::acquire_chain_lock(node_lock(*thread), wait_for_younger);
        if (result != Result::Ok) {
            ASSERT(result == Result::Backoff, "a waiter is not on its queue owner's chain");
            while (!threads.empty()) {
                auto *const locked = &*threads.front();
                threads.pop_front();
                node_lock(*locked).release();
            }
            PiGraph::unlock_chain(this, nullptr);
            return ustl::none();
        }
        threads.push_back(*thread);
        ++taken;
    }
    return ustl::some(std::move(threads));
}

template <typename UnparkThreads>
TA_NO_THREAD_SAFETY_ANALYSIS auto OwnedWaitQueue::wake_threads_locked(UnparkThreads threads,
                                                                      INotifyRequeueHook &hook,
                                                                      WakeOption const option)
    -> CpuNum {
    verify_owned();
    DEBUG_ASSERT(node_lock(*this).is_held(), "a wake writes under the queue's lock");
    ASSERT(option != WakeOption::AssignOwner || threads.size() <= 1,
           "a wake that assigns the owner wakes one thread");
    DEBUG_ASSERT(Thread::Current::preemption_state().preemption_disabled_count() > 0,
                 "the reschedules held back below are sent with the queue's lock held");
    AutoEagerReschedDisabler const no_eager_resched;

    if (auto *const old_owner = m_owner; old_owner != nullptr) {
        PiGraph::begin_propagate(*this, *old_owner, PiGraph::REMOVE_SINGLE_EDGE_OP);
        PiGraph::unlock_chain_from(*old_owner, nullptr);
    }

    auto woken_onto = INVALID_CPU_NUM;
    while (!threads.empty()) {
        auto *const thread = &*threads.front();
        threads.pop_front();
        DEBUG_ASSERT(node_lock(*thread).is_held(), "a thread is woken under its PI lock");

        auto _ = hook.on_notify();
        [[maybe_unused]]
        auto const dequeued = dequeue_waiter_locked(thread->waiter_state(), Status::Ok);
        DEBUG_ASSERT(dequeued,
                     "a waiter stays in its queue while its lock and the queue's are held");
        PiGraph::begin_propagate(*thread, *this, PiGraph::REMOVE_SINGLE_EDGE_OP);

        if (option == WakeOption::AssignOwner && !is_empty()) {
            DEBUG_ASSERT(m_owner == nullptr, "a wake makes one thread the owner");
            PiGraph::begin_propagate(*this, *thread, PiGraph::ADD_SINGLE_EDGE_OP);
        }

        woken_onto = thread->waiter_state().wake_from_queue(thread, Status::Ok);
        node_lock(*thread).release();
    }
    return woken_onto;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::wake_with(WakePlanFn const plan_fn, WakeCommitFn const commit_fn,
                               AfterWakeFn const after_wake, OnBackoff const on_backoff) -> usize {
    verify_owned();

    return Transaction::until_done(
        lockdep::IrqSaveAndPreemptDisable,
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<usize> {
            ChainGuard const queue_guard{node_lock(*this)};
            auto const plan = plan_fn();
            DEBUG_ASSERT(plan.hook != nullptr, "a wake plan must supply a hook");

            auto threads =
                lock_for_wake_operation_locked<Thread::UnparkList>(plan.max_wake, *plan.hook);
            if (!threads) {
                if (on_backoff) {
                    on_backoff();
                }
                return Transaction::Action::Backoff;
            }
            Transaction::finalize();

            auto const count = threads->size();
            Thread *const front = count != 0 ? &*threads->front() : nullptr;
            auto const option = commit_fn(WakeBatchView{.count = count, .front = front});
            auto const woken_onto = wake_threads_locked(std::move(*threads), *plan.hook, option);
            if (after_wake) {
                after_wake(woken_onto);
            }
            return count;
        });
}

auto OwnedWaitQueue::wake_threads(usize const max_wake, INotifyRequeueHook &hook,
                                  WakeOption const option) -> usize {
    ASSERT(option != WakeOption::AssignOwner || max_wake <= 1,
           "a wake that assigns the owner wakes one thread");
    return wake_with([max_wake, &hook] { return WakePlan{.max_wake = max_wake, .hook = &hook}; },
                     [option](WakeBatchView const &) { return option; });
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::set_owner(Thread *new_owner) -> void {
    DEBUG_ASSERT(m_owner == nullptr);
    new_owner->get_pi_lock().assert_held();
    DEBUG_ASSERT(!new_owner->is_state_leaving(), "a wait queue is given to an exiting thread");

    new_owner->m_owned_wait_queues.push_back(*this);
    m_owner = new_owner;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::reset_owner() -> void {
    DEBUG_ASSERT(m_owner != nullptr);
    m_owner->get_pi_lock().assert_held();

    auto _ = m_owner->m_owned_wait_queues.erase(m_owner->m_owned_wait_queues.iterator_to(*this));
    m_owner = nullptr;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::assign_owner(Thread *new_owner) -> Status {
    verify_owned();

    return Transaction::until_done(
        lockdep::IrqSaveAndPreemptDisable,
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<Status> {
            ChainGuard const queue_guard{node_lock(*this)};
            if (m_owner == new_owner) {
                return Status::Ok;
            }

            auto locked = lock_for_owner_replacement(new_owner, nullptr, UnfitOwner::Refuse);
            if (locked.is_err()) {
                if (locked.unwrap_err() == ReplacementError::Unfit) {
                    return Status::BadState;
                }
                return Transaction::Action::Backoff;
            }
            Transaction::finalize();

            auto const &replacement = locked.unwrap();
            drop_old_owner_locked(replacement, nullptr);
            take_new_owner_locked(replacement, true);
            return Status::Ok;
        });
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::lock_for_owner_replacement(Thread *const new_owner,
                                                Thread const *const blocking_thread,
                                                UnfitOwner const unfit)
    -> ustl::Result<OwnerReplacement, ReplacementError> {
    using Result = sync::ChainLock::Result;
    using Waiting = PiGraph::Waiting;

    auto &queue_lock = node_lock(*this);
    DEBUG_ASSERT(queue_lock.is_held(), "an owner is replaced under the queue's lock");

    OwnerReplacement replacement{new_owner, nullptr};
    Thread *const old_owner = m_owner;
    bool const old_owner_parks = blocking_thread != nullptr && old_owner == blocking_thread;

    // Takes |old_owner|'s PI lock and the chain after it, stopping at any cycle. Returns the stop
    // point (|old_owner| itself when already held on the new owner's chain, |chain.cycle_at| when
    // the walk meets an already-held node, or null), or Backoff with nothing taken here still held.
    auto const lock_old_owner_chain =
        [old_owner](Waiting const waiting)
            TA_NO_THREAD_SAFETY_ANALYSIS -> ustl::Result<void const *, ReplacementError> {
        auto const head =
            PiGraph::acquire_chain_lock(node_lock(*old_owner), waiting == Waiting::ForYounger);
        if (head == Result::Backoff) {
            return ustl::err(ReplacementError::Backoff);
        }
        if (head == Result::Cycle) {
            ASSERT(waiting == Waiting::Never,
                   "the transaction holds no owner's lock but the parking thread's");
            return ustl::ok(static_cast<void const *>(old_owner));
        }

        auto const chain =
            PiGraph::lock_chain<PiGraph::LockingBehavior::StopAtCycle>(old_owner, waiting);
        if (chain.result != Result::Ok) {
            node_lock(*old_owner).release();
            return ustl::err(ReplacementError::Backoff);
        }
        DEBUG_ASSERT(!chain.walk_took_cycle_node,
                     "the old owner's chain meets an outer lock and does not loop on itself");
        return ustl::ok(chain.cycle_at);
    };

    if (blocking_thread != nullptr && replacement.new_owner == blocking_thread) {
        replacement.new_owner = nullptr;
    }

    if (replacement.new_owner == old_owner) {
        if (old_owner == nullptr) {
            return ustl::ok(replacement);
        }
        DEBUG_ASSERT(!old_owner_parks, "an owner that parks is never kept");

        auto const stop = lock_old_owner_chain(Waiting::ForYounger);
        if (stop.is_err()) {
            return ustl::err(stop.unwrap_err());
        }
        if (stop.unwrap() == nullptr) {
            return ustl::ok(replacement);
        }

        DEBUG_ASSERT(stop.unwrap() == blocking_thread,
                     "a chain from the owner loops back only through the thread that parks");
        replacement.new_owner = nullptr;
        replacement.stop_point = stop.unwrap();
        return ustl::ok(replacement);
    }

    if (replacement.new_owner != nullptr) {
        auto &head = *replacement.new_owner;
        auto const head_result = node_lock(head).acquire_in_chain();
        if (head_result == Result::Backoff) {
            return ustl::err(ReplacementError::Backoff);
        }

        bool is_unfit = head_result == Result::Cycle;
        if (!is_unfit && head.is_state_leaving()) {
            node_lock(head).release();
            is_unfit = true;
        }
        if (!is_unfit) {
            auto const chain = PiGraph::lock_chain<PiGraph::LockingBehavior::RefuseCycle>(&head);
            if (chain.result == Result::Backoff) {
                node_lock(head).release();
                return ustl::err(ReplacementError::Backoff);
            }
            if (chain.result == Result::Cycle) {
                node_lock(head).release();
                is_unfit = true;
            }
        }

        if (is_unfit) {
            if (unfit == UnfitOwner::Refuse) {
                return ustl::err(ReplacementError::Unfit);
            }
            replacement.new_owner = nullptr;
        } else {
            if (old_owner == nullptr) {
                return ustl::ok(replacement);
            }
            if (old_owner_parks) {
                replacement.stop_point = blocking_thread;
                return ustl::ok(replacement);
            }

            auto const stop = lock_old_owner_chain(Waiting::Never);
            if (stop.is_err()) {
                PiGraph::unlock_chain_from(head, nullptr);
                return ustl::err(stop.unwrap_err());
            }
            DEBUG_ASSERT(stop.unwrap() != this,
                         "the old owner's chain meets the new one's or the parking thread, and "
                         "does not loop");
            replacement.stop_point = stop.unwrap();
            return ustl::ok(replacement);
        }
    }

    if (old_owner == nullptr) {
        return ustl::ok(replacement);
    }
    if (old_owner_parks) {
        replacement.stop_point = blocking_thread;
        return ustl::ok(replacement);
    }

    auto const stop = lock_old_owner_chain(Waiting::ForYounger);
    if (stop.is_err()) {
        return ustl::err(stop.unwrap_err());
    }
    DEBUG_ASSERT(stop.unwrap() == nullptr || stop.unwrap() == blocking_thread,
                 "the chain from an owner that goes meets nothing but the parking thread");
    replacement.stop_point = stop.unwrap();
    return ustl::ok(replacement);
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::drop_old_owner_locked(OwnerReplacement const &replacement,
                                           Thread const *const blocking_thread) -> void {
    auto *const old_owner = m_owner;
    if (old_owner == nullptr || old_owner == replacement.new_owner) {
        return;
    }

    PiGraph::begin_propagate(*this, *old_owner, PiGraph::REMOVE_SINGLE_EDGE_OP);

    if (old_owner != blocking_thread && old_owner != replacement.stop_point) {
        PiGraph::unlock_chain_from(*old_owner, replacement.stop_point);
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::take_new_owner_locked(OwnerReplacement const &replacement,
                                           bool const owner_changes) -> void {
    if (!owner_changes) {
        if (m_owner != nullptr) {
            PiGraph::unlock_chain_from(*m_owner, nullptr);
        }
        return;
    }

    DEBUG_ASSERT(m_owner == nullptr, "the old owner goes first");
    if (replacement.new_owner != nullptr) {
        PiGraph::begin_propagate(*this, *replacement.new_owner, PiGraph::ADD_SINGLE_EDGE_OP);
        PiGraph::unlock_chain_from(*replacement.new_owner, nullptr);
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::lock_for_park_and_assign_owner_or_backoff(Thread *const curr,
                                                               Thread *const new_owner)
    -> ustl::Option<ParkAndAssignOwner> {
    using Result = sync::ChainLock::Result;
    verify_owned();

    auto &pi_lock = node_lock(*curr);
    DEBUG_ASSERT(pi_lock.is_held(), "the parking thread's PI lock is the transaction's first");
    auto &queue_lock = node_lock(*this);
    auto const result = queue_lock.acquire_in_chain();
    if (result != Result::Ok) {
        ASSERT(result == Result::Backoff, "a thread does not park in a queue it holds");
        return ustl::none();
    }

    auto locked = lock_for_park_and_assign_owner_locked(curr, new_owner);
    if (!locked) {
        queue_lock.release();
    }
    return locked;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::lock_for_park_and_assign_owner_locked(Thread *const curr,
                                                           Thread *const new_owner)
    -> ustl::Option<ParkAndAssignOwner> {
    verify_owned();
    DEBUG_ASSERT(node_lock(*this).is_held_by_transaction() &&
                     node_lock(*curr).is_held_by_transaction(),
                 "the queue's lock and the parking thread's are one transaction's");

    auto locked = lock_for_owner_replacement(new_owner, curr, UnfitOwner::NoOwner);
    if (locked.is_err()) {
        DEBUG_ASSERT(locked.unwrap_err() == ReplacementError::Backoff);
        return ustl::none();
    }
    return ustl::some(locked.unwrap());
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::park_and_assign_owner_locked(Thread *const curr,
                                                  time::Deadline const &deadline,
                                                  ParkAndAssignOwner const &locked,
                                                  Interruptible const interruptible,
                                                  WaiterState::Place const *const place,
                                                  u8 const tag) -> ustl::Option<Status> {
    verify_owned();
    auto &queue_lock = node_lock(*this);
    DEBUG_ASSERT(queue_lock.is_held() && node_lock(*curr).is_held());

    bool const owner_changes = m_owner != locked.new_owner;
    drop_old_owner_locked(locked, curr);

    auto const status =
        park_thread_preamble_locked(curr, deadline, ThreadSignals::None, interruptible, place, tag);
    if (status == Status::Ok) {
        PiGraph::begin_propagate(*curr, *this, PiGraph::ADD_SINGLE_EDGE_OP);
    }

    take_new_owner_locked(locked, owner_changes);

    if (status != Status::Ok) {
        return ustl::some(status);
    }
    return ustl::none();
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::cancel_park_and_assign_owner_locked(Thread *const curr,
                                                         ParkAndAssignOwner const &locked) -> void {
    verify_owned();
    auto *const old_owner = m_owner;
    bool const owner_changes = old_owner != locked.new_owner;
    if (owner_changes && old_owner != nullptr && old_owner != curr &&
        old_owner != locked.stop_point) {
        PiGraph::unlock_chain_from(*old_owner, locked.stop_point);
    }

    if (locked.new_owner != nullptr) {
        PiGraph::unlock_chain_from(*locked.new_owner, nullptr);
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::park_with(Thread *const curr, time::Deadline const &deadline,
                               Interruptible const interruptible, ParkDecide const decide,
                               ParkCommit const on_commit, OnBackoff const on_backoff) -> Status {
    verify_owned();
    DEBUG_ASSERT(curr == Thread::Current::get());

    auto const attempt =
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<ustl::Option<Status>> {
        ChainGuard const pi_guard{node_lock(*curr)};
        ChainGuard queue_guard{node_lock(*this), ChainGuard::DEFER};
        if (!queue_guard.acquire_or_backoff()) {
            if (on_backoff) {
                on_backoff();
            }
            return Transaction::Action::Backoff;
        }

        auto const decision = decide();
        switch (decision.action) {
            case ParkDecision::Action::Done:
                return ustl::some(decision.status);
            case ParkDecision::Action::ClaimOwner:
                DEBUG_ASSERT(m_owner == nullptr && curr->waiter_state().wait_queue() == nullptr,
                             "the running thread takes an unowned queue");
                Transaction::finalize();
                PiGraph::begin_propagate(*this, *curr, PiGraph::ADD_SINGLE_EDGE_OP);
                if (on_commit) {
                    on_commit();
                }
                return ustl::some(Status::Ok);
            case ParkDecision::Action::Park: {
                auto const locked = lock_for_park_and_assign_owner_locked(curr, decision.owner);
                if (!locked) {
                    if (on_backoff) {
                        on_backoff();
                    }
                    return Transaction::Action::Backoff;
                }
                Transaction::finalize();
                if (on_commit) {
                    on_commit();
                }
                return park_and_assign_owner_locked(curr, deadline, *locked, interruptible,
                                                    decision.place, decision.tag);
            }
        }
        unreachable();
    };
    return park(curr, deadline, attempt);
}

auto OwnedWaitQueue::park_and_assign_owner(Thread *const curr, Thread *const new_owner,
                                           time::Deadline const &deadline,
                                           Interruptible const interruptible) -> Status {
    return park_with(
        curr, deadline, interruptible, [new_owner] { return ParkDecision::park(new_owner); }, {},
        [] { PARK_GIVE_WAYS.fetch_add(1, std::memory_order_relaxed); });
}

auto OwnedWaitQueue::park_give_ways() -> u64 {
    return PARK_GIVE_WAYS.load(std::memory_order_relaxed);
}

} // namespace ours::task
