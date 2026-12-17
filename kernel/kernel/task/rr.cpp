/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/rr.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

namespace ours::task {
namespace {
    /// The one place the queue is looked up, so every override agrees on which
    /// CPU's it is: the one that owns the RunQueue the entry point was handed.
    ///
    /// It used to be `Scheduler::Current::get()`, the *running* CPU's, on the
    /// stated assumption that "every entry point of a discipline runs on the CPU
    /// whose RunQueue it was handed". That is not true and cannot be made true:
    /// Scheduler::do_unpark_thread() deliberately runs on the waking CPU and
    /// inserts into the target CPU's run queue under the target's lock, which
    /// is how a thread reaches a CPU that is halted in its idle loop. With the
    /// running CPU's queue, a cross-CPU wakeup incremented the target's
    /// num_queued_threads while putting the thread on the waker's own FIFO --
} // namespace

/// Charge |curr| for the time since it was last charged. This is the whole
/// accounting model: elapsed time goes into m_exec_runtime, and the slice is
/// spent when that passes m_timeslice.length().
///
/// `curr_started_time` is the discipline's to maintain -- nothing in the
/// generic Scheduler writes it -- and it is reset here rather than only in
/// set_next_thread() so that a thread charged mid-slice is not charged for the
/// same interval twice.
///
/// A member rather than a file-local helper because it reads SchedulerState's private
/// accounting fields and Thread's private scheduler_state(); the friendship
/// both classes extend to RoundRobin does not reach a free function.
auto RoundRobin::charge(RunQueue &rq, Thread *curr) -> void {
    auto const elapsed = rq.charge_current();
    if (elapsed == SchedDuration{0}) [[unlikely]] {
        return;
    }

    curr->scheduler_state().m_exec_runtime += elapsed;
}

auto RrRunQueue::enqueue(SchedulerState &ctx) -> void {
    ctx.m_rr.ticket = m_arrivals;
    m_arrivals += 1;
    m_queue.push_back(ctx);
    m_num_queued += 1;
}

auto RrRunQueue::restore(SchedulerState &ctx) -> void {
    // Only a context this queue stamped can be put back by its stamp: one
    // taken out of another queue, or never stamped, would break the order.
    DEBUG_ASSERT(ctx.m_rr.ticket < m_arrivals, "restored a context this queue did not stamp");

    // The queue is in the order of the stamps: every context but a restored
    // one joins at the back with the latest, and a restored one goes back
    // between the stamps around its own.
    auto place = m_queue.begin();
    for (auto const last = m_queue.end(); place != last; ++place) {
        if (place->m_rr.ticket > ctx.m_rr.ticket) {
            break;
        }
    }
    // The iterator to the restored context; nothing walks on from it.
    auto _ = m_queue.insert(place, ctx);
    m_num_queued += 1;
}

auto RrRunQueue::dequeue(SchedulerState &ctx) -> void {
    m_queue.erase(ctx);
    m_num_queued -= 1;
}

auto RrRunQueue::peek() -> SchedulerState * {
    auto head = m_queue.front();
    return head ? &head.value() : nullptr;
}

auto RoundRobin::enqueue_thread(RunQueue &rq, Thread *thread, EnqueueOptions options) -> Status {
    auto &queue = rq.queue<Discipline::Normal>();
    queue.verify();

    auto &ctx = thread->scheduler_state();

    // The running thread is not on the FIFO -- set_next_thread() took it off
    // -- so an enqueue of it is a request to re-queue, which put_prev_thread()
    // is the one to honour. Being asked here is a no-op, not an error.
    //
    // It does have to be left active, though: put_prev_thread() re-queues a
    // thread only if it is, and a running thread that was dequeued to have its
    // profile changed (Scheduler::on_thread_profile_changed()) and is
    // enqueued again would otherwise be dropped from the FIFO at its next
    // switch, and never run again.
    if (thread == rq.current_thread()) {
        ctx.runqueue_state().on_enqueue();
        return Status::Ok;
    }

    // Placed again after a change of its profile or a pick that had to wait
    // for its PI lock: back where it stood, not behind every waiting thread.
    if (!!(options & EnqueueOptions::Restore)) {
        queue.restore(ctx);
    } else {
        queue.enqueue(ctx);
    }
    ctx.runqueue_state().on_enqueue();
    return Status::Ok;
}

auto RoundRobin::dequeue_thread(RunQueue &rq, Thread *thread, DequeueOptions) -> Status {
    auto &queue = rq.queue<Discipline::Normal>();
    queue.verify();

    auto &ctx = thread->scheduler_state();

    // Same asymmetry as enqueue: the running thread already left the FIFO at
    // set_next_thread(), so the only thing to record is that it is no longer
    // queueable. Charging it first keeps its rq honest for whoever reads
    // it later.
    if (thread == rq.current_thread()) {
        charge(rq, thread);
    } else if (ctx.runqueue_state().is_active()) {
        queue.dequeue(ctx);
    }
    ctx.runqueue_state().on_dequeue();
    return Status::Ok;
}

auto RoundRobin::evaluate_next_thread(RunQueue &rq, Thread *) -> Thread * {
    auto &queue = rq.queue<Discipline::Normal>();
    queue.verify();

    auto *const head = queue.peek();
    return head ? Thread::of(head) : nullptr;
}

/// |prev| is leaving the CPU. If it is still runnable it goes to the back of
/// the FIFO -- that is the rotation that makes this round-robin -- and its
/// slice is charged up to now first so the next set_next_thread() starts it
/// from a clean baseline.
auto RoundRobin::put_prev_thread(RunQueue &rq, Thread *prev) -> void {
    auto &queue = rq.queue<Discipline::Normal>();
    queue.verify();

    auto &ctx = prev->scheduler_state();
    if (!ctx.runqueue_state().is_active()) {
        // Parked, sleeping, dead: dequeue_thread() already recorded it.
        return;
    }

    charge(rq, prev);
    queue.enqueue(ctx);
}

/// |next| is about to run. It leaves the FIFO -- the running thread is not a
/// member, see enqueue_thread() -- and its slice starts now: prev_runtime is
/// the baseline SchedulerState::remaining_slice() measures from, so the whole
/// slice is left and the scheduler sets this CPU's preemption deadline a slice
/// from now; curr_started_time is where charge() measures elapsed time from.
/// The running thread picked again, as the one runnable thread is when its
/// slice ends, gets a new slice the same way.
auto RoundRobin::set_next_thread(RunQueue &rq, Thread *next) -> void {
    auto &queue = rq.queue<Discipline::Normal>();
    queue.verify();

    auto &ctx = next->scheduler_state();
    if (ctx.runqueue_state().is_active()) {
        queue.dequeue(ctx);
    }

    ctx.m_prev_exec_runtime = ctx.m_exec_runtime;
    rq.restart_current_slice();
}

auto RoundRobin::profile_changed_preempt(RunQueue &, Thread *, Thread *) const -> bool {
    return false;
}

/// Yielding under round-robin is giving up the rest of the slice: mark it
/// spent and let put_prev_thread() rotate. Pointless with nobody else queued.
auto RoundRobin::yield_thread(RunQueue &rq, Thread *curr) -> void {
    auto &queue = rq.queue<Discipline::Normal>();
    queue.verify();

    if (!queue.num_queued()) {
        return;
    }

    charge(rq, curr);
    rq.mark_preempt_pending();
}

auto RoundRobin::yield_to_thread(RunQueue &rq, Thread *curr, Thread *next) -> Status {
    rq.queue<Discipline::Normal>().verify();

    if (!next->scheduler_state().runqueue_state().is_active()) {
        return Status::BadState;
    }

    charge(rq, curr);
    rq.nominate_next_thread(next);
    return Status::Ok;
}

/// The slice is the RunQueue's scheduling period, fixed at init because nothing
/// in this discipline ever scales it. Timeslice::length() would otherwise read
/// a zero base, and every pick would set the CPU's preemption deadline to now.
auto RoundRobin::on_thread_init(RunQueue &rq, Thread *thread) -> void {
    auto &timeslice = thread->scheduler_state().m_timeslice;
    if (!timeslice.is_custom_timeslice()) {
        timeslice.m_base = static_cast<u32>(scheduling_period().raw());
    }
}

/// Required of every discipline, so it has to exist; nothing calls it. A slice
/// ends at the CPU's preemption deadline, not on a tick.
auto RoundRobin::on_thread_tick(RunQueue &, Thread *, bool) -> void {}

auto RoundRobin::num_queued(RunQueue &rq) const -> usize {
    return rq.queue<Discipline::Normal>().num_queued();
}

} // namespace ours::task
