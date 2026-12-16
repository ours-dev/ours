#include <ours/lockdep.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <type_traits>
#include <utility>

#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>
#include <ustl/util/tuple.hpp>

using ours::task::BaseProfile;
using ours::task::InheritedProfile;

using ustl::traits::IsSameV;

namespace ours::task {
namespace {
    GKTL_COUNTER(PI_PROMOTIONS, "kernel.pi.adjustment.promotions");
    GKTL_COUNTER(PI_DEMOTIONS, "kernel.pi.adjustment.demotions");
    GKTL_COUNTER(PI_BASE_PROFILE_OVERRIDED, "kernel.pi.adjustment.base_profile_overrided");

    /// The lock of a node of the chain: a thread's PI lock, a queue's lock.
    auto node_lock(Thread &thread) -> sync::ChainSpinLock & {
        return thread.get_pi_lock().lock();
    }

    auto node_lock(WaitQueueBase &queue) -> sync::ChainSpinLock & {
        return queue.get_lock().lock();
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
        .allow = [] { return true; },
        .on_notify = [] { return true; },
        .on_requeue = [] { return false; },
    };
} // namespace

auto OwnedWaitQueue::default_wake_hook() -> INotifyRequeueHook & {
    return DEFAULT_WAKE_HOOK;
}

/// Takes up to |max_notify| waiters off the queue, earliest virtual deadline
/// first, under the lock the caller already holds.
///
/// This used to be a stub that answered none() unconditionally, written when
/// WaitQueue's own lock_for_notify_one/all were stubs too. Those were filled
/// in for Event and this one was not, so Mutex::release_slowpath() never found
/// anybody to hand the mutex to: it dropped the mutex to Available and every
/// thread parked in acquire_slowpath() slept for good. Any contention at all
/// cost the loser its thread.
///
/// The two open questions the stub recorded are answered as follows. The
/// queue lock is the caller's across this call and whatever it publishes
/// after it, and is dropped before notify_threads(); see the note there for
/// why. The hook is asked per waiter and stops the batch the first time it
/// declines, which is all a wake-or-back-off decision can mean while the hook
/// takes no arguments; priority inheritance is still unarmed (see
/// park_and_assign_owner()), so there is no ownership to transfer here yet.
template <typename UnparkThreads>
auto OwnedWaitQueue::lock_for_notify_operation(usize max_notify, INotifyRequeueHook &hook)
    -> ustl::Option<UnparkThreads> {
    verify_owned();
    get_lock().assert_held();

    UnparkThreads threads;
    for (usize i = 0; i < max_notify && !is_empty(); ++i) {
        if (!hook.allow()) {
            break;
        }
        threads.push_back(*dequeue_front_locked(Status::Ok));
    }

    if (threads.empty()) {
        return ustl::none();
    }
    return ustl::some(ustl::move(threads));
}

/// Wakes each thread lock_for_notify_operation() dequeued, one PI lock at a
/// time, through the same wake_dequeued_thread() that notify_one() uses --
/// which also drops the waiter's edge into this queue's PI node.
///
/// Mind |this| after the first wake. The thread woken may be the new owner of
/// whatever this queue guards; once it runs, it can release that and free the
/// storage the queue lives in. A mutex hands off to exactly one thread, so
/// the loop never comes back round to touch the queue again; a caller that
/// wakes more than one has to keep the queue alive itself.
template <typename UnparkThreads>
auto OwnedWaitQueue::notify_threads(UnparkThreads threads, INotifyRequeueHook &, NotifyOptions)
    -> void {
    while (!threads.empty()) {
        auto *const thread = &*threads.front();
        threads.pop_front();
        wake_dequeued_thread(thread, Status::Ok);
    }
}

template auto OwnedWaitQueue::lock_for_notify_operation<Thread::UnparkList>(usize,
                                                                            INotifyRequeueHook &)
    -> ustl::Option<Thread::UnparkList>;
template auto OwnedWaitQueue::notify_threads(Thread::UnparkList, INotifyRequeueHook &,
                                             NotifyOptions) -> void;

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

/// Drops every ownership edge leaving |thread|. A thread on its way out has to
/// do this before its storage can go back: an OwnedWaitQueue still pointing at
/// it would hand that dead pointer to the next propagation that walks through
/// the queue.
///
/// The PI lock is held across the whole drain rather than swapping the list
/// out first. The swap was not just a lock-scope shortcut, it was wrong:
/// reset_owner() unlinks the queue from `m_owner->m_owned_wait_queues`, but
/// after a swap the queue is no longer on that list -- it is on the local one,
/// and pop_front() had already unlinked it from there. The erase then ran
/// against a list the node was not a member of. Holding the lock instead lets
/// reset_owner() stay the single place that unlinks a queue, and the loop just
/// re-reads the head until the list runs dry.
///
/// Lock order is the thread's PI lock first and the queue's lock underneath,
/// the same direction WaitQueueBase::enqueue_waiter takes them; see the note
/// there.
TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::disown_all_queues(Thread *thread) -> void {
    // Both with interrupts off: the PI lock is taken by the tick's
    // Thread::Current::preempt() and the queue lock by a timeout's callback,
    // each from interrupt context on whatever CPU they fire on. Nothing here
    // wakes or re-queues a thread, so preemption can stay as it is.
    Guard<sync::ChainSpinLock, IrqSave> guard{thread->get_pi_lock()};

    while (!thread->m_owned_wait_queues.empty()) {
        auto &owq = *thread->m_owned_wait_queues.front();
        Guard<sync::ChainSpinLock, IrqSave> queue_guard{owq.get_lock()};
        owq.reset_owner();
    }
}

auto OwnedWaitQueue::override_thread_base_profile(Thread *thread, BaseProfile const &profile)
    -> void {
    while (true) {
        // Acquires |thread|'s lock before to get the wait queue it owned.
        //
        // Preemption off as well as interrupts. A new base profile can make
        // |thread| -- or whatever it now boosts through the queue it waits in
        // -- outrank the running thread. The scheduler hook below recomputes
        // the effective profile and places the thread again, but does not ask
        // for that reschedule yet: a boosted thread waits for its CPU's next
        // pick. When it does, it must be deferred until the PI lock is
        // dropped, as it is for every other holder of a PI lock around a wake.
        // Eager reschedules are not held off as well: this tree's lockdep has
        // no eager-resched tag, and preemption is the part that matters to the
        // local CPU.
        Guard<sync::ChainSpinLock, IrqSaveAndPreemptDisable> guard{thread->get_pi_lock()};

        // The thread passes its change on only if it has added its weight to
        // the owned queue it waits in. One that has not -- every waiter until
        // the park path adds the edge -- changes alone, and takes no lock but
        // its own.
        auto &waiter = thread->waiter_state();
        auto *const owq = as_owned(waiter.wait_queue());
        bool passes_on = owq != nullptr && waiter.pi_contribution() != Weight{};

        PiChainLock chain{sync::ChainSpinLock::Result::Ok, nullptr};
        if (passes_on) {
            // Held before anything is written: backing off cannot undo a write.
            chain = lock_pi_chain_common<LockingBehavior::StopAtCycle>(thread);
            if (chain.result != sync::ChainSpinLock::Result::Ok) {
                // A lock on the way is held by an older walk. Let go of this
                // thread's, which that walk may be waiting for, and begin again.
                arch::spin_hint();
                continue;
            }

            // A waker takes a waiter off the queue under the queue's lock
            // alone, which this walk now holds, so the thread may have gone
            // between reading its queue and locking it. Then the edge is the
            // waker's to drop, and it drops what was added, not what the
            // thread weighs now.
            if (waiter.wait_queue() != owq) {
                unlock_pi_chain_common(thread, nullptr);
                passes_on = false;
            }
        }

        auto &context = thread->scheduler_state();
        context.m_profile.base = profile;
        Scheduler::on_thread_profile_changed(*thread);

        if (passes_on) {
            // What the thread has added is what it weighed; what it adds now
            // is what it weighs.
            InheritedProfile const added{.inherited_weight = context.m_profile.effective.weight};
            InheritedProfile const lost{.inherited_weight = waiter.pi_contribution()};
            waiter.m_pi_contribution = added.inherited_weight;
            Self::complete_propagate(*thread, *owq, &added, &lost, BASE_PROFILE_OVERRIDED_OP,
                                     chain.cycle_at);
            unlock_pi_chain_common(thread, nullptr);
        }

        PI_BASE_PROFILE_OVERRIDED.add(1);
        return;
    }
}

auto OwnedWaitQueue::assign_owner(Thread *new_owner) -> Status {
    verify_owned();

    if (m_owner == new_owner) {
        return Status::Ok;
    }

    Self::lock_for_owner_replacement(new_owner, 0);
    if (m_owner != nullptr) {
        m_owner->get_pi_lock().assert_held();
        Self::begin_propagate(*this, *m_owner, REMOVE_SINGLE_EDGE_OP);
        Self::unlock_pi_chain_common(this, 0);
    }

    if (new_owner != nullptr) {
        new_owner->get_pi_lock().assert_held();
        Self::begin_propagate(*this, *new_owner, ADD_SINGLE_EDGE_OP);
        Self::unlock_pi_chain_common(this, 0);
    }

    return Status::Ok;
}

auto OwnedWaitQueue::lock_for_owner_replacement(Thread *const new_owner, Thread *) -> void {}

auto OwnedWaitQueue::lock_for_park_and_assign_owner_or_backoff(Thread *const curr,
                                                               Thread *const new_owner)
    -> ustl::Option<ParkAndAssignOwner> {
    return ParkAndAssignOwner{new_owner};
}

/// Blocks `curr` on this queue until a waker hands it whatever the queue
/// guards.
///
/// The name promises two things and currently delivers one. The parking is
/// real: it goes through WaitQueueBase::park_thread(), so the thread leaves the
/// run queue and the caller's activation does not come back until somebody
/// notifies it. The owner assignment is not armed, and that is deliberate
/// rather than forgotten -- see the note below.
///
/// The PI lock is taken here rather than asked of the caller, and it is taken
/// with interrupts and preemption disabled, because the guard is carried into
/// reschedule_common() through park_thread() and that is the state it
/// requires. Event::wait_etc() takes it the same way for the same reason.
auto OwnedWaitQueue::park_and_assign_owner(Thread *const curr, time::Deadline const &deadline,
                                           Interruptible interruptible) -> Status {
    verify_owned();

    // Not assign_owner(new_owner) yet. That path walks the PI chain --
    // begin_propagate() asserts the owner's PI lock is already held -- and
    // acquiring a chain of thread locks, with no one lock over every thread
    // to order them, needs the ChainLock-style backoff that
    // lock_for_park_and_assign_owner_or_backoff() is a placeholder for.
    // Blocking without inheritance is a correct mutex that can invert
    // priorities; blocking with a half-built chain walk is a deadlock.
    // Recorded in docs/repairs.
    Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> guard{curr->get_pi_lock()};
    return park_thread(curr, deadline, ThreadSignals::None, interruptible);
}

/// Enqueues |curr| under the lock the caller holds; see the declaration for
/// the contract. The owner assignment is left unarmed for the reason given in
/// park_and_assign_owner() above -- once the ChainLock-style protocol exists,
/// this is where the edge to the owner gets added, while the queue lock still
/// pins down who the owner is.
auto OwnedWaitQueue::park_and_assign_owner_preamble_locked(Thread *const curr,
                                                           time::Deadline const &deadline,
                                                           Interruptible interruptible) -> Status {
    verify_owned();
    return park_thread_preamble_locked(curr, deadline, ThreadSignals::None, interruptible);
}

auto OwnedWaitQueue::park_and_assign_owner_postamble(Thread *const curr,
                                                     time::Deadline const &deadline) -> Status {
    verify_owned();
    return park_thread_postamble(curr, deadline);
}

/// The two sums a propagation keeps, worked out from scratch, for the debug
/// build to hold the running totals to: every node it writes is checked
/// against what its inputs add up to, which finds a figure that has drifted
/// at the hop that drifted it. Not the release build's business: it is as
/// long as the queue.
TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::ipv_is_the_waiters_sum() const -> bool {
    auto sum = Weight{};
    for (auto const &waiter: m_waiters) {
        sum += waiter.pi_contribution();
    }
    return sum == m_ipv.inherited_weight;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::inherited_is_the_owned_sum(Thread &thread) -> bool {
    auto sum = Weight{};
    for (auto const &owq: thread.m_owned_wait_queues) {
        sum += owq.m_ipv.inherited_weight;
    }
    return sum == thread.scheduler_state().m_profile.inherited.inherited_weight;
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
            DEBUG_ASSERT(waiter.m_pi_contribution == Weight{}, "a waiter adds its weight once");
            waiter.m_pi_contribution = thread.scheduler_state().m_profile.effective.weight;
            added.inherited_weight = waiter.m_pi_contribution;
        } else {
            // The waker has taken the thread off the queue already, so the
            // queue is not in its record; the record is the whole of it.
            lost.inherited_weight = waiter.m_pi_contribution;
            waiter.m_pi_contribution = Weight{};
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
    auto delta = Weight{};
    if (added != nullptr) {
        delta += added->inherited_weight;
    }
    if (lost != nullptr) {
        delta -= lost->inherited_weight;
    }
    if (delta == Weight{}) {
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
            DEBUG_ASSERT(node_lock(owq).is_held(), "a queue is written under its own lock");

            owq.m_ipv.inherited_weight += delta;
            DEBUG_ASSERT(cycle_at != nullptr || owq.ipv_is_the_waiters_sum(),
                         "a queue's weight is its waiters' weights");

            // On to the owner, if there is one.
            thread = owq.m_owner;
            continue;
        }

        auto &target = *thread;
        thread = nullptr;
        DEBUG_ASSERT(node_lock(target).is_held(), "a thread is written under its PI lock");

        auto &profile = target.scheduler_state().m_profile;
        profile.inherited.inherited_weight += delta;
        Scheduler::on_thread_profile_changed(target);
        if (delta > Weight{}) {
            PI_PROMOTIONS.add(1);
        } else {
            PI_DEMOTIONS.add(1);
        }
        DEBUG_ASSERT(cycle_at != nullptr || Self::inherited_is_the_owned_sum(target),
                     "a thread's inherited weight is its owned queues' weights");

        // A thread that waits in an owned queue, and has added its weight to
        // it, passes on what its own weight has changed by: the difference
        // from what it added, which for a node that has been in step is
        // |delta|.
        auto &waiter = target.waiter_state();
        auto *const waits_in = as_owned(waiter.wait_queue());
        if (waits_in == nullptr || waiter.m_pi_contribution == Weight{}) {
            break;
        }
        delta = profile.effective.weight - waiter.m_pi_contribution;
        waiter.m_pi_contribution = profile.effective.weight;
        if (delta == Weight{}) {
            break;
        }
        queue = waits_in;
    }
}

auto OwnedWaitQueue::next_in_pi_chain(Thread &thread) -> WaitQueueBase * {
    return thread.waiter_state().wait_queue();
}

auto OwnedWaitQueue::next_in_pi_chain(WaitQueueBase &queue) -> Thread * {
    // A queue that is not an OwnedWaitQueue has no owner: the chain ends in it.
    auto *const owq = as_owned(&queue);
    if (owq == nullptr) {
        return nullptr;
    }
    return owq->m_owner;
}

template <OwnedWaitQueue::LockingBehavior Behavior, typename Applicant>
TA_NO_THREAD_SAFETY_ANALYSIS auto OwnedWaitQueue::lock_pi_chain_common(Applicant *const start)
    -> PiChainLock {
    using Result = sync::ChainSpinLock::Result;

    auto &start_lock = node_lock(*start);
    DEBUG_ASSERT(start_lock.is_held(), "a chain is walked from a node whose lock is held");
    auto const token = start_lock.held_token();

    // The node to take next. A thread and a queue alternate, so exactly one of
    // the two is set until the chain ends and neither is after.
    Thread *next_thread = nullptr;
    WaitQueueBase *next_queue = nullptr;
    if constexpr (IsSameV<Applicant, Thread>) {
        next_queue = Self::next_in_pi_chain(*start);
    } else {
        next_thread = Self::next_in_pi_chain(*start);
    }

    while (next_thread != nullptr || next_queue != nullptr) {
        // Every pointer read below is read under the lock of the node before
        // it, which is what keeps the node it names alive while this walk
        // reaches for its lock.
        void const *node = nullptr;
        auto result = Result::Ok;
        if (next_thread != nullptr) {
            node = next_thread;
            result = node_lock(*next_thread).acquire_in_chain(token);
            if (result == Result::Ok) {
                next_queue = Self::next_in_pi_chain(*next_thread);
                next_thread = nullptr;
            }
        } else {
            node = next_queue;
            result = node_lock(*next_queue).acquire_in_chain(token);
            if (result == Result::Ok) {
                next_thread = Self::next_in_pi_chain(*next_queue);
                next_queue = nullptr;
            }
        }

        if (result == Result::Ok) {
            continue;
        }

        if constexpr (Behavior == LockingBehavior::StopAtCycle) {
            if (result == Result::Cycle) {
                return PiChainLock{Result::Ok, node};
            }
        }

        // Backoff, or a cycle that is refused: put back what this walk took.
        // The node it stopped at is not held under its token, or is held
        // from the visit before.
        unlock_pi_chain_common(start, node);
        return PiChainLock{result, nullptr};
    }

    return PiChainLock{Result::Ok, nullptr};
}

template <typename Applicant>
TA_NO_THREAD_SAFETY_ANALYSIS auto
OwnedWaitQueue::unlock_pi_chain_common(Applicant *const start, void const *const stop_point)
    -> void {
    auto &start_lock = node_lock(*start);
    DEBUG_ASSERT(start_lock.is_held(), "a chain is released from a node whose lock is held");
    auto const token = start_lock.held_token();

    Thread *next_thread = nullptr;
    WaitQueueBase *next_queue = nullptr;
    if constexpr (IsSameV<Applicant, Thread>) {
        next_queue = Self::next_in_pi_chain(*start);
    } else {
        next_thread = Self::next_in_pi_chain(*start);
    }

    // The walk's own: not the stop point, not |start| (a chain that loops
    // comes back to it, and it is the caller's), and held under the token. A
    // node the walk released on the way is no longer held under it, which is
    // what ends a chain that loops back into itself.
    auto const is_ours = [&](void const *node, sync::ChainSpinLock &lock) -> bool {
        return node != stop_point && node != static_cast<void const *>(start) &&
               lock.held_token() == token;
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
            next_queue = Self::next_in_pi_chain(*released);
            next_thread = nullptr;
            lock.release();
        } else if (next_queue != nullptr) {
            auto &lock = node_lock(*next_queue);
            if (!is_ours(next_queue, lock)) {
                return;
            }
            auto *const released = next_queue;
            next_thread = Self::next_in_pi_chain(*released);
            next_queue = nullptr;
            lock.release();
        } else {
            return;
        }
    }
}

/// Exported to WaitQueueBase::wake_dequeued_thread_locked, and to the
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
OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::RefuseCycle, Thread>(Thread *)
    -> OwnedWaitQueue::PiChainLock;
template auto
OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::RefuseCycle, OwnedWaitQueue>(
    OwnedWaitQueue *) -> OwnedWaitQueue::PiChainLock;
template auto
OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::StopAtCycle, Thread>(Thread *)
    -> OwnedWaitQueue::PiChainLock;
template auto
OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::StopAtCycle, OwnedWaitQueue>(
    OwnedWaitQueue *) -> OwnedWaitQueue::PiChainLock;
template auto OwnedWaitQueue::unlock_pi_chain_common(Thread *, void const *) -> void;
template auto OwnedWaitQueue::unlock_pi_chain_common(OwnedWaitQueue *, void const *) -> void;

} // namespace ours::task
