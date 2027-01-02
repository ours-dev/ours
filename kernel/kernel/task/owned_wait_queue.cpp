#include <ours/lockdep.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <atomic>
#include <type_traits>
#include <utility>

#include <arch/spin_hint.hpp>
#include <concurrent/chain_lock.hpp>
#include <gktl/counter.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ustl/util/tuple.hpp>

using ours::sync::ChainGuard;
using ours::task::BaseProfile;
using ours::task::InheritedProfile;

namespace ours::task {
namespace {
    using Transaction = kconcurrent::ChainLockTransaction;

    GKTL_COUNTER(PI_PROMOTIONS, "kernel.pi.adjustment.promotions");
    GKTL_COUNTER(PI_DEMOTIONS, "kernel.pi.adjustment.demotions");
    GKTL_COUNTER(PI_BASE_PROFILE_OVERRIDED, "kernel.pi.adjustment.base_profile_overrided");

    /// OwnedWaitQueue::park_give_ways() and walks_ended_by_a_wake().
    std::atomic<u64> PARK_GIVE_WAYS{0};
    std::atomic<u64> WALKS_ENDED_BY_A_WAKE{0};

    /// The lock of a node of the chain: a thread's PI lock, a queue's lock.
    auto node_lock(Thread &thread) -> sync::ChainLock & {
        return thread.get_pi_lock().lock();
    }

    auto node_lock(WaitQueueBase &queue) -> sync::ChainLock & {
        return queue.get_lock().lock();
    }

    /// The next node of the chain, null at its end: the queue a thread is blocked on, read under the
    /// thread's PI lock, and the owner of a queue, read under the queue's lock.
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
        // The same steps as the walk, over the nodes it holds, which keep the
        // pointers between them from changing.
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

    /// OwnedWaitQueue::unlock_pi_chain_common().
    template <typename Applicant>
    TA_NO_THREAD_SAFETY_ANALYSIS auto unlock_chain_after(Applicant *const start,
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

        // The walk's own: not the stop point, not |start| (a chain that loops
        // comes back to it, and it is the caller's), and held under the token. A
        // node the walk released on the way is no longer held under it, which is
        // what ends a chain that loops back into itself.
        auto const is_ours = [&](void const *node, sync::ChainLock &lock) -> bool {
            return node != stop_point && node != static_cast<void const *>(start) &&
                   lock.is_held_by_transaction();
        };

        // The next node is read before this one is released, and checked before
        // it is touched at all: once this lock is gone nothing keeps the next
        // node from going away unless the walk holds it.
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

    /// Lets go of |head|'s PI lock and of the chain a walk from it took, stopping before
    /// |stop_point|: an owner's chain, which lock_for_owner_replacement() takes head first.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto unlock_chain_from(Thread &head, void const *const stop_point) -> void {
        unlock_chain_after(&head, stop_point);
        node_lock(head).release();
    }

    /// One attempt at |lock|: waits only for a younger holder when |wait_for_younger| is true,
    /// otherwise answers Backoff whenever anybody holds it. See OwnedWaitQueue::Waiting.
    auto acquire_chain_lock(sync::ChainLock &lock, bool const wait_for_younger)
        -> sync::ChainLock::Result {
        using Result = sync::ChainLock::Result;
        if (wait_for_younger) {
            return lock.acquire_in_chain();
        }
        auto const result = lock.try_acquire();
        return result == Result::Retry ? Result::Backoff : result;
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

    template <OwnedWaitQueue::PropagateOp Op, typename Upstream, typename Target>
    auto notify_pi_graph_change(Upstream &upstream, Target &target) -> void {
        if constexpr (Op == OwnedWaitQueue::PropagateOp::AddSingleEdge) {
            Scheduler::join_node_to_pi_graph(upstream, target);
        } else if constexpr (Op == OwnedWaitQueue::PropagateOp::RemoveSingleEdge) {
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
    ///
    /// Behavior: for the debug build, which holds the running total of each node a propagation
    /// writes to what its inputs add up to, and so finds a figure that has drifted at the hop that
    /// drifted it. It is as long as the queue.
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

} // namespace

OwnedWaitQueue::OwnedWaitQueue() : Base(Type::Owned), m_owner(), m_managed_hook() {}

OwnedWaitQueue::~OwnedWaitQueue() {
    DEBUG_ASSERT(m_owner == nullptr);
}

/// The hook a plain wake uses: every waiter is eligible, nothing extra
/// happens, and nobody is requeued.
///
/// One shared instance at namespace scope rather than a function-local static
/// -- a local one would need a guard variable and run its constructor on first
/// use, which is not something to do underneath a lock.
namespace {
    OwnedWaitQueue::INotifyRequeueHook DEFAULT_WAKE_HOOK{
        .allow = [](WaiterState const &) { return OwnedWaitQueue::WakeChoice::Take; },
        .on_notify = [] { return true; },
        .on_requeue = [] { return false; },
    };
} // namespace

auto OwnedWaitQueue::default_wake_hook() -> INotifyRequeueHook & {
    return DEFAULT_WAKE_HOOK;
}

/// The owner's chain first, from the queue, as a walk takes it: a wake changes
/// the owner whoever it wakes, so the chain is taken even when nobody is
/// woken. Then the waiters, front first, which is the order the queue keeps
/// them in, and each is left in the queue until the writing half: one that is
/// not woken after all, because a lock sends the wake back, has nothing to be
/// put back into.
///
/// Whether a waiter's lock is waited for depends on what the owner's chain
/// holds. When the queue has no owner, or its owner is the thread running
/// here -- a mutex's release, where it always is -- the wake holds no thread
/// another CPU can be switching to: the running thread is on no run queue,
/// and with preemption off its own CPU does not switch away from it. Then a
/// waiter's lock is waited for if a younger walk holds it, which gives way,
/// as every walk does; that is what lets the older side win when a wake and
/// a walk from the waiter meet. Otherwise a waiter's lock is taken without
/// waiting. A context switch takes no PI lock (Scheduler::switch_context()), so
/// no holder that needs this care is known on that path.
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

/// The owner goes before any thread is taken off: the weight each one takes
/// back then stops at the queue, and the woken thread that becomes the owner
/// is given what is left in it. The new owner is not waiting any more by then,
/// so the weight stops at it; it is not running yet either, and the scheduler
/// places it by what it weighs when it is woken.
///
/// Each thread's lock goes once it is woken: the CPU it is woken onto needs
/// that lock to switch to it, so letting go of it is what lets it run.
template <typename UnparkThreads>
TA_NO_THREAD_SAFETY_ANALYSIS auto OwnedWaitQueue::wake_threads_locked(UnparkThreads threads,
                                                                      INotifyRequeueHook &hook,
                                                                      WakeOption const option)
    -> CpuNum {
    verify_owned();
    DEBUG_ASSERT(node_lock(*this).is_held(), "a wake writes under the queue's lock");
    // The first thread woken would own the queue, and the second's edge,
    // taken back, would carry its loss on into the first after its lock is
    // gone, and then make the second an owner too.
    ASSERT(option != WakeOption::AssignOwner || threads.size() <= 1,
           "a wake that assigns the owner wakes one thread");
    DEBUG_ASSERT(Thread::Current::preemption_state().preemption_disabled_count() > 0,
                 "the reschedules held back below are sent with the queue's lock held");
    // Sends them as this goes. A request for this CPU waits for preemption to come back on.
    AutoEagerReschedDisabler const no_eager_resched;

    if (auto *const old_owner = m_owner; old_owner != nullptr) {
        Self::begin_propagate(*this, *old_owner, REMOVE_SINGLE_EDGE_OP);
        unlock_chain_from(*old_owner, nullptr);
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
        Self::begin_propagate(*thread, *this, REMOVE_SINGLE_EDGE_OP);

        if (option == WakeOption::AssignOwner && !is_empty()) {
            DEBUG_ASSERT(m_owner == nullptr, "a wake makes one thread the owner");
            Self::begin_propagate(*this, *thread, ADD_SINGLE_EDGE_OP);
        }

        woken_onto = thread->waiter_state().unsleep(thread, Status::Ok);
        node_lock(*thread).release();
    }
    return woken_onto;
}

/// Interrupts and preemption are off for the whole of it, as for
/// assign_owner(): a timeout takes the queue's lock from interrupt context,
/// and a thread woken here may outrank the waker on its CPU.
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

/// Both halves of an ownership edge run under the owner thread's PI lock:
/// the list they splice into is that thread's outgoing edge set in the
/// profile inheritance graph, and a PI chain walk reaches a thread holding
/// nothing but its PI lock. See the note on Thread::m_owned_wait_queues for
/// why the resource lock was the wrong place for it.
///
/// The precondition cannot be spelled as TA_REQUIRES. The lock is reached
/// through a pointer whose value the analysis cannot follow -- and for
/// reset_owner() the pointer is a member, so there is no expression at the
/// call site to name -- which is why the check is a run-time assert_held()
/// and the function opts out of the static analysis instead.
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

/// Drops every ownership edge leaving |thread|. Its exit does this
/// (Thread::Current::exit()), before its storage can go back: an OwnedWaitQueue
/// still pointing at it would hand that dead pointer to the next propagation
/// that walks through the queue.
///
/// One transaction a queue: the thread's PI lock, then the queue's, the
/// direction a walk goes, and the queue's without waiting for an older holder,
/// which may be a walk on its way to this thread. reset_owner() alone unlinks a
/// queue, so each transaction reads the head of the list again; one that joins
/// the list between two of them is disowned too.
TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::disown_all_queues(Thread *thread) -> void {
    // False once the thread owns nothing.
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

        Self::begin_propagate(owq, *thread, REMOVE_SINGLE_EDGE_OP);
        return true;
    };

    while (Transaction::until_done(lockdep::IrqSaveAndPreemptDisable, disown_one)) {
    }
}

auto OwnedWaitQueue::override_thread_base_profile(Thread *thread, BaseProfile const &profile)
    -> void {
    // Preemption off as well as interrupts. A new base profile can make
    // |thread| -- or whatever it now boosts through the queue it waits in
    // -- outrank the running thread. The scheduler hook below recomputes
    // the effective profile, places the thread again, and asks for that
    // reschedule, which must be deferred until the PI lock is dropped, as
    // it is for every other holder of a PI lock around a wake. Eager
    // reschedules are not held off as well: this tree's lockdep has no
    // eager-resched tag, and preemption is the part that matters to the
    // local CPU.
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
        ChainGuard const guard{node_lock(*thread)};

        // A thread parked in a wait queue is placed there by its weight, so the queue's lock is
        // held for the change, a plain queue's too: the chain is taken for any parked thread, and
        // ends at a plain queue. The thread passes its change on only if it has added its weight
        // to an owned queue. One that has not -- a thread the tests park without its edge --
        // changes its place in the queue alone.
        auto &waiter = thread->waiter_state();
        auto *const owq = as_owned(waiter.wait_queue());
        bool const passes_on = owq != nullptr && waiter.m_has_pi_edge;
        bool const locks_chain = waiter.wait_queue() != nullptr;

        PiChainLock chain{sync::ChainLock::Result::Ok, nullptr, false};
        if (locks_chain) {
            // Held before anything is written: backing off cannot undo a write.
            chain = lock_pi_chain_common<LockingBehavior::StopAtCycle>(thread);
            if (chain.result != sync::ChainLock::Result::Ok) {
                // A lock on the way is held by an older walk, which may be
                // waiting for this thread's.
                return Transaction::Action::Backoff;
            }

            // A wake of an owned queue takes a waiter off it only under the
            // waiter's PI lock, which is held here, so the thread is in the
            // queue it was in when its queue was read. A plain queue's wake
            // may have taken it off first, which the walk found.
            DEBUG_ASSERT(!passes_on || waiter.wait_queue() == owq,
                         "a waiter leaves an owned queue only under its own PI lock");
        }

        Transaction::finalize();

        auto &context = thread->scheduler_state();
        context.m_profile.base = profile;
        Scheduler::thread_base_profile_changed(*thread);

        if (passes_on) {
            InheritedProfile const added = inheritable_of(context.m_profile);
            InheritedProfile const lost = waiter.m_pi_profile;
            waiter.m_pi_profile = added;
            Self::complete_propagate(*thread, *owq, &added, &lost, BASE_PROFILE_OVERRIDED_OP,
                                     chain.cycle_at);
        }
        if (locks_chain) {
            unlock_pi_chain_common(thread, chain.stop_point());
        }
        return Transaction::Done{};
    };
    Transaction::until_done(lockdep::IrqSaveAndPreemptDisable, attempt);
    PI_BASE_PROFILE_OVERRIDED.add(1);
}

/// One transaction: this queue's lock first, then every lock the change writes
/// under.
///
/// Interrupts and preemption are off for the whole of it. The queue's lock is
/// taken from interrupt context by a timeout, and the weight that moves can
/// make a thread outrank what runs where it is: the reschedule that asks for
/// waits until every lock is let go.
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
                // An older walk holds a lock on the way, and may be waiting for this queue's.
                return Transaction::Action::Backoff;
            }
            Transaction::finalize();

            auto const &replacement = locked.unwrap();
            drop_old_owner_locked(replacement, nullptr);
            take_new_owner_locked(replacement, true);
            return Status::Ok;
        });
}

/// Three cases, by what happens to the owner, each taking its locks in the
/// direction a walk does:
///
///  - It stays. Its chain is where the parking thread's weight goes, so it is
///    taken. If it comes to the thread that parks -- the owner waits, down
///    some chain, on a queue that thread owns -- the park would close a loop,
///    and the owner is let go instead (the third case).
///  - A new one. Its chain first, and a loop there, or its exit, refuses it
///    (into the third case, or an error for assign_owner()). Then the old owner's chain, which
///    may meet the new one's: where it does is the stop point, and the new
///    chain's release takes the rest. An old owner that is the parking thread
///    has nothing more to take, and its lock is the caller's.
///  - None. The old owner's chain, which may come to the thread that parks:
///    the owner waited, down a chain, on that thread. That is no loop once the
///    owner is gone, and the stop point is the thread.
///
/// A lock the transaction already holds at the head of a chain is one the caller
/// took: the old owner on the new owner's chain, or, nowhere else, a mistake.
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

    // A thread cannot own the queue it parks in: it would wait on itself.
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

        // The owner waits, down a chain, on the parking thread: keep the already-locked chain and
        // drop the owner instead of closing a loop.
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

        // Its lock the transaction's already is the parking thread's, ruled out
        // above: a loop all the same.
        bool is_unfit = head_result == Result::Cycle;
        // Read under its PI lock, which its exit becomes Dying under before it
        // gives up what it owns: a queue given before that is taken back.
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

            // The new owner's chain is held now, and may end in the PI lock
            // of a thread some CPU is about to switch to, or in a queue a
            // thread entering a wait asks for under its own PI lock. Either
            // waits for that lock holding its running thread's, which may be
            // the old owner or on its chain, and gives way to nobody. So the
            // old chain is taken without waiting: a lock anybody holds sends
            // the whole transaction back.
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

    Self::begin_propagate(*this, *old_owner, REMOVE_SINGLE_EDGE_OP);

    // The parking thread's lock is its caller's, and an old owner the new
    // owner's chain runs through is let go with that chain.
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
        Self::begin_propagate(*this, *replacement.new_owner, ADD_SINGLE_EDGE_OP);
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

/// The old owner goes before the thread joins the queue: an old owner that is
/// the parking thread would otherwise wait on itself, and the weight would go
/// round. Then the thread's edge, and then the new owner, which carries the
/// queue's weight, the thread's with the rest, down the new chain.
TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::park_and_assign_owner_locked(Thread *const curr,
                                                  time::Deadline const &deadline,
                                                  ParkAndAssignOwner const &locked,
                                                  Interruptible const interruptible,
                                                  WaiterState::Place const *const place,
                                                  WaitMode const mode) -> ustl::Option<Status> {
    verify_owned();
    auto &queue_lock = node_lock(*this);
    DEBUG_ASSERT(queue_lock.is_held() && node_lock(*curr).is_held());

    bool const owner_changes = m_owner != locked.new_owner;
    drop_old_owner_locked(locked, curr);

    curr->waiter_state().m_wait_mode = mode;
    auto const status =
        park_thread_preamble_locked(curr, deadline, ThreadSignals::None, interruptible, place);
    if (status == Status::Ok) {
        Self::begin_propagate(*curr, *this, ADD_SINGLE_EDGE_OP);
    }

    // The owner is assigned whether the thread parks or not: it named the
    // owner, and coming back at once does not take that back.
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
        unlock_chain_from(*old_owner, locked.stop_point);
    }

    if (locked.new_owner != nullptr) {
        unlock_chain_from(*locked.new_owner, nullptr);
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
                Self::begin_propagate(*this, *curr, ADD_SINGLE_EDGE_OP);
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
                                                    decision.place, decision.mode);
            }
        }
        unreachable();
    };
    return park(curr, deadline, attempt);
}

/// The whole park, as the one transaction the two halves are written for. It ends once the thread
/// is queued, and park() takes it from there.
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

auto OwnedWaitQueue::walks_ended_by_a_wake() -> u64 {
    return WALKS_ENDED_BY_A_WAKE.load(std::memory_order_relaxed);
}

auto OwnedWaitQueue::profile_of(Thread &thread) -> Profile const & {
    return thread.scheduler_state().m_profile;
}

template <typename Upstream, typename Downstream>
constexpr static auto THREAD_TO_OWQ =
    std::is_same_v<Upstream, Thread> && std::is_same_v<Downstream, OwnedWaitQueue>;

template <OwnedWaitQueue::PropagateOp Op, typename Upstream, typename Downstream>
    requires PropagatingStream<Upstream, Downstream>
auto OwnedWaitQueue::begin_propagate(Upstream &upstream, Downstream &downstream,
                                     PropagateTag<Op> op, void const *const cycle_at) -> void {
    static_assert(Op != PropagateOp::BaseProfileOverrided);

    InheritedProfile added;
    InheritedProfile lost;
    if constexpr (THREAD_TO_OWQ<Upstream, Downstream>) { // From Thread to OWQ.
        Thread &thread = upstream;                       // Type annotation.
        auto &waiter = thread.waiter_state();

        if constexpr (Op == PropagateOp::AddSingleEdge) {
            DEBUG_ASSERT(waiter.m_waitqueue == &downstream,
                         "an edge is added to the queue the thread waits in");
            DEBUG_ASSERT(!waiter.m_has_pi_edge, "a waiter adds its profile once");
            waiter.m_pi_profile = inheritable_of(thread.scheduler_state().m_profile);
            waiter.m_has_pi_edge = true;
            added = waiter.m_pi_profile;
        } else {
            // The waker has taken the thread off the queue already, so the
            // queue is not in its record; the record is the whole of it.
            lost = waiter.m_pi_profile;
            waiter.m_pi_profile = InheritedProfile{};
            waiter.m_has_pi_edge = false;
        }
    } else {                         // From OWQ to Thread.
        Self &owq = upstream;        // Type annotation.
        Thread &thread = downstream; // Type annotation.

        if constexpr (Op == PropagateOp::AddSingleEdge) {
            owq.set_owner(&thread);
            added = owq.m_ipv;
        } else {
            owq.reset_owner();
            lost = owq.m_ipv;
        }
    }

    Self::complete_propagate(upstream, downstream, &added, &lost, op, cycle_at);
}

template <OwnedWaitQueue::PropagateOp Op, typename Upstream, typename Downstream>
    requires PropagatingStream<Upstream, Downstream>
auto OwnedWaitQueue::complete_propagate(Upstream &upstream, Downstream &downstream,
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

    // The next node to write, a thread or a queue, and nothing once the chain
    // ends.
    Thread *thread = nullptr;
    Self *queue = nullptr;
    if constexpr (THREAD_TO_OWQ<Upstream, Downstream>) {
        queue = &downstream;
    } else {
        thread = &downstream;
    }

    // A chain that loops comes back to |cycle_at|. The weight goes round once:
    // a node the loop closes on is written the first time and not the second,
    // and the node the edge starts at is not written at all, for its own
    // weight is what is going round.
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
                return waiter.m_has_pi_edge ? waiter.m_pi_profile : InheritedProfile{};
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
        auto const owned_profile = [](OwnedWaitQueue const &owned) -> InheritedProfile const & {
            return owned.m_ipv;
        };
        apply_inherited_delta(profile.inherited, delta_weight, delta_util, added_min_deadline,
                              lost_min_deadline, target.m_owned_wait_queues, owned_profile);
        notify_pi_graph_change<Op>(upstream, target);
        if (delta_util > Utilization{} ||
            (delta_util == Utilization{} && delta_weight > Weight{})) {
            PI_PROMOTIONS.add(1);
        } else if (delta_util < Utilization{} ||
                   (delta_util == Utilization{} && delta_weight < Weight{})) {
            PI_DEMOTIONS.add(1);
        }
        DEBUG_ASSERT(cycle_at != nullptr ||
                         is_sum_of(profile.inherited, target.m_owned_wait_queues, owned_profile),
                     "a thread's inherited profile is its owned queues' profiles");

        auto &waiter = target.waiter_state();
        auto *const waits_in = as_owned(waiter.wait_queue());
        if (waits_in == nullptr || !waiter.m_has_pi_edge) {
            break;
        }
        auto const next_contrib = inheritable_of(profile);
        auto const prev_contrib = waiter.m_pi_profile;
        waiter.m_pi_profile = next_contrib;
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

    // The node to take next. A thread and a queue alternate, so exactly one of
    // the two is set until the chain ends and neither is after. |waiter| is
    // the thread |next_queue| was read from.
    Thread *next_thread = nullptr;
    WaitQueueBase *next_queue = nullptr;
    Thread *waiter = nullptr;
    if constexpr (std::is_same_v<Applicant, Thread>) {
        next_queue = next_in_pi_chain(*start);
        waiter = start;
    } else {
        next_thread = next_in_pi_chain(*start);
    }

    // How many locks this walk holds, which says whether a node it comes back
    // to is one of them.
    usize taken = 0;
    bool const wait_for_younger = waiting == Waiting::ForYounger;

    while (next_thread != nullptr || next_queue != nullptr) {
        // Every pointer read below is read under the lock of the node before
        // it, which is what keeps the node it names alive while this walk
        // reaches for its lock.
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
                // The queue was read under the waiter's lock alone, and a wake
                // takes a waiter off under the queue's alone: it may have
                // done so in between. Now that the queue is held, the waiter
                // is in it or it is not, and stays so. Not in it, the chain
                // ends at the waiter, and the queue is none of the walk's.
                //
                // A queue the walk comes back to (Cycle below) is not read
                // again: it was held under this token when the walk read the
                // waiter's queue, so no wake can have changed that since.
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

        // A loop: the node is held under this token, by this walk or by the
        // caller, which changes who lets go of it.
        bool const walk_took = result == Result::Cycle && walk_holds(start, taken, node);
        if constexpr (Behavior == LockingBehavior::StopAtCycle) {
            if (result == Result::Cycle) {
                return PiChainLock{Result::Ok, node, walk_took};
            }
        }

        // Backoff, or a loop that is refused: put back what this walk took.
        // The node it stopped at is held by an older walk, and the release
        // stops there by itself; or by this token, and then it stops there
        // only if the lock is the caller's.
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
    unlock_chain_after(start, stop_point);
}

/// Exported to WaitQueueBase::try_unpark_thread(), and to the
/// propagation tests, which add and remove the four kinds of edge.
template auto OwnedWaitQueue::begin_propagate(Thread &, OwnedWaitQueue &,
                                              decltype(ADD_SINGLE_EDGE_OP), void const *) -> void;
template auto OwnedWaitQueue::begin_propagate(Thread &, OwnedWaitQueue &,
                                              decltype(REMOVE_SINGLE_EDGE_OP), void const *)
    -> void;
template auto OwnedWaitQueue::begin_propagate(OwnedWaitQueue &, Thread &,
                                              decltype(ADD_SINGLE_EDGE_OP), void const *) -> void;
template auto OwnedWaitQueue::begin_propagate(OwnedWaitQueue &, Thread &,
                                              decltype(REMOVE_SINGLE_EDGE_OP), void const *)
    -> void;

// What the chain-walk test calls; the walks themselves are not called outside
// it yet.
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
