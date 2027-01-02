/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <kconcurrent/chain_lock_transaction.hpp>
#include <ustl/limits.hpp>

namespace ours::task {
namespace {
    /// WaitQueueBase::unpark_give_ways().
    std::atomic<u64> UNPARK_GIVE_WAYS{0};

    /// Secondary ordering key within a waiter's discipline: active EDF `finish_time` for
    /// `Deadline`, and arrival time plus one virtual period at effective weight for `Normal`.
    [[nodiscard]]
    constexpr auto waiter_finish(SchedTime const arrived, Discipline const discipline,
                                 SchedTime const active_finish, SchedDuration const rel_deadline,
                                 Weight const weight) -> SchedTime {
        if (discipline == Discipline::Deadline) {
            return active_finish > SchedTime{0} ? active_finish : arrived + rel_deadline;
        }
        return arrived + scheduling_period() / weight;
    }
} // namespace

// Both of these require |thread|'s PI lock, and the requirement cannot be
// written as TA_REQUIRES on their declarations: wait_queue.hpp only has
// Thread forward-declared (thread.hpp includes it, not the other way round),
// and a capability expression needs the complete type. assert_held() is the
// substitute -- it is TA_ASSERT, so from that line on the analysis treats
// the lock as held and checks the unpark calls beneath it, and at run
// time it is a real check of the same precondition. owned_wait_queue.cpp
// uses the same pattern for the same reason.
auto WaiterState::prepare_sleep(Thread *thread, Interruptible interruptible, Status status)
    -> void {
    thread->get_pi_lock().assert_held();
    DEBUG_ASSERT(m_kind == WaitKind::Idle && m_waitqueue == nullptr,
                 "sleep entered while thread is already waiting");
    m_blocked_status = status;
    m_interruptible = interruptible;
    m_kind = WaitKind::Sleeping;
}

auto WaiterState::wake_from_sleep(Thread *thread, Status status) -> CpuNum {
    thread->get_pi_lock().assert_held();
    DEBUG_ASSERT(m_kind == WaitKind::Sleeping && m_waitqueue == nullptr,
                 "wake_from_sleep() called on a thread that is not sleeping");
    m_blocked_status = status;
    end_wait(thread);
    return Scheduler::unpark_thread(thread);
}

auto WaiterState::wake_from_queue(Thread *thread, Status status) -> CpuNum {
    thread->get_pi_lock().assert_held();
    DEBUG_ASSERT((m_kind == WaitKind::QueuedPlain || m_kind == WaitKind::QueuedOwned) &&
                     m_waitqueue == nullptr,
                 "wake_from_queue() called on a thread not dequeued from a wait queue");
    m_blocked_status = status;
    end_wait(thread);
    return Scheduler::unpark_thread(thread);
}

auto WaiterState::end_wait(Thread *thread) -> void {
    thread->get_pi_lock().assert_held();
    m_interruptible = Interruptible::No;
    m_kind = WaitKind::Idle;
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

auto WaitQueueBase::owner() -> Thread * {
    DEBUG_ASSERT(m_lock.lock().is_held());
    if (auto *const owned = as_owned(this); owned != nullptr) {
        return owned->m_owner;
    }
    return nullptr;
}

auto WaitQueueBase::park_thread_preamble_locked(Thread *thread, time::Deadline deadline,
                                                ThreadSignals sigmask, Interruptible interruptible,
                                                WaiterState::Place const *const place, u8 const tag)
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

    thread->get_pi_lock().assert_held();
    thread->set_state_parked();

    auto &waiter_state = thread->waiter_state();
    DEBUG_ASSERT(waiter_state.m_kind == WaiterState::WaitKind::Idle &&
                     waiter_state.m_waitqueue == nullptr,
                 "parking a thread that is already waiting");
    waiter_state.m_kind = m_type == Type::Owned ? WaiterState::WaitKind::QueuedOwned
                                                : WaiterState::WaitKind::QueuedPlain;
    waiter_state.m_waitqueue = this;
    waiter_state.m_interruptible = interruptible;
    waiter_state.m_tag = tag;

    enqueue_waiter_locked(waiter_state, place);
    return Status::Ok;
}

auto WaitQueueBase::park_queued(Thread *thread, time::Deadline deadline) -> Status {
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

    Scheduler::park_thread(thread);

    if (use_timer) {
        timer.cancel();
    }
    return thread->waiter_state().status();
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto WaitQueueBase::try_unpark_thread(Thread *thread, Status status) -> bool {
    // See the note above WaiterState::prepare_sleep() for why this is an assert
    // and not TA_REQUIRES.
    thread->get_pi_lock().assert_held();
    DEBUG_ASSERT(thread->is_state_parked());

    // The walk from the thread, in the transaction that holds its lock: this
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
    // are taken in the caller's transaction and not through a Guard, and the
    // analysis is off for the same reason.
    auto const chain =
        OwnedWaitQueue::lock_pi_chain_common<OwnedWaitQueue::LockingBehavior::StopAtCycle>(thread);
    if (chain.result != sync::ChainLock::Result::Ok) {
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
    m_lock.release();

    // What a waiter added to an owned queue is taken back with the queue and
    // the chain after it held, before the queue's lock went: here only the
    // queue's lock is gone, and nothing of the chain may be written.
    DEBUG_ASSERT(!waiter.m_has_pi_edge,
                 "a waiter's edge is taken back under the chain before it is woken");
    waiter.wake_from_queue(thread, status);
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
    auto const &ctx = thread->scheduler_state();
    waiter.m_queue_key.discipline = ctx.discipline();
    waiter.m_queue_key.finish =
        waiter_finish(waiter.m_arrived, ctx.discipline(), ctx.m_deadline.finish_time,
                      ctx.m_profile.effective.deadline.deadline, ctx.weight());
    auto _ = m_waiters.insert(waiter);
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
    auto const &ctx = thread->scheduler_state();
    waiter.m_queue_key.discipline = ctx.discipline();
    waiter.m_queue_key.finish =
        waiter_finish(waiter.m_arrived, ctx.discipline(), ctx.m_deadline.finish_time,
                      ctx.m_profile.effective.deadline.deadline, ctx.weight());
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

/// Wakes a waiter whose deadline has passed, with Status::TimeOut.
///
/// The PI lock is only tried, and the attempt ends once cancel() has marked the
/// timer: there is nothing left to time out, and the woken thread, which spins
/// in cancel() until this handler returns, does not wait for whoever holds its
/// lock.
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
    using sync::ChainGuard;

    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
        ChainGuard pi_guard{thread->get_pi_lock().lock(), ChainGuard::DEFER};
        if (timer->trylock_or_cancel(pi_guard)) {
            return Transaction::Done{};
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
    Transaction::until_done(ours::sync::NoIrqSave, attempt);
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto WaitQueue::park_thread(Thread *thread, time::Deadline deadline, ThreadSignals sigmask,
                            Interruptible interruptible, ParkCheck const check) -> Status {
    verify_type(Type::Plain);

    using Transaction = kconcurrent::ChainLockTransaction;
    using sync::ChainGuard;

    auto const attempt =
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<ustl::Option<Status>> {
        ChainGuard const pi_guard{thread->get_pi_lock().lock()};
        ChainGuard queue_guard{get_lock().lock(), ChainGuard::DEFER};
        if (!queue_guard.acquire_or_backoff()) {
            return Transaction::Action::Backoff;
        }
        Transaction::finalize();

        if (check) {
            if (auto const answer = check(); answer.is_some()) {
                return ustl::some(*answer);
            }
        }

        // TimeOut here for a deadline already passed, before anything is queued: a wait
        // with a past deadline is a poll.
        auto const status = park_thread_preamble_locked(thread, deadline, sigmask, interruptible);
        if (Status::Ok != status) {
            return ustl::some(status);
        }
        return ustl::none();
    };
    return park(thread, deadline, attempt);
}

auto WaitQueue::assert_may_notify() -> void {
    DEBUG_ASSERT(sync::SpinLock::num_held_cpu() == 0 ||
                     Thread::Current::preemption_state().is_held_off_by_scope(),
                 "a thread is woken under a spin lock with preemption on");
}

/// Two halves. Under the queue's lock the waiters are committed: off the queue, with their status,
/// so that no timeout can still claim one. They are woken with the lock dropped, because a wake
/// takes the thread's PI lock, which is the outer of the two.
auto WaitQueue::notify_up_to(usize const max_wake, Status const status, NotifyStep const step)
    -> void {
    verify_type(Type::Plain);
    assert_may_notify();

    // From before the lock to after the last wake: the thread keeps the CPU while it has waiters
    // that are neither queued nor ready.
    AutoEagerReschedDisabler const until_all_are_ready;
    Thread::UnparkList woken;
    {
        Guard const guard{get_lock(), IrqSave};
        if (step) {
            step();
        }
        for (usize i = 0; i < max_wake && !is_empty(); ++i) {
            auto &waiter = *m_waiters.begin();
            [[maybe_unused]]
            auto const dequeued = dequeue_waiter_locked(waiter, status);
            DEBUG_ASSERT(dequeued);
            woken.push_back(*Thread::of(&waiter));
        }
    }
    Scheduler::unpark_thread(std::move(woken));
}

auto WaitQueue::notify_one_with(Status const status, NotifyStep const step) -> void {
    notify_up_to(1, status, step);
}

auto WaitQueue::notify_all_with(Status const status, NotifyStep const step) -> void {
    notify_up_to(ustl::NumericLimits<usize>::max(), status, step);
}
} // namespace ours::task
