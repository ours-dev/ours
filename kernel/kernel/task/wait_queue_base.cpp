/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue_base.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>

namespace ours::task {
namespace {
    /// WaitQueueBase::unpark_give_ways().
    std::atomic<u64> UNPARK_GIVE_WAYS{0};

    /// A waiter's place in its queue: the time it parked, and the virtual time a period of real
    /// time is at its weight. Waiters of one weight keep the order they parked in, and a heavier
    /// one is moved ahead of a lighter one by the difference of the two periods. The helper is the
    /// scheduler's own, the one Fair places a thread with, so the key means the same to every
    /// discipline.
    auto finish_of(SchedTime const arrived, Weight const weight) -> SchedTime {
        return arrived + to_virtual_time(scheduling_period(), weight);
    }
} // namespace

// Both of these require |thread|'s PI lock, and the requirement cannot be
// written as TA_REQUIRES on their declarations: wait_queue_base.hpp only has
// Thread forward-declared (thread.hpp includes it, not the other way round),
// and a capability expression needs the complete type. assert_held() is the
// substitute -- it is TA_ASSERT, so from that line on the analysis treats
// the lock as held and checks the park/unpark calls beneath it, and at run
// time it is a real check of the same precondition. owned_wait_queue.cpp
// uses the same pattern for the same reason.
auto WaiterState::sleep(Thread *thread, Interruptible interruptible, Status status) -> void {
    thread->get_pi_lock().assert_held();
    m_blocked_status = status;
    m_interruptible = interruptible;
    Scheduler::Current::park_thread(thread);
}

auto WaiterState::unsleep(Thread *thread, Status status) -> CpuNum {
    thread->get_pi_lock().assert_held();
    m_blocked_status = status;
    m_interruptible = Interruptible::No;
    return Scheduler::unpark_thread(thread);
}

WaitQueueBase::WaitQueueBase(Type const type)
    : m_canary(this), m_type(type), m_waiters(), m_next_seq(0) {}

auto WaitQueueBase::verify_type([[maybe_unused]] Type const type) const -> void {
    m_canary.verify<Self>();
    DEBUG_ASSERT(m_type == type);
}

auto WaitQueueBase::as_owned(Self *const queue) -> OwnedWaitQueue * {
    if (queue == nullptr || queue->m_type != Type::Owned) {
        return nullptr;
    }
    return static_cast<OwnedWaitQueue *>(queue);
}

auto WaitQueueBase::park_thread(Thread *thread, time::Deadline deadline, ThreadSignals sigmask,
                                Interruptible interruptible) -> Status {
    m_canary.verify<Self>();

    auto const status = park_thread_preamble(thread, deadline, sigmask, interruptible);

    if (Status::Ok != status) {
        return status;
    }

    return park_thread_postamble(thread, deadline);
}

auto WaitQueueBase::park_thread_preamble(Thread *thread, time::Deadline deadline,
                                         ThreadSignals sigmask, Interruptible interruptible)
    -> Status {
    using namespace time;
    DEBUG_ASSERT(Thread::Current::get() == thread);

    if (deadline.when() < SteadyClock::now()) {
        return Status::TimeOut;
    }

    if (Interruptible::Yes == interruptible && !!(thread->signals() & ~sigmask)) {
        auto const status = thread->check_kill_or_suspend_signal();
        if (Status::Ok != status) {
            return status;
        }
    }

    thread->set_state_parked();

    auto &waiter_state = thread->waiter_state();
    waiter_state.m_waitqueue = this;
    waiter_state.m_interruptible = interruptible;

    enqueue_waiter(waiter_state);
    return Status::Ok;
}

auto WaitQueueBase::park_thread_preamble_locked(Thread *thread, time::Deadline deadline,
                                                ThreadSignals sigmask, Interruptible interruptible,
                                                WaiterState::Place const *const place) -> Status {
    using namespace time;
    DEBUG_ASSERT(Thread::Current::get() == thread);

    if (deadline.when() < SteadyClock::now()) {
        return Status::TimeOut;
    }

    if (Interruptible::Yes == interruptible && !!(thread->signals() & ~sigmask)) {
        auto const status = thread->check_kill_or_suspend_signal();
        if (Status::Ok != status) {
            return status;
        }
    }

    thread->set_state_parked();

    auto &waiter_state = thread->waiter_state();
    waiter_state.m_waitqueue = this;
    waiter_state.m_interruptible = interruptible;

    enqueue_waiter_locked(waiter_state, place);
    return Status::Ok;
}

auto WaitQueueBase::park_thread_postamble(Thread *thread, time::Deadline deadline) -> Status {
    using namespace time;
    DEBUG_ASSERT(Thread::Current::get() == thread);

    auto const use_timer = Deadline::infinite() != deadline;

    Timer timer;
    if (use_timer) {
        timer.activate(deadline, [thread](Timer *timer) {
            Self::handle_timeout(timer, thread);
            return Timer::HandlerResult::Handled;
        });
    }

    // See WaiterState::sleep() for why this is an assert and not TA_REQUIRES.
    thread->get_pi_lock().assert_held();
    Scheduler::Current::park_thread(thread);

    if (use_timer) {
        timer.cancel();
    }

    auto &waiter_state = thread->waiter_state();
    waiter_state.m_interruptible = Interruptible::No;
    return waiter_state.status();
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto WaitQueueBase::try_unpark_thread(Thread *thread, Status status) -> bool {
    // Both callers come here holding |thread|'s PI lock, and this used to
    // end in wake_dequeued_thread(), which takes that lock again. SpinLock
    // does not nest: in dbg_1 that is SpinLock::acquire()'s !is_held()
    // assertion, and without assertions the CPU spins for good, interrupts
    // off, on a lock it holds itself. See WaiterState::sleep() for why this
    // is an assert and not TA_REQUIRES.
    thread->get_pi_lock().assert_held();
    DEBUG_ASSERT(!!(thread->state() & Thread::State::Parked));

    // The walk from the thread, under the token its lock is held under: this
    // queue, and for an owned queue the chain after it, which taking the
    // thread's edge back writes. It waits only for a younger holder, which
    // gives way, and answers Backoff for an older one: a walk along the
    // inheritance chain takes the queue before the thread, and one that holds
    // the queue and waits for the thread would wait for us while we waited
    // for it. So we give the thread's lock up instead, and the caller begins
    // again once the walk has let go.
    //
    // Both callers are transactions, so interrupts are off, which is the state
    // every holder of the queue's lock keeps. lockdep is not told: the locks
    // are taken under the caller's token, which a Guard does not do, and the
    // analysis is off for the same reason.
    auto const chain =
        OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::StopAtCycle>(thread);
    if (chain.result != sync::ChainSpinLock::Result::Ok) {
        UNPARK_GIVE_WAYS.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Gone from the queue: a plain queue's notify took it off under the queue's
    // lock alone, and the walk, finding it gone once it held the queue, let go
    // of the queue and holds nothing. That wake is the thread's.
    auto &waiter = thread->waiter_state();
    if (waiter.wait_queue() != this) {
        return true;
    }

    [[maybe_unused]]
    auto const dequeued = dequeue_waiter_locked(waiter, status);
    DEBUG_ASSERT(dequeued);
    if (auto *const owq = as_owned(this); owq != nullptr) {
        OwnedWaitQueue::begin_propagate(*thread, *owq, OwnedWaitQueue::REMOVE_SINGLE_EDGE_OP,
                                        chain.cycle_at);
        OwnedWaitQueue::unlock_pi_chain_common(owq, chain.stop_point());
    }
    m_lock.lock().release();

    wake_dequeued_thread_locked(thread, status);
    return true;
}

auto WaitQueueBase::unpark_give_ways() -> u64 {
    return UNPARK_GIVE_WAYS.load(std::memory_order_relaxed);
}

auto WaitQueueBase::requeue_waiter_locked(Thread *thread) -> void {
    m_canary.verify<Self>();

    auto &waiter = thread->waiter_state();
    DEBUG_ASSERT(waiter.m_waitqueue == this, "a waiter is re-keyed in the queue it waits in");

    // The key is part of the tree's ordering invariant, so the node has to come out before it
    // changes and go back in afterwards. The arrival sequence is left alone.
    auto _ = m_waiters.erase(m_waiters.iterator_to(waiter));
    waiter.m_queue_key.finish = finish_of(waiter.m_arrived, thread->scheduler_state().weight());
    auto _ = m_waiters.insert(waiter);
}

auto WaitQueueBase::enqueue_waiter(WaiterState &waiter) -> void {
    Guard<sync::ChainSpinLock, IrqSave> guard(m_lock);
    enqueue_waiter_locked(waiter);
}

auto WaitQueueBase::enqueue_waiter_locked(WaiterState &waiter,
                                          WaiterState::Place const *const place) -> void {
    auto const thread = Thread::of(&waiter);

    // Stored here rather than read on every comparison: the tree is walked under m_lock, and the
    // scheduling context is guarded by the thread's PI lock, which the caller already holds.
    // A place kept is one this queue gave the same waiter before: nobody else has its number, and
    // it is below every number still to be given.
    if (place == nullptr) {
        waiter.m_arrived = to_sched_time(time::SteadyClock::now());
        waiter.m_queue_key.seq = m_next_seq++;
    } else {
        waiter.m_arrived = place->arrived;
        waiter.m_queue_key.seq = place->seq;
    }
    waiter.m_queue_key.finish = finish_of(waiter.m_arrived, thread->scheduler_state().weight());
    waiter.m_waitqueue = this;
    auto _ = m_waiters.insert(waiter);
}

auto WaitQueueBase::dequeue_waiter_locked(WaiterState &waiter, Status status) -> bool {
    // A timeout firing on one CPU can meet a notify on another, both aimed
    // at this waiter. Whoever takes the lock second must not erase the
    // node a second time.
    if (waiter.m_waitqueue != this) {
        return false;
    }

    auto _ = m_waiters.erase(m_waiters.iterator_to(waiter));
    waiter.m_waitqueue = nullptr;
    waiter.m_blocked_status = status;
    return true;
}

/// Removes the head waiter and returns its thread. The queue lock is already
/// held; the four callers differ only in what they do afterwards.
auto WaitQueueBase::dequeue_front_locked(Status status) -> Thread * {
    auto &waiter = *m_waiters.begin();
    auto _ = m_waiters.erase(m_waiters.iterator_to(waiter));
    waiter.m_waitqueue = nullptr;
    waiter.m_blocked_status = status;
    return Thread::of(&waiter);
}

auto WaitQueueBase::wake_dequeued_thread(Thread *thread, Status status) -> void {
    // The waker takes the woken thread's PI lock: unsleep() ends in
    // Scheduler::unpark_thread(), which requires it (it changes the thread's
    // state and queues it, reading its scheduling context, which that lock
    // guards). Until this Guard
    // existed the wake ran with no lock on |thread| at all, racing a
    // suspend_or_kill() that reads state() under the same lock.
    //
    // Lock order: PI lock outside, queue lock inside -- the queue lock was
    // dropped by the caller before it got here, so nothing is inverted.
    // Preemption is disabled as well as interrupts, as every other holder of
    // a PI lock around the unpark does (Thread::resume()): the thread being
    // woken must not preempt us while we still hold its lock.
    Guard<sync::ChainSpinLock, IrqSaveAndPreemptDisable> guard{thread->get_pi_lock()};
    wake_dequeued_thread_locked(thread, status);
}

auto WaitQueueBase::wake_dequeued_thread_locked(Thread *thread, Status status) -> void {
    thread->get_pi_lock().assert_held();

    // What a waiter added to an owned queue is taken back with the queue and
    // the chain after it held, before the queue's lock went: here only the
    // queue's lock is gone, and nothing of the chain may be written.
    DEBUG_ASSERT(thread->waiter_state().pi_contribution() == Weight{},
                 "a waiter's edge is taken back under the chain before it is woken");

    thread->waiter_state().unsleep(thread, status);
}

/// Wakes a waiter whose deadline has passed, with Status::TimeOut.
///
/// The thread that armed this timer parks with its PI lock held
/// (Event::wait_etc() takes it around park_thread()) and, once woken for
/// any other reason, calls Timer::cancel() still holding it. cancel() then
/// spins until this handler has returned. If this handler simply took the
/// PI lock it would spin on the parked thread, which spins on us: deadlock.
/// So the lock is only tried, and the attempt ends once cancel() has marked the
/// timer -- there is nothing left to time out, the thread is already awake.
///
/// The queue's lock is the other half. While an older walk holds it and waits
/// for this thread's PI lock, this handler must not wait for the queue with
/// the PI lock in hand, so try_unpark_thread() answers false for an older
/// holder of the queue or of the chain after it, and the attempt backs off:
/// the walk gets the lock, finishes, and the next attempt finds the queue free
/// or the thread gone from it. The token is kept from one attempt to the next,
/// so the handler grows older than the walks it meets. Each attempt looks at
/// the thread afresh, because between two of them anyone may have woken it. It
/// cannot have parked again by then: that needs the thread to run, and its
/// first act on running is Timer::cancel(), which waits for this handler.
///
/// Interrupts are off already: timer handlers run from the tick.
auto WaitQueueBase::handle_timeout(time::Timer *timer, Thread *thread) -> void {
    using Transaction = kconcurrent::ChainLockTransaction;
    using ChainGuard = kconcurrent::ChainLockGuard<sync::ChainSpinLock>;

    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
        ChainGuard pi_guard{thread->get_pi_lock().lock(), ChainGuard::DEFER};
        while (!pi_guard.try_acquire()) {
            if (timer->is_cancelled()) {
                return Transaction::Done{};
            }
            arch::spin_hint();
        }

        // No queue: a notify dequeued the thread and is now waiting for this
        // PI lock to unpark it (Event::signal() takes it only after dropping
        // the queue lock). That wake is the thread's; there is nothing to
        // time out.
        auto const wq = thread->waiter_state().wait_queue();
        if (wq != nullptr && !wq->try_unpark_thread(thread, Status::TimeOut)) {
            return Transaction::Action::Backoff;
        }
        return Transaction::Done{};
    };
    Transaction::until_done(ours::sync::NoIrqSave{}, attempt);
}
} // namespace ours::task
