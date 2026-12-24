/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/rr.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

namespace ours::task {

/// charge_current() advances the accounting clock even when the thread keeps the CPU.
auto RoundRobin::charge(RunQueue &rq, Thread *curr) -> void {
    auto const elapsed = rq.charge_current();
    if (elapsed == SchedDuration{0}) [[unlikely]] {
        return;
    }

    curr->scheduler_state().m_exec_runtime += elapsed;
}

// The pick may keep the running thread without set_next_thread(), so a spent slice is renewed
// here: left spent, it would end the next deadline as soon as it is set, over and over.
auto RoundRobin::update_thread(RunQueue &rq, Thread *curr) -> void {
    charge(rq, curr);
    if (slice_left(rq, curr) == SchedDuration{0}) {
        auto &ctx = curr->scheduler_state();
        ctx.m_slice_start_runtime = ctx.m_exec_runtime;
    }
}

auto RrRunQueue::enqueue(SchedulerState &ctx) -> void {
    ctx.m_rr.ticket = m_arrivals;
    m_arrivals += 1;
    m_queue.push_back(ctx);
    m_num_queued += 1;
}

auto RrRunQueue::restore(SchedulerState &ctx) -> void {
    // Only a context this queue stamped can be put back by its stamp.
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

    // The running thread is not on the FIFO (set_next_thread() took it off), so an enqueue of it is
    // a request to re-queue, which put_prev_thread() honours: here it is a no-op. It is left
    // active, because put_prev_thread() re-queues a thread only if it is, and a running thread
    // dequeued for a profile change (Scheduler::Pi::common()) and enqueued again
    // would otherwise be dropped from the FIFO at its next switch.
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

    // As enqueue: the running thread already left the FIFO at set_next_thread(), so the only thing
    // to record is that it is no longer queueable. Charging it first keeps its rq honest.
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

/// |prev| is leaving the CPU. If it is still runnable it goes to the back of the FIFO, the rotation
/// that makes this round-robin, and its slice is charged up to now first so the next
/// set_next_thread() starts it from a clean baseline.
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

/// The running thread leaves the FIFO and starts a full slice.
auto RoundRobin::set_next_thread(RunQueue &rq, Thread *next) -> void {
    auto &queue = rq.queue<Discipline::Normal>();
    queue.verify();

    auto &ctx = next->scheduler_state();
    if (ctx.runqueue_state().is_active()) {
        queue.dequeue(ctx);
    }

    ctx.m_slice_start_runtime = ctx.m_exec_runtime;
    rq.restart_current_slice();
}

/// A late charge can exceed the slice. Report it as spent, never as negative time.
auto RoundRobin::slice_left(RunQueue &, Thread *const thread) const -> SchedDuration {
    auto const &ctx = thread->scheduler_state();
    auto const spent = ctx.m_exec_runtime - ctx.m_slice_start_runtime;
    auto const left = ctx.m_timeslice.length() - spent;
    return left <= SchedDuration{0} ? SchedDuration{0} : left;
}

auto RoundRobin::evaluate_preempt(RunQueue &, Thread *, Thread *,
                                  ustl::Option<Weight> const old_weight) const -> bool {
    return !old_weight;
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

    charge(rq, curr);
    rq.nominate_next_thread(next);
    return Status::Ok;
}

/// The slice is the RunQueue's scheduling period, fixed at init because nothing in this discipline
/// scales it; Timeslice::length() would otherwise read a zero base, and every pick would set the
/// CPU's preemption deadline to now.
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
