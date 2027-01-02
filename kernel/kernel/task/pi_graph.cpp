/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/task/pi_graph.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <atomic>
#include <type_traits>

#include <gktl/counter.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>

using ours::sync::ChainGuard;

namespace ours::task {
namespace {
    using Transaction = kconcurrent::ChainLockTransaction;

    GKTL_COUNTER(PI_PROMOTIONS, "kernel.pi.adjustment.promotions");
    GKTL_COUNTER(PI_DEMOTIONS, "kernel.pi.adjustment.demotions");
    GKTL_COUNTER(PI_BASE_PROFILE_OVERRIDED, "kernel.pi.adjustment.base_profile_overrided");

    /// PiGraph::unpark_give_ways() and PiGraph::walks_ended_by_a_wake().
    std::atomic<u64> UNPARK_GIVE_WAYS{0};
    std::atomic<u64> WALKS_ENDED_BY_A_WAKE{0};

    auto node_lock(Thread &thread) -> sync::ChainLock & {
        return thread.get_pi_lock().lock();
    }

    auto node_lock(WaitQueueBase &queue) -> sync::ChainLock & {
        return queue.get_lock().lock();
    }

    auto next_in_pi_chain(Thread &thread) -> WaitQueueBase * {
        return thread.waiter_state().wait_queue();
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto next_in_pi_chain(WaitQueueBase &queue) -> Thread * {
        return PiGraph::owner_of(queue);
    }

    /// Whether |node| is one of the first |count| nodes after |start|, the ones a walk from |start|
    /// that took |count| locks holds.
    template <typename Applicant>
    TA_NO_THREAD_SAFETY_ANALYSIS auto walk_holds(Applicant *const start, usize const count,
                                                 void const *const node) -> bool {
        Thread *next_thread = nullptr;
        WaitQueueBase *next_queue = nullptr;
        if constexpr (std::is_same_v<Applicant, Thread>) {
            next_queue = next_in_pi_chain(*start);
        } else {
            next_thread = next_in_pi_chain(*start);
        }

        for (usize i = 0; i < count; ++i) {
            if (next_thread != nullptr) {
                if (static_cast<void const *>(next_thread) == node) {
                    return true;
                }
                next_queue = next_in_pi_chain(*next_thread);
                next_thread = nullptr;
            } else if (next_queue != nullptr) {
                if (static_cast<void const *>(next_queue) == node) {
                    return true;
                }
                next_thread = next_in_pi_chain(*next_queue);
                next_queue = nullptr;
            } else {
                return false;
            }
        }
        return false;
    }

    /// Applies one propagation delta to |inherited|, recomputing |min_deadline| across |sources|
    /// only when the withdrawn deadline could have been the active minimum.
    template <typename Sources, typename ProfileOf>
    auto apply_inherited_delta(InheritedProfile &inherited, Weight const delta_weight,
                               Utilization const delta_util, SchedDuration const added_min_deadline,
                               SchedDuration const lost_min_deadline, Sources const &sources,
                               ProfileOf &&profile_of) -> void {
        inherited.inherited_weight += delta_weight;
        inherited.uncapped_utilization += delta_util;
        if (inherited.uncapped_utilization <= Utilization{0}) {
            inherited.uncapped_utilization = Utilization{0};
            inherited.min_deadline = SchedDuration::max();
        } else if (lost_min_deadline <= inherited.min_deadline) {
            auto min_dl = SchedDuration::max();
            for (auto const &source: sources) {
                auto const &part = profile_of(source);
                if (part.uncapped_utilization > Utilization{0}) {
                    min_dl = std::min(min_dl, part.min_deadline);
                }
            }
            inherited.min_deadline = min_dl != SchedDuration::max()
                                         ? min_dl
                                         : std::min(inherited.min_deadline, added_min_deadline);
        } else {
            inherited.min_deadline = std::min(inherited.min_deadline, added_min_deadline);
        }
    }

    template <PiGraph::PropagateOp Op, typename Upstream, typename Target>
    auto notify_pi_graph_change(Upstream &upstream, Target &target) -> void {
        if constexpr (Op == PiGraph::PropagateOp::AddSingleEdge) {
            Scheduler::join_node_to_pi_graph(upstream, target);
        } else if constexpr (Op == PiGraph::PropagateOp::RemoveSingleEdge) {
            Scheduler::split_node_from_pi_graph(upstream, target);
        } else {
            Scheduler::upstream_thread_base_profile_changed(upstream, target);
        }
    }

    /// Profile values a thread lends downstream when blocking on an owned wait queue.
    [[nodiscard]]
    constexpr auto inheritable_of(Profile const &profile) -> InheritedProfile {
        if (!profile.base.inheritable) {
            return profile.inherited;
        }
        auto total_util = profile.inherited.uncapped_utilization;
        if (profile.base.discipline == Discipline::Deadline) {
            total_util += profile.base.deadline.utilization;
        }
        auto min_dl = SchedDuration::max();
        if (total_util > Utilization{0}) {
            min_dl = profile.inherited.min_deadline;
            if (profile.base.discipline == Discipline::Deadline) {
                min_dl = std::min(min_dl, profile.base.deadline.deadline);
            }
        }
        return InheritedProfile{
            .inherited_weight = profile.base.weight + profile.inherited.inherited_weight,
            .uncapped_utilization = total_util,
            .min_deadline = min_dl,
        };
    }

    /// Whether |total| is the sum of what |profile_of| says each of |sources| adds.
    template <typename Sources, typename ProfileOf>
    [[maybe_unused]]
    auto is_sum_of(InheritedProfile const &total, Sources const &sources, ProfileOf &&profile_of)
        -> bool {
        auto sum = InheritedProfile{};
        for (auto const &source: sources) {
            auto const part = profile_of(source);
            sum.inherited_weight += part.inherited_weight;
            sum.uncapped_utilization += part.uncapped_utilization;
            if (part.uncapped_utilization > Utilization{0}) {
                sum.min_deadline = std::min(sum.min_deadline, part.min_deadline);
            }
        }
        return sum == total;
    }

    template <typename Upstream, typename Downstream>
    constexpr static auto THREAD_TO_OWQ =
        std::is_same_v<Upstream, Thread> && std::is_same_v<Downstream, OwnedWaitQueue>;

} // namespace

auto WaitQueueBase::park_queued(Thread *thread, time::Deadline deadline) -> Status {
    using namespace time;
    DEBUG_ASSERT(Thread::Current::get() == thread);

    auto const use_timer = Deadline::infinite() != deadline;

    Timer timer;
    if (use_timer) {
        timer.activate(deadline, [thread](Timer *timer) {
            PiGraph::handle_timeout(timer, thread);
            return Timer::HandlerResult::Handled;
        });
    }

    Scheduler::park_thread(thread);

    if (use_timer) {
        timer.cancel();
    }
    return thread->waiter_state().status();
}

auto PiGraph::as_owned(WaitQueueBase *const queue) -> OwnedWaitQueue * {
    if (queue == nullptr || !queue->is_owned()) {
        return nullptr;
    }
    return static_cast<OwnedWaitQueue *>(queue);
}

auto PiGraph::owner_of(WaitQueueBase &queue) -> Thread * {
    DEBUG_ASSERT(queue.get_lock().lock().is_held());
    if (auto *const owned = as_owned(&queue); owned != nullptr) {
        return owned->m_owner;
    }
    return nullptr;
}

auto PiGraph::acquire_chain_lock(sync::ChainLock &lock, bool const wait_for_younger)
    -> sync::ChainLock::Result {
    using Result = sync::ChainLock::Result;
    if (wait_for_younger) {
        return lock.acquire_in_chain();
    }
    auto const result = lock.try_acquire();
    return result == Result::Retry ? Result::Backoff : result;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto PiGraph::try_unpark_waiter(Thread *thread, Status status) -> bool {
    thread->get_pi_lock().assert_held();
    auto &waiter = thread->waiter_state();
    auto *const wq = waiter.wait_queue();
    if (wq == nullptr) {
        return true;
    }
    DEBUG_ASSERT(thread->is_state_parked());

    // The walk from the thread, in the transaction that holds its lock: this
    // queue, and for an owned queue the chain after it, which taking the
    // thread's edge back writes. It waits only for a younger holder, which
    // gives way, and answers Backoff for an older one: a walk along the
    // inheritance chain takes the queue before the thread, and one that holds
    // the queue and waits for the thread would wait for us while we waited
    // for it. So we give the thread's lock up instead, and the caller begins
    // again once the walk has let go.
    auto const chain = lock_chain<LockingBehavior::StopAtCycle>(thread);
    if (chain.result != sync::ChainLock::Result::Ok) {
        UNPARK_GIVE_WAYS.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Gone from the queue: a plain queue's notify took it off under the queue's
    // lock alone, and the walk, finding it gone once it held the queue, let go
    // of the queue and holds nothing. That wake is the thread's.
    if (waiter.wait_queue() != wq) {
        return true;
    }

    [[maybe_unused]]
    auto const dequeued = wq->dequeue_waiter_locked(waiter, status);
    DEBUG_ASSERT(dequeued);
    if (auto *const owq = as_owned(wq); owq != nullptr) {
        begin_propagate(*thread, *owq, REMOVE_SINGLE_EDGE_OP, chain.cycle_at);
        unlock_chain(owq, chain.stop_point());
    }
    node_lock(*wq).release();

    // What a waiter added to an owned queue is taken back with the queue and
    // the chain after it held, before the queue's lock went: here only the
    // queue's lock is gone, and nothing of the chain may be written.
    DEBUG_ASSERT(!thread->pi_state().m_has_upstream_edge,
                 "a waiter's edge is taken back under the chain before it is woken");
    waiter.wake_from_queue(thread, status);
    return true;
}

auto PiGraph::unpark_give_ways() -> u64 {
    return UNPARK_GIVE_WAYS.load(std::memory_order_relaxed);
}

auto PiGraph::walks_ended_by_a_wake() -> u64 {
    return WALKS_ENDED_BY_A_WAKE.load(std::memory_order_relaxed);
}

auto PiGraph::profile_of(Thread &thread) -> Profile const & {
    return thread.scheduler_state().m_profile;
}

/// Wakes a waiter whose deadline has passed, with Status::TimeOut.
///
/// The PI lock is only tried, and the attempt ends once cancel() has marked the
/// timer: there is nothing left to time out, and the woken thread, which spins
/// in cancel() until this handler returns, does not wait for whoever holds its
/// lock. Interrupts are off already: timer handlers run from the tick.
auto PiGraph::handle_timeout(time::Timer *timer, Thread *thread) -> void {
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
        ChainGuard pi_guard{node_lock(*thread), ChainGuard::DEFER};
        if (timer->trylock_or_cancel(pi_guard)) {
            return Transaction::Done{};
        }

        if (!try_unpark_waiter(thread, Status::TimeOut)) {
            return Transaction::Action::Backoff;
        }
        return Transaction::Done{};
    };
    Transaction::until_done(ours::sync::NoIrqSave, attempt);
}

/// Drops every ownership edge leaving |thread|. Its exit does this
/// (Thread::Current::exit()), before its storage can go back: an OwnedWaitQueue
/// still pointing at it would hand that dead pointer to the next propagation
/// that walks through the queue.
TA_NO_THREAD_SAFETY_ANALYSIS
auto PiGraph::disown_all_queues(Thread *thread) -> void {
    auto const disown_one = [thread]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<bool> {
        ChainGuard const guard{node_lock(*thread)};
        auto &owned = thread->pi_state().m_owned_wait_queues;
        if (owned.empty()) {
            return false;
        }

        auto &owq = *owned.front();
        ChainGuard queue_guard{node_lock(owq), ChainGuard::DEFER};
        if (!queue_guard.acquire_or_backoff()) {
            return Transaction::Action::Backoff;
        }
        Transaction::finalize();

        begin_propagate(owq, *thread, REMOVE_SINGLE_EDGE_OP);
        return true;
    };

    while (Transaction::until_done(lockdep::IrqSaveAndPreemptDisable, disown_one)) {
    }
}

auto PiGraph::override_thread_base_profile(Thread *thread, BaseProfile const &profile) -> void {
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
        ChainGuard const guard{node_lock(*thread)};

        auto &waiter = thread->waiter_state();
        auto &pi = thread->pi_state();
        auto *const owq = as_owned(waiter.wait_queue());
        bool const passes_on = owq != nullptr && pi.m_has_upstream_edge;
        bool const locks_chain = waiter.wait_queue() != nullptr;

        PiChainLock chain{sync::ChainLock::Result::Ok, nullptr, false};
        if (locks_chain) {
            chain = lock_chain<LockingBehavior::StopAtCycle>(thread);
            if (chain.result != sync::ChainLock::Result::Ok) {
                return Transaction::Action::Backoff;
            }

            DEBUG_ASSERT(!passes_on || waiter.wait_queue() == owq,
                         "a waiter leaves an owned queue only under its own PI lock");
        }

        Transaction::finalize();

        auto &context = thread->scheduler_state();
        context.m_profile.base = profile;
        Scheduler::thread_base_profile_changed(*thread);

        if (passes_on) {
            InheritedProfile const added = inheritable_of(context.m_profile);
            InheritedProfile const lost = pi.m_contribution;
            pi.m_contribution = added;
            complete_propagate(*thread, *owq, &added, &lost, BASE_PROFILE_OVERRIDED_OP,
                               chain.cycle_at);
        }
        if (locks_chain) {
            unlock_chain(thread, chain.stop_point());
        }
        return Transaction::Done{};
    };
    Transaction::until_done(lockdep::IrqSaveAndPreemptDisable, attempt);
    PI_BASE_PROFILE_OVERRIDED.add(1);
}

template <PiGraph::PropagateOp Op, typename Upstream, typename Downstream>
    requires PropagatingStream<Upstream, Downstream>
auto PiGraph::begin_propagate(Upstream &upstream, Downstream &downstream, PropagateTag<Op> op,
                              void const *const cycle_at) -> void {
    static_assert(Op != PropagateOp::BaseProfileOverrided);

    InheritedProfile added;
    InheritedProfile lost;
    if constexpr (THREAD_TO_OWQ<Upstream, Downstream>) {
        Thread &thread = upstream;
        auto &pi = thread.pi_state();

        if constexpr (Op == PropagateOp::AddSingleEdge) {
            DEBUG_ASSERT(thread.waiter_state().wait_queue() == &downstream,
                         "an edge is added to the queue the thread waits in");
            DEBUG_ASSERT(!pi.m_has_upstream_edge, "a waiter adds its profile once");
            pi.m_contribution = inheritable_of(thread.scheduler_state().m_profile);
            pi.m_has_upstream_edge = true;
            added = pi.m_contribution;
        } else {
            lost = pi.m_contribution;
            pi.m_contribution = InheritedProfile{};
            pi.m_has_upstream_edge = false;
        }
    } else {
        OwnedWaitQueue &owq = upstream;
        Thread &thread = downstream;

        if constexpr (Op == PropagateOp::AddSingleEdge) {
            owq.set_owner(&thread);
            added = owq.m_ipv;
        } else {
            owq.reset_owner();
            lost = owq.m_ipv;
        }
    }

    complete_propagate(upstream, downstream, &added, &lost, op, cycle_at);
}

template <PiGraph::PropagateOp Op, typename Upstream, typename Downstream>
    requires PropagatingStream<Upstream, Downstream>
auto PiGraph::complete_propagate(Upstream &upstream, Downstream &downstream,
                                 InheritedProfile const *added, InheritedProfile const *lost,
                                 PropagateTag<Op>, void const *const cycle_at) -> void {
    auto delta_weight = Weight{};
    auto delta_util = Utilization{};
    auto added_min_deadline = SchedDuration::max();
    auto lost_min_deadline = SchedDuration::max();
    if (added != nullptr) {
        delta_weight += added->inherited_weight;
        delta_util += added->uncapped_utilization;
        added_min_deadline = added->min_deadline;
    }
    if (lost != nullptr) {
        delta_weight -= lost->inherited_weight;
        delta_util -= lost->uncapped_utilization;
        lost_min_deadline = lost->min_deadline;
    }
    if (delta_weight == Weight{} && delta_util == Utilization{} &&
        added_min_deadline == lost_min_deadline) {
        return;
    }

    Thread *thread = nullptr;
    OwnedWaitQueue *queue = nullptr;
    if constexpr (THREAD_TO_OWQ<Upstream, Downstream>) {
        queue = &downstream;
    } else {
        thread = &downstream;
    }

    void const *const origin = &upstream;
    bool met_cycle_node = false;

    while (thread != nullptr || queue != nullptr) {
        void const *node = queue;
        if (thread != nullptr) {
            node = thread;
        }
        if (node == cycle_at) {
            if (node == origin || met_cycle_node) {
                break;
            }
            met_cycle_node = true;
        }

        if (queue != nullptr) {
            auto &owq = *queue;
            queue = nullptr;
            owq.get_lock().assert_held();

            auto const waiter_profile = [](WaiterState const &waiter) -> InheritedProfile {
                auto const &pi = Thread::of(&waiter)->pi_state();
                return pi.m_has_upstream_edge ? pi.m_contribution : InheritedProfile{};
            };
            apply_inherited_delta(owq.m_ipv, delta_weight, delta_util, added_min_deadline,
                                  lost_min_deadline, owq.m_waiters, waiter_profile);
            notify_pi_graph_change<Op>(upstream, owq);
            DEBUG_ASSERT(cycle_at != nullptr || is_sum_of(owq.m_ipv, owq.m_waiters, waiter_profile),
                         "a queue's profile is its waiters' profiles");

            thread = owq.m_owner;
            continue;
        }

        auto &target = *thread;
        thread = nullptr;
        target.get_pi_lock().assert_held();

        auto &profile = target.scheduler_state().m_profile;
        auto &pi = target.pi_state();
        auto const owned_profile = [](OwnedWaitQueue const &owned) -> InheritedProfile const & {
            return owned.m_ipv;
        };
        apply_inherited_delta(profile.inherited, delta_weight, delta_util, added_min_deadline,
                              lost_min_deadline, pi.m_owned_wait_queues, owned_profile);
        notify_pi_graph_change<Op>(upstream, target);
        if (delta_util > Utilization{} ||
            (delta_util == Utilization{} && delta_weight > Weight{})) {
            PI_PROMOTIONS.add(1);
        } else if (delta_util < Utilization{} ||
                   (delta_util == Utilization{} && delta_weight < Weight{})) {
            PI_DEMOTIONS.add(1);
        }
        DEBUG_ASSERT(cycle_at != nullptr ||
                         is_sum_of(profile.inherited, pi.m_owned_wait_queues, owned_profile),
                     "a thread's inherited profile is its owned queues' profiles");

        auto &waiter = target.waiter_state();
        auto *const waits_in = as_owned(waiter.wait_queue());
        if (waits_in == nullptr || !pi.m_has_upstream_edge) {
            break;
        }
        auto const next_contrib = inheritable_of(profile);
        auto const prev_contrib = pi.m_contribution;
        pi.m_contribution = next_contrib;
        delta_weight = next_contrib.inherited_weight - prev_contrib.inherited_weight;
        delta_util = next_contrib.uncapped_utilization - prev_contrib.uncapped_utilization;
        added_min_deadline = next_contrib.min_deadline;
        lost_min_deadline = prev_contrib.min_deadline;
        if (delta_weight == Weight{} && delta_util == Utilization{} &&
            added_min_deadline == lost_min_deadline) {
            break;
        }
        queue = waits_in;
    }
}

template <PiGraph::LockingBehavior Behavior, typename Applicant>
TA_NO_THREAD_SAFETY_ANALYSIS auto PiGraph::lock_chain(Applicant *const start, Waiting const waiting)
    -> PiChainLock {
    using Result = sync::ChainLock::Result;

    auto &start_lock = node_lock(*start);
    DEBUG_ASSERT(start_lock.is_held(), "a chain is walked from a node whose lock is held");

    Thread *next_thread = nullptr;
    WaitQueueBase *next_queue = nullptr;
    Thread *waiter = nullptr;
    if constexpr (std::is_same_v<Applicant, Thread>) {
        next_queue = next_in_pi_chain(*start);
        waiter = start;
    } else {
        next_thread = next_in_pi_chain(*start);
    }

    usize taken = 0;
    bool const wait_for_younger = waiting == Waiting::ForYounger;

    while (next_thread != nullptr || next_queue != nullptr) {
        void const *node = nullptr;
        auto result = Result::Ok;
        if (next_thread != nullptr) {
            node = next_thread;
            result = acquire_chain_lock(node_lock(*next_thread), wait_for_younger);
            if (result == Result::Ok) {
                ++taken;
                waiter = next_thread;
                next_queue = next_in_pi_chain(*next_thread);
                next_thread = nullptr;
            }
        } else {
            node = next_queue;
            auto &queue_lock = node_lock(*next_queue);
            result = acquire_chain_lock(queue_lock, wait_for_younger);
            if (result == Result::Ok) {
                if (waiter->waiter_state().wait_queue() != next_queue) {
                    queue_lock.release();
                    WALKS_ENDED_BY_A_WAKE.fetch_add(1, std::memory_order_relaxed);
                    return PiChainLock{Result::Ok, nullptr, false};
                }
                ++taken;
                next_thread = next_in_pi_chain(*next_queue);
                next_queue = nullptr;
            }
        }

        if (result == Result::Ok) {
            continue;
        }

        bool const walk_took = result == Result::Cycle && walk_holds(start, taken, node);
        if constexpr (Behavior == LockingBehavior::StopAtCycle) {
            if (result == Result::Cycle) {
                return PiChainLock{Result::Ok, node, walk_took};
            }
        }

        void const *stop = node;
        if (walk_took) {
            stop = nullptr;
        }
        unlock_chain(start, stop);
        return PiChainLock{result, nullptr, false};
    }

    return PiChainLock{Result::Ok, nullptr, false};
}

template <typename Applicant>
TA_NO_THREAD_SAFETY_ANALYSIS auto PiGraph::unlock_chain(Applicant *const start,
                                                        void const *const stop_point) -> void {
    auto &start_lock = node_lock(*start);
    DEBUG_ASSERT(start_lock.is_held(), "a chain is released from a node whose lock is held");

    Thread *next_thread = nullptr;
    WaitQueueBase *next_queue = nullptr;
    if constexpr (std::is_same_v<Applicant, Thread>) {
        next_queue = next_in_pi_chain(*start);
    } else {
        next_thread = next_in_pi_chain(*start);
    }

    auto const is_ours = [&](void const *node, sync::ChainLock &lock) -> bool {
        return node != stop_point && node != static_cast<void const *>(start) &&
               lock.is_held_by_transaction();
    };

    while (true) {
        if (next_thread != nullptr) {
            auto &lock = node_lock(*next_thread);
            if (!is_ours(next_thread, lock)) {
                return;
            }
            auto *const released = next_thread;
            next_queue = next_in_pi_chain(*released);
            next_thread = nullptr;
            lock.release();
        } else if (next_queue != nullptr) {
            auto &lock = node_lock(*next_queue);
            if (!is_ours(next_queue, lock)) {
                return;
            }
            auto *const released = next_queue;
            next_thread = next_in_pi_chain(*released);
            next_queue = nullptr;
            lock.release();
        } else {
            return;
        }
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto PiGraph::unlock_chain_from(Thread &head, void const *const stop_point) -> void {
    unlock_chain(&head, stop_point);
    node_lock(head).release();
}

template auto PiGraph::begin_propagate(Thread &, OwnedWaitQueue &, decltype(ADD_SINGLE_EDGE_OP),
                                       void const *) -> void;
template auto PiGraph::begin_propagate(Thread &, OwnedWaitQueue &, decltype(REMOVE_SINGLE_EDGE_OP),
                                       void const *) -> void;
template auto PiGraph::begin_propagate(OwnedWaitQueue &, Thread &, decltype(ADD_SINGLE_EDGE_OP),
                                       void const *) -> void;
template auto PiGraph::begin_propagate(OwnedWaitQueue &, Thread &, decltype(REMOVE_SINGLE_EDGE_OP),
                                       void const *) -> void;

template auto PiGraph::lock_chain<PiGraph::LockingBehavior::RefuseCycle, Thread>(Thread *, Waiting)
    -> PiGraph::PiChainLock;
template auto PiGraph::lock_chain<PiGraph::LockingBehavior::RefuseCycle, OwnedWaitQueue>(
    OwnedWaitQueue *, Waiting) -> PiGraph::PiChainLock;
template auto PiGraph::lock_chain<PiGraph::LockingBehavior::StopAtCycle, Thread>(Thread *, Waiting)
    -> PiGraph::PiChainLock;
template auto PiGraph::lock_chain<PiGraph::LockingBehavior::StopAtCycle, OwnedWaitQueue>(
    OwnedWaitQueue *, Waiting) -> PiGraph::PiChainLock;
template auto PiGraph::unlock_chain(Thread *, void const *) -> void;
template auto PiGraph::unlock_chain(OwnedWaitQueue *, void const *) -> void;

} // namespace ours::task
