/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <algorithm>
#include <atomic>
#include <type_traits>
#include <utility>

#include <gktl/counter.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>

using ours::sync::ChainGuard;

namespace ours::task {
namespace {
    using Transaction = kconcurrent::ChainLockTransaction;

    GKTL_COUNTER(PI_PROMOTIONS, "kernel.pi.adjustment.promotions");
    GKTL_COUNTER(PI_DEMOTIONS, "kernel.pi.adjustment.demotions");
    GKTL_COUNTER(PI_BASE_PROFILE_OVERRIDED, "kernel.pi.adjustment.base_profile_overrided");

    /// OwnedWaitQueue::park_give_ways() and OwnedWaitQueue::walks_ended_by_a_wake().
    std::atomic<u64> PARK_GIVE_WAYS{0};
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
        return queue.owner();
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

    /// Profile values a thread lends downstream when blocking on an owned wait queue.
    [[nodiscard]]
    constexpr auto inheritable_of(Profile const &profile) -> InheritedProfile {
        if (!profile.base.inheritable) {
            return profile.inherited;
        }
        auto total_util = profile.inherited.uncapped_utilization;
        if (profile.base.discipline == DisciplineKind::Deadline) {
            total_util += profile.base.deadline.utilization;
        }
        auto min_dl = SchedDuration::max();
        if (total_util > Utilization{0}) {
            min_dl = profile.inherited.min_deadline;
            if (profile.base.discipline == DisciplineKind::Deadline) {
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

    auto const chain = lock_pi_chain_common<LockingBehavior::StopAtCycle>(this);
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
        auto const result = acquire_chain_lock(node_lock(*thread), wait_for_younger);
        if (result != Result::Ok) {
            ASSERT(result == Result::Backoff, "a waiter is not on its queue owner's chain");
            while (!threads.empty()) {
                auto *const locked = &*threads.front();
                threads.pop_front();
                node_lock(*locked).release();
            }
            unlock_pi_chain_common(this, nullptr);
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

    auto woken_onto = INVALID_CPU_NUM;
    Thread *new_owner = nullptr;
    while (!threads.empty()) {
        auto *const thread = &*threads.front();
        threads.pop_front();
        DEBUG_ASSERT(node_lock(*thread).is_held(), "a thread is woken under its PI lock");

        auto _ = hook.on_notify();
        [[maybe_unused]]
        auto const dequeued = dequeue_waiter_locked(thread->waiter_state(), Status::Ok);
        DEBUG_ASSERT(dequeued,
                     "a waiter stays in its queue while its lock and the queue's are held");
        // Keep the old owner attached while each woken waiter splits its edge so the sink charges
        // its CPU and returns burned CBS budget directly to the departing waiter.
        begin_propagate(*thread, *this, REMOVE_SINGLE_EDGE_OP);

        if (option == WakeOption::AssignOwner && !is_empty()) {
            DEBUG_ASSERT(new_owner == nullptr, "a wake makes one thread the owner");
            new_owner = thread;
            continue;
        }

        woken_onto = thread->waiter_state().wake_from_queue(thread, Status::Ok);
        node_lock(*thread).release();
    }

    if (auto *const old_owner = m_owner; old_owner != nullptr) {
        begin_propagate(*this, *old_owner, REMOVE_SINGLE_EDGE_OP);
        unlock_chain_from(*old_owner, nullptr);
    }

    if (new_owner != nullptr) {
        DEBUG_ASSERT(m_owner == nullptr, "the old owner was dropped before assigning the new one");
        begin_propagate(*this, *new_owner, ADD_SINGLE_EDGE_OP);
        woken_onto = new_owner->waiter_state().wake_from_queue(new_owner, Status::Ok);
        node_lock(*new_owner).release();
    }
    return woken_onto;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::wake_threads(usize const max_wake, INotifyRequeueHook &hook,
                                  WakeOption const option) -> usize {
    verify_owned();
    ASSERT(option != WakeOption::AssignOwner || max_wake <= 1,
           "a wake that assigns the owner wakes one thread");

    return Transaction::until_done(
        lockdep::IrqSaveAndPreemptDisable,
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<usize> {
            ChainGuard const queue_guard{node_lock(*this)};
            auto threads = lock_for_wake_operation_locked<Thread::UnparkList>(max_wake, hook);
            if (!threads) {
                return Transaction::Action::Backoff;
            }
            Transaction::finalize();

            auto const count = threads->size();
            wake_threads_locked(std::move(*threads), hook, option);
            return count;
        });
}

template auto
OwnedWaitQueue::lock_for_wake_operation_locked<Thread::UnparkList>(usize, INotifyRequeueHook &)
    -> ustl::Option<Thread::UnparkList>;
template auto OwnedWaitQueue::wake_threads_locked(Thread::UnparkList, INotifyRequeueHook &,
                                                  WakeOption) -> CpuNum;

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::claim_owner_locked(Thread *const curr) -> void {
    verify_owned();
    DEBUG_ASSERT(curr == Thread::Current::get());
    DEBUG_ASSERT(node_lock(*this).is_held() && node_lock(*curr).is_held(),
                 "claiming ownership requires the queue's lock and the thread's PI lock");
    DEBUG_ASSERT(m_owner == nullptr && curr->waiter_state().wait_queue() == nullptr,
                 "the running thread takes an unowned queue");
    begin_propagate(*this, *curr, ADD_SINGLE_EDGE_OP);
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

auto OwnedWaitQueue::earliest_deadline_finish() -> SchedTime {
    if (m_waiters.empty()) {
        return SchedTime::max();
    }
    auto const &key = m_waiters.begin()->queue_key();
    return key.discipline == DisciplineKind::Deadline ? key.finish : SchedTime::max();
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
        auto const head = acquire_chain_lock(node_lock(*old_owner), waiting == Waiting::ForYounger);
        if (head == Result::Backoff) {
            return ustl::err(ReplacementError::Backoff);
        }
        if (head == Result::Cycle) {
            ASSERT(waiting == Waiting::Never,
                   "the transaction holds no owner's lock but the parking thread's");
            return ustl::ok(static_cast<void const *>(old_owner));
        }

        auto const chain = lock_pi_chain_common<LockingBehavior::StopAtCycle>(old_owner, waiting);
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
            auto const chain = lock_pi_chain_common<LockingBehavior::RefuseCycle>(&head);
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
                unlock_chain_from(head, nullptr);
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

    begin_propagate(*this, *old_owner, REMOVE_SINGLE_EDGE_OP);

    if (old_owner != blocking_thread && old_owner != replacement.stop_point) {
        unlock_chain_from(*old_owner, replacement.stop_point);
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::take_new_owner_locked(OwnerReplacement const &replacement,
                                           bool const owner_changes) -> void {
    if (!owner_changes) {
        if (m_owner != nullptr) {
            unlock_chain_from(*m_owner, nullptr);
        }
        return;
    }

    DEBUG_ASSERT(m_owner == nullptr, "the old owner goes first");
    if (replacement.new_owner != nullptr) {
        begin_propagate(*this, *replacement.new_owner, ADD_SINGLE_EDGE_OP);
        unlock_chain_from(*replacement.new_owner, nullptr);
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
    // Attach the new owner before parking |curr| so |curr|'s PI edge walks straight into
    // |new_owner| without passing through an unowned queue state.
    if (owner_changes && locked.new_owner != nullptr) {
        begin_propagate(*this, *locked.new_owner, ADD_SINGLE_EDGE_OP);
    }

    auto const status =
        park_thread_preamble_locked(curr, deadline, ThreadSignals::None, interruptible, place, tag);
    if (status == Status::Ok) {
        begin_propagate(*curr, *this, ADD_SINGLE_EDGE_OP);
    }

    if (m_owner != nullptr) {
        unlock_chain_from(*m_owner, nullptr);
    }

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
        unlock_chain_from(*old_owner, locked.stop_point);
    }

    if (locked.new_owner != nullptr) {
        unlock_chain_from(*locked.new_owner, nullptr);
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::park_and_assign_owner(Thread *const curr, Thread *const new_owner,
                                           time::Deadline const &deadline,
                                           Interruptible const interruptible) -> Status {
    verify_owned();
    DEBUG_ASSERT(curr == Thread::Current::get());

    auto const attempt =
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<ustl::Option<Status>> {
        ChainGuard const pi_guard{node_lock(*curr)};
        ChainGuard queue_guard{node_lock(*this), ChainGuard::DEFER};
        if (!queue_guard.acquire_or_backoff()) {
            PARK_GIVE_WAYS.fetch_add(1, std::memory_order_relaxed);
            return Transaction::Action::Backoff;
        }
        auto const locked = lock_for_park_and_assign_owner_locked(curr, new_owner);
        if (!locked) {
            PARK_GIVE_WAYS.fetch_add(1, std::memory_order_relaxed);
            return Transaction::Action::Backoff;
        }
        Transaction::finalize();

        return park_and_assign_owner_locked(curr, deadline, *locked, interruptible);
    };
    return park_transaction(curr, deadline, attempt);
}

auto OwnedWaitQueue::park_give_ways() -> u64 {
    return PARK_GIVE_WAYS.load(std::memory_order_relaxed);
}

auto OwnedWaitQueue::walks_ended_by_a_wake() -> u64 {
    return WALKS_ENDED_BY_A_WAKE.load(std::memory_order_relaxed);
}

auto OwnedWaitQueue::profile_of(Thread &thread) -> Profile const & {
    return thread.scheduler_state().m_profile;
}

auto OwnedWaitQueue::acquire_chain_lock(sync::ChainLock &lock, bool const wait_for_younger)
    -> sync::ChainLock::Result {
    using Result = sync::ChainLock::Result;
    if (wait_for_younger) {
        return lock.acquire_in_chain();
    }
    auto const result = lock.try_acquire();
    return result == Result::Retry ? Result::Backoff : result;
}

/// Drops every ownership edge leaving |thread|. Its exit does this (Thread::Current::exit()),
/// before its storage can go back: an OwnedWaitQueue still pointing at it would hand that dead
/// pointer to the next propagation that walks through the queue.
TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::disown_all_queues(Thread *thread) -> void {
    auto const disown_one = [thread]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<bool> {
        ChainGuard const guard{node_lock(*thread)};
        if (thread->m_owned_wait_queues.empty()) {
            return false;
        }

        auto &owq = *thread->m_owned_wait_queues.front();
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

auto OwnedWaitQueue::override_thread_base_profile(Thread *thread, BaseProfile const &profile)
    -> void {
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
        ChainGuard const guard{node_lock(*thread)};

        auto &waiter = thread->waiter_state();
        auto *const raw_queue = waiter.wait_queue();
        auto *const owq = raw_queue != nullptr ? raw_queue->as_owned() : nullptr;
        bool const locks_chain = raw_queue != nullptr;

        PiChainLock chain{sync::ChainLock::Result::Ok, nullptr, false};
        if (locks_chain) {
            chain = lock_pi_chain_common<LockingBehavior::StopAtCycle>(thread);
            if (chain.result != sync::ChainLock::Result::Ok) {
                return Transaction::Action::Backoff;
            }

            DEBUG_ASSERT(owq == nullptr || waiter.wait_queue() == owq,
                         "a waiter leaves an owned queue only under its own PI lock");
        }

        Transaction::finalize();

        auto &context = thread->scheduler_state();
        InheritedProfile const lost = inheritable_of(context.m_profile);
        context.m_profile.base = profile;
        Scheduler::thread_base_profile_changed(*thread);
        if (raw_queue != nullptr) {
            raw_queue->get_lock().assert_held();
            raw_queue->requeue_waiter_locked(thread);
        }

        if (owq != nullptr) {
            InheritedProfile const added = inheritable_of(context.m_profile);
            complete_propagate(*thread, *owq, &added, &lost, BASE_PROFILE_OVERRIDED_OP);
        }
        if (locks_chain) {
            unlock_pi_chain_common(thread, chain.stop_point());
        }
        return Transaction::Done{};
    };
    Transaction::until_done(lockdep::IrqSaveAndPreemptDisable, attempt);
    PI_BASE_PROFILE_OVERRIDED.add(1);
}

template <OwnedWaitQueue::PropagateOp Op, typename Upstream, typename Downstream>
    requires PropagatingStream<Upstream, Downstream>
auto OwnedWaitQueue::begin_propagate(Upstream &upstream, Downstream &downstream,
                                     PropagateTag<Op> op) -> void {
    static_assert(Op != PropagateOp::BaseProfileOverrided);

    InheritedProfile added;
    InheritedProfile lost;
    if constexpr (THREAD_TO_OWQ<Upstream, Downstream>) {
        Thread &thread = upstream;
        if constexpr (Op == PropagateOp::AddSingleEdge) {
            DEBUG_ASSERT(thread.waiter_state().wait_queue() == &downstream,
                         "an edge is added to the queue the thread waits in");
            added = inheritable_of(thread.scheduler_state().m_profile);
        } else {
            DEBUG_ASSERT(thread.waiter_state().wait_queue() == nullptr,
                         "a waiter is dequeued before its edge is removed");
            lost = inheritable_of(thread.scheduler_state().m_profile);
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

    complete_propagate(upstream, downstream, &added, &lost, op);
}

template <OwnedWaitQueue::PropagateOp Op, typename Upstream, typename Downstream>
    requires PropagatingStream<Upstream, Downstream>
auto OwnedWaitQueue::complete_propagate(Upstream &upstream, Downstream &downstream,
                                        InheritedProfile const *added, InheritedProfile const *lost,
                                        PropagateTag<Op>) -> void {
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

    auto const notify_thread = [&](Thread &target) {
        target.get_pi_lock().assert_held();
        if constexpr (Op == PropagateOp::AddSingleEdge) {
            if constexpr (THREAD_TO_OWQ<Upstream, Downstream>) {
                Scheduler::pi_edge_joined(target, &upstream);
            } else {
                upstream.get_lock().assert_held();
                Scheduler::pi_edge_joined(target, nullptr, upstream.earliest_deadline_finish());
            }
        } else if constexpr (Op == PropagateOp::RemoveSingleEdge) {
            if constexpr (THREAD_TO_OWQ<Upstream, Downstream>) {
                Scheduler::pi_edge_split(target, &upstream);
            } else {
                Scheduler::pi_edge_split(target, nullptr);
            }
        } else {
            Scheduler::upstream_thread_base_profile_changed(upstream, target);
        }
    };

    Thread *thread = nullptr;
    OwnedWaitQueue *queue = nullptr;
    if constexpr (THREAD_TO_OWQ<Upstream, Downstream>) {
        queue = &downstream;
    } else {
        thread = &downstream;
    }

    while (thread != nullptr || queue != nullptr) {
        if (queue != nullptr) {
            auto &owq = *queue;
            queue = nullptr;
            owq.get_lock().assert_held();

            auto const waiter_profile = [](WaiterState const &waiter) -> InheritedProfile {
                return inheritable_of(Thread::of(&waiter)->scheduler_state().m_profile);
            };
            apply_inherited_delta(owq.m_ipv, delta_weight, delta_util, added_min_deadline,
                                  lost_min_deadline, owq.m_waiters, waiter_profile);
            DEBUG_ASSERT(is_sum_of(owq.m_ipv, owq.m_waiters, waiter_profile),
                         "a queue's profile is its waiters' profiles");

            thread = owq.m_owner;
            continue;
        }

        auto &target = *thread;
        thread = nullptr;
        target.get_pi_lock().assert_held();

        auto &profile = target.scheduler_state().m_profile;
        auto const prev_contrib = inheritable_of(profile);
        auto const owned_profile = [](OwnedWaitQueue const &owned) -> InheritedProfile const & {
            return owned.m_ipv;
        };
        apply_inherited_delta(profile.inherited, delta_weight, delta_util, added_min_deadline,
                              lost_min_deadline, target.m_owned_wait_queues, owned_profile);
        notify_thread(target);
        if (auto *const raw_queue = target.waiter_state().wait_queue(); raw_queue != nullptr) {
            raw_queue->get_lock().assert_held();
            raw_queue->requeue_waiter_locked(&target);
        }
        if (delta_util > Utilization{} ||
            (delta_util == Utilization{} && delta_weight > Weight{})) {
            PI_PROMOTIONS.add(1);
        } else if (delta_util < Utilization{} ||
                   (delta_util == Utilization{} && delta_weight < Weight{})) {
            PI_DEMOTIONS.add(1);
        }
        DEBUG_ASSERT(is_sum_of(profile.inherited, target.m_owned_wait_queues, owned_profile),
                     "a thread's inherited profile is its owned queues' profiles");

        auto *const raw_queue = target.waiter_state().wait_queue();
        auto *const waits_in = raw_queue != nullptr ? raw_queue->as_owned() : nullptr;
        if (waits_in == nullptr) {
            break;
        }
        auto const next_contrib = inheritable_of(profile);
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

template <OwnedWaitQueue::LockingBehavior Behavior, typename Applicant>
TA_NO_THREAD_SAFETY_ANALYSIS auto OwnedWaitQueue::lock_pi_chain_common(Applicant *const start,
                                                                       Waiting const waiting)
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
        unlock_pi_chain_common(start, stop);
        return PiChainLock{result, nullptr, false};
    }

    return PiChainLock{Result::Ok, nullptr, false};
}

template <typename Applicant>
TA_NO_THREAD_SAFETY_ANALYSIS auto
OwnedWaitQueue::unlock_pi_chain_common(Applicant *const start, void const *const stop_point)
    -> void {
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
auto OwnedWaitQueue::unlock_chain_from(Thread &head, void const *const stop_point) -> void {
    unlock_pi_chain_common(&head, stop_point);
    node_lock(head).release();
}

template auto OwnedWaitQueue::begin_propagate(Thread &, OwnedWaitQueue &,
                                              decltype(ADD_SINGLE_EDGE_OP)) -> void;
template auto OwnedWaitQueue::begin_propagate(Thread &, OwnedWaitQueue &,
                                              decltype(REMOVE_SINGLE_EDGE_OP)) -> void;
template auto OwnedWaitQueue::begin_propagate(OwnedWaitQueue &, Thread &,
                                              decltype(ADD_SINGLE_EDGE_OP)) -> void;
template auto OwnedWaitQueue::begin_propagate(OwnedWaitQueue &, Thread &,
                                              decltype(REMOVE_SINGLE_EDGE_OP)) -> void;

template auto
OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::RefuseCycle, Thread>(Thread *,
                                                                                           Waiting)
    -> OwnedWaitQueue::PiChainLock;
template auto
OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::RefuseCycle, OwnedWaitQueue>(
    OwnedWaitQueue *, Waiting) -> OwnedWaitQueue::PiChainLock;
template auto
OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::StopAtCycle, Thread>(Thread *,
                                                                                           Waiting)
    -> OwnedWaitQueue::PiChainLock;
template auto
OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::StopAtCycle, OwnedWaitQueue>(
    OwnedWaitQueue *, Waiting) -> OwnedWaitQueue::PiChainLock;
template auto OwnedWaitQueue::unlock_pi_chain_common(Thread *, void const *) -> void;
template auto OwnedWaitQueue::unlock_pi_chain_common(OwnedWaitQueue *, void const *) -> void;

} // namespace ours::task
