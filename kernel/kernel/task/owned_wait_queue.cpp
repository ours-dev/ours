#include <ours/lockdep.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <atomic>
#include <type_traits>
#include <utility>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <concurrent/chain_lock.hpp>
#include <gktl/counter.hpp>
#include <ustl/util/noncopyable.hpp>
#include <ustl/util/tuple.hpp>

using ours::task::BaseProfile;
using ours::task::InheritedProfile;

using ustl::traits::IsSameV;

namespace ours::task {
namespace {
    GKTL_COUNTER(PI_PROMOTIONS, "kernel.pi.adjustment.promotions");
    GKTL_COUNTER(PI_DEMOTIONS, "kernel.pi.adjustment.demotions");
    GKTL_COUNTER(PI_BASE_PROFILE_OVERRIDED, "kernel.pi.adjustment.base_profile_overrided");

    /// OwnedWaitQueue::park_give_ways() and walks_ended_by_a_wake().
    std::atomic<u64> PARK_GIVE_WAYS{0};
    std::atomic<u64> WALKS_ENDED_BY_A_WAKE{0};

    /// Interrupts and preemption off for a scope, in the order a Guard taking
    /// a lock IrqSaveAndPreemptDisable sets them and the reverse order back:
    /// preemption comes back on first, so a reschedule it lets through runs
    /// with interrupts still off. For a function that takes its locks by
    /// hand, under a token it keeps, which a Guard cannot.
    class IrqAndPreemptOff {
      public:
        IrqAndPreemptOff() = default;

        USTL_NO_MOVEABLE_AND_COPYABLE(IrqAndPreemptOff);

      private:
        arch::AutoInterruptDisabler m_irq;
        AutoPreemptDisabler m_preempt;
    };

    /// The lock of a node of the chain: a thread's PI lock, a queue's lock.
    auto node_lock(Thread &thread) -> sync::ChainSpinLock & {
        return thread.get_pi_lock().lock();
    }

    auto node_lock(WaitQueueBase &queue) -> sync::ChainSpinLock & {
        return queue.get_lock().lock();
    }

    /// One attempt at |lock| under |token| that never waits: a lock anybody
    /// holds, older or younger, is Backoff. See OwnedWaitQueue::Waiting.
    auto take_without_waiting(sync::ChainSpinLock &lock, sync::ChainSpinLock::Token const token)
        -> sync::ChainSpinLock::Result {
        using Result = sync::ChainSpinLock::Result;
        auto const result = lock.try_acquire_in_chain(token);
        if (result == Result::Retry) {
            return Result::Backoff;
        }
        return result;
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
/// a walk from the waiter meet, whose own token is fresh at every attempt and
/// so never grows older than the wake's. Otherwise the chain may end in a
/// thread a CPU is switching to from a waiter on its way into the park, which
/// waits for that thread's lock holding the waiter's and gives way to
/// nobody, and a waiter's lock is taken without waiting.
template <typename UnparkThreads>
TA_NO_THREAD_SAFETY_ANALYSIS auto
OwnedWaitQueue::lock_for_wake_operation_locked(usize const max_wake, INotifyRequeueHook &hook)
    -> ustl::Option<UnparkThreads> {
    using Result = sync::ChainSpinLock::Result;
    verify_owned();
    auto &queue_lock = node_lock(*this);
    DEBUG_ASSERT(queue_lock.is_held(), "a wake is locked from the queue's lock");
    auto const token = queue_lock.held_token();

    auto const chain = lock_pi_chain_common<LockingBehavior::StopAtCycle>(this);
    if (chain.result != Result::Ok) {
        return ustl::none();
    }
    ASSERT(chain.cycle_at == nullptr, "an owner does not wait, down a chain, on its own queue");

    auto waiting = Waiting::Never;
    if (m_owner == nullptr || m_owner == Thread::Current::get()) {
        waiting = Waiting::ForYounger;
    }
    auto const take = [token, waiting](sync::ChainSpinLock &lock) -> Result {
        if (waiting == Waiting::Never) {
            return take_without_waiting(lock, token);
        }
        return lock.acquire_in_chain(token);
    };

    UnparkThreads threads;
    usize taken = 0;
    for (auto &waiter: m_waiters) {
        if (taken == max_wake || !hook.allow()) {
            break;
        }

        auto *const thread = Thread::of(&waiter);
        auto const result = take(node_lock(*thread));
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
    return ustl::some(ustl::move(threads));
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
auto OwnedWaitQueue::wake_threads(usize const max_wake, INotifyRequeueHook &hook,
                                  WakeOption const option) -> usize {
    verify_owned();
    ASSERT(option != WakeOption::AssignOwner || max_wake <= 1,
           "a wake that assigns the owner wakes one thread");

    IrqAndPreemptOff const off;
    auto const token = concurrent::ChainLockTokenGenerator::next();
    auto &queue_lock = node_lock(*this);
    while (true) {
        queue_lock.acquire_first_in_chain(token);
        auto threads = lock_for_wake_operation_locked<Thread::UnparkList>(max_wake, hook);
        if (!threads) {
            // A lock on the way is held; its holder may be waiting for the
            // queue's.
            queue_lock.release();
            arch::spin_hint();
            continue;
        }

        auto const woken = threads->size();
        auto _ = wake_threads_locked(ustl::move(*threads), hook, option);
        queue_lock.release();
        return woken;
    }
}

template auto
OwnedWaitQueue::lock_for_wake_operation_locked<Thread::UnparkList>(usize, INotifyRequeueHook &)
    -> ustl::Option<Thread::UnparkList>;
template auto OwnedWaitQueue::wake_threads_locked(Thread::UnparkList, INotifyRequeueHook &,
                                                  WakeOption) -> CpuNum;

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
        // the effective profile, places the thread again, and asks for that
        // reschedule, which must be deferred until the PI lock is dropped, as
        // it is for every other holder of a PI lock around a wake. Eager
        // reschedules are not held off as well: this tree's lockdep has no
        // eager-resched tag, and preemption is the part that matters to the
        // local CPU.
        Guard<sync::ChainSpinLock, IrqSaveAndPreemptDisable> guard{thread->get_pi_lock()};

        // A thread parked in a wait queue is placed there by its weight, so the queue's lock is
        // held for the change, a plain queue's too: the chain is taken for any parked thread, and
        // ends at a plain queue. The thread passes its change on only if it has added its weight
        // to an owned queue. One that has not -- a thread the tests park without its edge --
        // changes its place in the queue alone.
        auto &waiter = thread->waiter_state();
        auto *const owq = as_owned(waiter.wait_queue());
        bool const passes_on = owq != nullptr && waiter.pi_contribution() != Weight{};
        bool const locks_chain = waiter.wait_queue() != nullptr;

        PiChainLock chain{sync::ChainSpinLock::Result::Ok, nullptr, false};
        if (locks_chain) {
            // Held before anything is written: backing off cannot undo a write.
            chain = lock_pi_chain_common<LockingBehavior::StopAtCycle>(thread);
            if (chain.result != sync::ChainSpinLock::Result::Ok) {
                // A lock on the way is held by an older walk. Let go of this
                // thread's, which that walk may be waiting for, and begin again.
                arch::spin_hint();
                continue;
            }

            // A wake of an owned queue takes a waiter off it only under the
            // waiter's PI lock, which is held here, so the thread is in the
            // queue it was in when its queue was read. A plain queue's wake
            // may have taken it off first, which the walk found.
            DEBUG_ASSERT(!passes_on || waiter.wait_queue() == owq,
                         "a waiter leaves an owned queue only under its own PI lock");
        }

        auto &context = thread->scheduler_state();
        context.m_profile.base = profile;
        Scheduler::thread_base_profile_changed(*thread);

        if (passes_on) {
            // What the thread has added is what it weighed; what it adds now
            // is what it weighs.
            InheritedProfile const added{.inherited_weight = context.m_profile.effective.weight};
            InheritedProfile const lost{.inherited_weight = waiter.pi_contribution()};
            waiter.m_pi_contribution = added.inherited_weight;
            Self::complete_propagate(*thread, *owq, &added, &lost, BASE_PROFILE_OVERRIDED_OP,
                                     chain.cycle_at);
        }
        if (locks_chain) {
            unlock_pi_chain_common(thread, chain.stop_point());
        }

        PI_BASE_PROFILE_OVERRIDED.add(1);
        return;
    }
}

/// One transaction: this queue's lock first, under a token kept from one
/// attempt to the next, then every lock the change writes under.
///
/// Interrupts and preemption are off for the whole of it. The queue's lock is
/// taken from interrupt context by a timeout, and the weight that moves can
/// make a thread outrank what runs where it is: the reschedule that asks for
/// waits until every lock is let go.
TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::assign_owner(Thread *new_owner) -> Status {
    using Result = sync::ChainSpinLock::Result;
    verify_owned();

    IrqAndPreemptOff const off;
    auto const token = concurrent::ChainLockTokenGenerator::next();
    auto &queue_lock = node_lock(*this);
    while (true) {
        queue_lock.acquire_first_in_chain(token);
        if (m_owner == new_owner) {
            queue_lock.release();
            return Status::Ok;
        }

        auto locked = lock_for_owner_replacement(new_owner, nullptr, LoopingOwner::Refuse);
        if (locked.is_err()) {
            queue_lock.release();
            if (locked.unwrap_err() == Result::Cycle) {
                return Status::BadState;
            }
            // An older walk holds a lock on the way, and may be waiting for
            // this queue's.
            arch::spin_hint();
            continue;
        }

        auto const &replacement = locked.unwrap();
        drop_old_owner_locked(replacement, nullptr);
        take_new_owner_locked(replacement, true);
        queue_lock.release();
        return Status::Ok;
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::assign_owner_locked(Thread *const new_owner) -> bool {
    verify_owned();
    DEBUG_ASSERT(node_lock(*this).is_held(), "an owner is assigned under the queue's lock");
    DEBUG_ASSERT(m_owner == nullptr && new_owner == Thread::Current::get(),
                 "the running thread takes a queue that has no owner");

    // The running thread waits on nothing, so its chain cannot come back here.
    auto locked = lock_for_owner_replacement(new_owner, nullptr, LoopingOwner::Refuse);
    if (locked.is_err()) {
        DEBUG_ASSERT(locked.unwrap_err() == sync::ChainSpinLock::Result::Backoff);
        return false;
    }
    take_new_owner_locked(locked.unwrap(), true);
    return true;
}

/// Three cases, by what happens to the owner, each taking its locks in the
/// direction a walk does:
///
///  - It stays. Its chain is where the parking thread's weight goes, so it is
///    taken. If it comes to the thread that parks -- the owner waits, down
///    some chain, on a queue that thread owns -- the park would close a loop,
///    and the owner is let go instead (the third case).
///  - A new one. Its chain first, and a loop there refuses it (into the third
///    case, or an error for assign_owner()). Then the old owner's chain, which
///    may meet the new one's: where it does is the stop point, and the new
///    chain's release takes the rest. An old owner that is the parking thread
///    has nothing more to take, and its lock is the caller's.
///  - None. The old owner's chain, which may come to the thread that parks:
///    the owner waited, down a chain, on that thread. That is no loop once the
///    owner is gone, and the stop point is the thread.
///
/// A lock the token already holds at the head of a chain is one the caller
/// took: the old owner on the new owner's chain, or, nowhere else, a mistake.
TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::lock_for_owner_replacement(Thread *const new_owner,
                                                Thread const *const blocking_thread,
                                                LoopingOwner const looping)
    -> ustl::Result<OwnerReplacement, sync::ChainSpinLock::Result> {
    using Result = sync::ChainSpinLock::Result;

    auto &queue_lock = node_lock(*this);
    DEBUG_ASSERT(queue_lock.is_held(), "an owner is replaced under the queue's lock");
    auto const token = queue_lock.held_token();

    OwnerReplacement replacement{new_owner, nullptr};
    Thread *const old_owner = m_owner;
    bool const old_owner_parks = blocking_thread != nullptr && old_owner == blocking_thread;

    // A thread cannot own the queue it parks in: it would wait on itself.
    if (blocking_thread != nullptr && replacement.new_owner == blocking_thread) {
        replacement.new_owner = nullptr;
    }

    // The owner stays.
    if (replacement.new_owner == old_owner) {
        if (old_owner == nullptr) {
            return ustl::ok(replacement);
        }
        DEBUG_ASSERT(!old_owner_parks, "an owner that parks is never kept");

        auto const head = node_lock(*old_owner).acquire_in_chain(token);
        if (head == Result::Backoff) {
            return ustl::err(Result::Backoff);
        }
        ASSERT(head == Result::Ok,
               "the transaction holds no owner's lock but the parking thread's");
        auto const chain = lock_pi_chain_common<LockingBehavior::StopAtCycle>(old_owner);
        if (chain.result != Result::Ok) {
            node_lock(*old_owner).release();
            return ustl::err(chain.result);
        }
        if (chain.cycle_at == nullptr) {
            return ustl::ok(replacement);
        }

        DEBUG_ASSERT(chain.cycle_at == blocking_thread,
                     "a chain from the owner loops back only through the thread that parks");
        unlock_chain_from(*old_owner, chain.stop_point());
        replacement.new_owner = nullptr;
    }

    // A new owner.
    if (replacement.new_owner != nullptr) {
        auto &head = *replacement.new_owner;
        auto const head_result = node_lock(head).acquire_in_chain(token);
        if (head_result == Result::Backoff) {
            return ustl::err(Result::Backoff);
        }

        // Its lock the token's already is the parking thread's, ruled out
        // above: a loop all the same.
        bool loops = head_result == Result::Cycle;
        if (!loops) {
            auto const chain = lock_pi_chain_common<LockingBehavior::RefuseCycle>(&head);
            if (chain.result == Result::Backoff) {
                node_lock(head).release();
                return ustl::err(Result::Backoff);
            }
            if (chain.result == Result::Cycle) {
                node_lock(head).release();
                loops = true;
            }
        }

        if (loops) {
            if (looping == LoopingOwner::Refuse) {
                return ustl::err(Result::Cycle);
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
            auto const old_head = take_without_waiting(node_lock(*old_owner), token);
            if (old_head == Result::Backoff) {
                unlock_chain_from(head, nullptr);
                return ustl::err(Result::Backoff);
            }
            if (old_head == Result::Cycle) {
                // The new owner's chain runs through the old owner, and holds
                // it and all that follows.
                replacement.stop_point = old_owner;
                return ustl::ok(replacement);
            }

            auto const chain =
                lock_pi_chain_common<LockingBehavior::StopAtCycle>(old_owner, Waiting::Never);
            if (chain.result != Result::Ok) {
                node_lock(*old_owner).release();
                unlock_chain_from(head, nullptr);
                return ustl::err(chain.result);
            }
            DEBUG_ASSERT(!chain.walk_took_cycle_node && chain.cycle_at != this,
                         "the old owner's chain meets the new one's or the parking thread, and "
                         "does not loop");
            replacement.stop_point = chain.cycle_at;
            return ustl::ok(replacement);
        }
    }

    // No owner: the old one, if any, goes.
    if (old_owner == nullptr) {
        return ustl::ok(replacement);
    }
    if (old_owner_parks) {
        replacement.stop_point = blocking_thread;
        return ustl::ok(replacement);
    }

    auto const head = node_lock(*old_owner).acquire_in_chain(token);
    if (head == Result::Backoff) {
        return ustl::err(Result::Backoff);
    }
    ASSERT(head == Result::Ok, "the transaction holds no owner's lock but the parking thread's");
    auto const chain = lock_pi_chain_common<LockingBehavior::StopAtCycle>(old_owner);
    if (chain.result != Result::Ok) {
        node_lock(*old_owner).release();
        return ustl::err(chain.result);
    }
    DEBUG_ASSERT(chain.cycle_at == nullptr || chain.cycle_at == blocking_thread,
                 "the chain from an owner that goes meets nothing but the parking thread");
    replacement.stop_point = chain.cycle_at;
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
auto OwnedWaitQueue::unlock_chain_from(Thread &head, void const *const stop_point) -> void {
    unlock_pi_chain_common(&head, stop_point);
    node_lock(head).release();
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::lock_for_park_and_assign_owner_or_backoff(Thread *const curr,
                                                               Thread *const new_owner)
    -> ustl::Option<ParkAndAssignOwner> {
    using Result = sync::ChainSpinLock::Result;
    verify_owned();

    auto &pi_lock = node_lock(*curr);
    DEBUG_ASSERT(pi_lock.is_held(), "the parking thread's PI lock is the transaction's first");
    auto &queue_lock = node_lock(*this);
    auto const result = queue_lock.acquire_in_chain(pi_lock.held_token());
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
    DEBUG_ASSERT(node_lock(*this).is_held() &&
                     node_lock(*this).held_token() == node_lock(*curr).held_token(),
                 "the queue's lock and the parking thread's are one transaction's");

    auto locked = lock_for_owner_replacement(new_owner, curr, LoopingOwner::NoOwner);
    if (locked.is_err()) {
        DEBUG_ASSERT(locked.unwrap_err() == sync::ChainSpinLock::Result::Backoff);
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
                                                  WaiterState::Place const *const place) -> Status {
    verify_owned();
    auto &queue_lock = node_lock(*this);
    DEBUG_ASSERT(queue_lock.is_held() && node_lock(*curr).is_held());

    bool const owner_changes = m_owner != locked.new_owner;
    drop_old_owner_locked(locked, curr);

    auto const status =
        park_thread_preamble_locked(curr, deadline, ThreadSignals::None, interruptible, place);
    if (status == Status::Ok) {
        Self::begin_propagate(*curr, *this, ADD_SINGLE_EDGE_OP);
    }

    // The owner is assigned whether the thread parks or not: it named the
    // owner, and coming back at once does not take that back.
    take_new_owner_locked(locked, owner_changes);
    queue_lock.release();

    if (status != Status::Ok) {
        return status;
    }
    // The queue may be gone by the time the thread is woken; the postamble
    // does not touch it.
    return park_thread_postamble(curr, deadline);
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

    // The new owner's chain, which is the old one's too when it stays.
    if (locked.new_owner != nullptr) {
        unlock_chain_from(*locked.new_owner, nullptr);
    }
}

/// The whole park, with the transaction the two halves are written for. The
/// thread's PI lock is taken by hand rather than through a Guard, because it
/// is taken under a token kept from one attempt to the next, which a Guard
/// does not do; interrupts and preemption are off around it as a Guard
/// taking it IrqSaveAndPreemptDisable would leave them, since it is carried
/// into reschedule_common().
TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::park_and_assign_owner(Thread *const curr, Thread *const new_owner,
                                           time::Deadline const &deadline,
                                           Interruptible const interruptible) -> Status {
    verify_owned();
    DEBUG_ASSERT(curr == Thread::Current::get());

    IrqAndPreemptOff const off;
    auto const token = concurrent::ChainLockTokenGenerator::next();
    auto &pi_lock = node_lock(*curr);
    while (true) {
        pi_lock.acquire_first_in_chain(token);
        auto const locked = lock_for_park_and_assign_owner_or_backoff(curr, new_owner);
        if (locked) {
            auto const status =
                park_and_assign_owner_locked(curr, deadline, *locked, interruptible);
            // Held again on the way back from the park, as a Guard's lock is.
            pi_lock.release();
            return status;
        }

        // An older walk holds a lock on the way and may be waiting for this
        // thread's: give it up, and begin again under the same token, which
        // is older each time round.
        pi_lock.release();
        PARK_GIVE_WAYS.fetch_add(1, std::memory_order_relaxed);
        arch::spin_hint();
    }
}

auto OwnedWaitQueue::park_give_ways() -> u64 {
    return PARK_GIVE_WAYS.load(std::memory_order_relaxed);
}

auto OwnedWaitQueue::walks_ended_by_a_wake() -> u64 {
    return WALKS_ENDED_BY_A_WAKE.load(std::memory_order_relaxed);
}

/// Parks |curr| and nothing more: its edge is not added and the owner is not
/// touched, so a wake has nothing to take back but the thread itself. The
/// tests park this way to build a chain whose edges they add by hand.
///
/// The locks are taken as park_and_assign_owner() above takes them, and for
/// the same reason: |curr|'s PI lock held while the queue's is waited for
/// alone is a site that never gives way, and an older walk that holds the
/// queue and waits for that PI lock (|curr| owns a queue on its chain) would
/// wait for ever.
TA_NO_THREAD_SAFETY_ANALYSIS
auto OwnedWaitQueue::park_and_assign_owner(Thread *const curr, time::Deadline const &deadline,
                                           Interruptible interruptible) -> Status {
    verify_owned();
    DEBUG_ASSERT(curr == Thread::Current::get());

    IrqAndPreemptOff const off;
    auto const token = concurrent::ChainLockTokenGenerator::next();
    auto &pi_lock = node_lock(*curr);
    auto &queue_lock = node_lock(*this);
    while (true) {
        pi_lock.acquire_first_in_chain(token);
        auto const result = queue_lock.acquire_in_chain(token);
        if (result == sync::ChainSpinLock::Result::Ok) {
            break;
        }
        ASSERT(result == sync::ChainSpinLock::Result::Backoff,
               "a thread does not park in a queue it holds");
        pi_lock.release();
        PARK_GIVE_WAYS.fetch_add(1, std::memory_order_relaxed);
        arch::spin_hint();
    }

    auto status = park_thread_preamble_locked(curr, deadline, ThreadSignals::None, interruptible);
    queue_lock.release();
    if (status == Status::Ok) {
        status = park_thread_postamble(curr, deadline);
    }
    // Held again on the way back from the park.
    pi_lock.release();
    return status;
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
        if constexpr (Op == PropagateOp::AddSingleEdge) {
            Scheduler::join_node_to_pi_graph(upstream, target);
        } else if constexpr (Op == PropagateOp::RemoveSingleEdge) {
            Scheduler::split_node_from_pi_graph(upstream, target);
        } else {
            Scheduler::upstream_thread_base_profile_changed(upstream, target);
        }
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
TA_NO_THREAD_SAFETY_ANALYSIS auto OwnedWaitQueue::lock_pi_chain_common(Applicant *const start,
                                                                       Waiting const waiting)
    -> PiChainLock {
    using Result = sync::ChainSpinLock::Result;

    auto &start_lock = node_lock(*start);
    DEBUG_ASSERT(start_lock.is_held(), "a chain is walked from a node whose lock is held");
    auto const token = start_lock.held_token();

    // The node to take next. A thread and a queue alternate, so exactly one of
    // the two is set until the chain ends and neither is after. |waiter| is
    // the thread |next_queue| was read from.
    Thread *next_thread = nullptr;
    WaitQueueBase *next_queue = nullptr;
    Thread *waiter = nullptr;
    if constexpr (IsSameV<Applicant, Thread>) {
        next_queue = Self::next_in_pi_chain(*start);
        waiter = start;
    } else {
        next_thread = Self::next_in_pi_chain(*start);
    }

    // How many locks this walk holds, which says whether a node it comes back
    // to is one of them.
    usize taken = 0;

    auto const take = [token, waiting](sync::ChainSpinLock &lock) -> Result {
        if (waiting == Waiting::Never) {
            return take_without_waiting(lock, token);
        }
        return lock.acquire_in_chain(token);
    };

    while (next_thread != nullptr || next_queue != nullptr) {
        // Every pointer read below is read under the lock of the node before
        // it, which is what keeps the node it names alive while this walk
        // reaches for its lock.
        void const *node = nullptr;
        auto result = Result::Ok;
        if (next_thread != nullptr) {
            node = next_thread;
            result = take(node_lock(*next_thread));
            if (result == Result::Ok) {
                ++taken;
                waiter = next_thread;
                next_queue = Self::next_in_pi_chain(*next_thread);
                next_thread = nullptr;
            }
        } else {
            node = next_queue;
            auto &queue_lock = node_lock(*next_queue);
            result = take(queue_lock);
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
                next_thread = Self::next_in_pi_chain(*next_queue);
                next_queue = nullptr;
            }
        }

        if (result == Result::Ok) {
            continue;
        }

        // A loop: the node is held under this token, by this walk or by the
        // caller, which changes who lets go of it.
        bool const walk_took = result == Result::Cycle && Self::walk_holds(start, taken, node);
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
TA_NO_THREAD_SAFETY_ANALYSIS auto OwnedWaitQueue::walk_holds(Applicant *const start,
                                                             usize const count,
                                                             void const *const node) -> bool {
    // The same steps as the walk, over the nodes it holds, which keep the
    // pointers between them from changing.
    Thread *next_thread = nullptr;
    WaitQueueBase *next_queue = nullptr;
    if constexpr (IsSameV<Applicant, Thread>) {
        next_queue = Self::next_in_pi_chain(*start);
    } else {
        next_thread = Self::next_in_pi_chain(*start);
    }

    for (usize i = 0; i < count; ++i) {
        if (next_thread != nullptr) {
            if (static_cast<void const *>(next_thread) == node) {
                return true;
            }
            next_queue = Self::next_in_pi_chain(*next_thread);
            next_thread = nullptr;
        } else if (next_queue != nullptr) {
            if (static_cast<void const *>(next_queue) == node) {
                return true;
            }
            next_thread = Self::next_in_pi_chain(*next_queue);
            next_queue = nullptr;
        } else {
            return false;
        }
    }
    return false;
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
