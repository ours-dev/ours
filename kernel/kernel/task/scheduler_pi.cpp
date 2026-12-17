#include <ours/task/owned_wait_queue.hpp>

#include "ours/task/schedule.hpp"
#include "ours/task/scheduler.hpp"
#include <arch/spin_hint.hpp>

namespace ours::task {
/// CRTP base class.
class Scheduler::Pi {
    using Self = Scheduler::Pi;

  public:
    template <typename Upstream, typename UpdateDynamicParams>
    static auto common(Upstream &upstream, Thread &thread,
                       UpdateDynamicParams update_dynamic_params) -> void;

    template <typename Upstream, typename UpdateDynamicParams>
    static auto common(Upstream &upstream, OwnedWaitQueue &owq,
                       UpdateDynamicParams update_dynamic_params) -> void;
};

template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, Thread &thread,
                           UpdateDynamicParams update_dynamic_params) -> void {
    auto &context = thread.scheduler_state();
    auto &profile = context.m_profile;

    // Is the thread in active state?
    if (auto const which_cpu = context.curr_cpu(); which_cpu != INVALID_CPU_NUM) {
        auto &scheduler = Scheduler::Current::get(which_cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};

        scheduler.assert_thread_in_scheduler(&thread);

        auto const state = thread.state();
        if (state == Thread::State::Ready) {
            using enum DequeueOptions;
            // We are in queue. The change of it's priority must effects on where to place this thread.
            // Not a sleeper's dequeue, so it is never delayed.
            [[maybe_unused]]
            auto const status = scheduler.dequeue_thread(&thread, Save | SkipClock);
            DEBUG_ASSERT(Status::Ok == status);
        } else if (state == Thread::State::Running) {
            scheduler.put_prev_thread(&thread);
        }

        auto const oldep = profile.effective;
        context.recompute_profile();
        auto const newep = profile.effective;

        update_dynamic_params(oldep, newep);

        if (state == Thread::State::Ready) {
            using enum EnqueueOptions;
            // No schedule refuses an enqueue.
            [[maybe_unused]]
            auto const status = scheduler.enqueue_thread(&thread, Restore | SkipClock);
            DEBUG_ASSERT(Status::Ok == status);
        } else if (state == Thread::State::Running) {
            scheduler.set_next_thread(&thread);
        }

        // Almost finished. Try once to preempt.
    } else {
        auto const oldep = profile.effective;
        if (auto wq = thread.waiter_state().wait_queue(); wq != nullptr) {
            // If the thread is on a wait queue, then the change on it's profile will affects
            // wait queue's profile.
            wq->get_lock().assert_held();
            wq->update_parked_thread_effective_profile(&thread);
        } else {
            context.recompute_profile();
        }
        update_dynamic_params(oldep, profile.effective);
    }
}

template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, OwnedWaitQueue &owq,
                           UpdateDynamicParams update_dynamic_params) -> void {}

/// One of the two things |thread|'s effective profile is made of has just
/// changed -- its base profile replaced (Thread::override_base_profile()), or
/// the weight it inherits, which a propagation along the inheritance chain
/// moves (OwnedWaitQueue::complete_propagate()) -- with its PI lock held by
/// the caller. Works out the effective profile from them again, and puts the
/// thread back in its run queue where the new weight places it.
///
/// A queued thread's place in its run queue, and the queue's total weight,
/// depend on its weight, so the weight cannot be changed in place: the thread
/// comes off the queue, the profile is recomputed, and it goes back on, the
/// pair `Save | SkipClock` and `Restore | SkipClock` the discipline sees as a
/// re-placement and not as a sleep and a wakeup. The running thread goes
/// through the same pair: a discipline takes the thread off its run queue for
/// the whole time it runs, and so charges it and places it again without a
/// queue to put it in or take it from.
///
/// The thread is taken by the CPU it names, `curr_cpu()`, under that CPU's run
/// queue lock, which nests inside the PI lock the caller holds. It may have
/// left by the time the lock is held, and it may be on its way: a thread that
/// is Migrating is on no queue and still names the CPU it left, so dequeuing
/// it would take it off a queue it is not in and would leave the queue's count
/// and weight one thread short. That window is the two locks of a move, which
/// no thread waits for while it is in, so this waits for it to close, outside
/// the lock, and reads where the thread is again.
///
/// A thread that is on no queue and not running -- one that has not started, or
/// is parked or asleep -- has only its profile to recompute: its weight is read
/// when it is enqueued, which is when it wakes.
///
/// A change that may change who runs asks its CPU for a reschedule: a queued
/// thread that weighs more than it did may outrank what runs there, and a
/// running thread that weighs less may be outranked by one that waits. Which
/// it is, the discipline decides at that reschedule; without the request it
/// would decide at the CPU's next tick, and a thread boosted to let go of what
/// a heavier one waits for would wait that long to run. The request is sent
/// once the run queue lock is gone, and is paid at the requesting CPU's next
/// preemption point, after the PI locks its caller holds are let go.
auto Scheduler::on_thread_profile_changed(Thread &thread) -> void {
    auto &context = thread.scheduler_state();

    auto resched_cpu = INVALID_CPU_NUM;
    for (;;) {
        auto const which_cpu = context.curr_cpu();
        auto &scheduler = Scheduler::Current::get(which_cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};

        if (context.curr_cpu() != which_cpu ||
            context.runqueue_state().is_transient_state_migrating()) {
            // Moved, or moving: not ours to place until it lands.
            arch::spin_hint();
            continue;
        }

        auto const state = thread.state();
        if (state != Thread::State::Ready && state != Thread::State::Running) {
            context.recompute_profile();
            return;
        }

        if (state == Thread::State::Ready && !context.runqueue_state().is_active()) {
            // Picked to run next by a reschedule of this CPU that gave up the
            // run queue lock to wait for the PI lock this call holds, and so
            // taken out of the queue (Scheduler::pick_and_lock_next_thread()).
            // Nothing is ordered by its weight, so the new one is only
            // recorded; that reschedule puts the thread back in the queue at
            // it when it has the lock again, and picks anew. Dequeuing it
            // here would take a thread off a queue it is not in.
            context.recompute_profile();
            return;
        }

        scheduler.assert_thread_in_scheduler(&thread);

        using enum DequeueOptions;
        [[maybe_unused]]
        auto const dequeued = scheduler.dequeue_thread(&thread, Save | SkipClock);
        DEBUG_ASSERT(Status::Ok == dequeued);

        auto const old_weight = context.m_profile.effective.weight;
        context.recompute_profile();
        auto const new_weight = context.m_profile.effective.weight;

        [[maybe_unused]]
        auto const enqueued =
            scheduler.enqueue_thread(&thread, EnqueueOptions::Restore | EnqueueOptions::SkipClock);
        DEBUG_ASSERT(Status::Ok == enqueued);

        auto const may_preempt = state == Thread::State::Ready && new_weight > old_weight;
        auto const may_be_preempted = state == Thread::State::Running && new_weight < old_weight;
        if (may_preempt || may_be_preempted) {
            resched_cpu = which_cpu;
        }
        break;
    }

    if (resched_cpu != INVALID_CPU_NUM) {
        reschedule_mask(CpuMask::of(resched_cpu));
    }
}
} // namespace ours::task