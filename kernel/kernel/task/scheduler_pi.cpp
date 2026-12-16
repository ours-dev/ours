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
        profile.recompute_effective_profile();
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
            profile.recompute_effective_profile();
        }
        update_dynamic_params(oldep, profile.effective);
    }
}

template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, OwnedWaitQueue &owq,
                           UpdateDynamicParams update_dynamic_params) -> void {}

/// |thread|'s base profile has just been replaced, with its PI lock held by
/// the caller. Works out the effective profile from it again, and puts the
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
auto Scheduler::on_thread_base_profile_overrided(Thread &thread) -> void {
    auto &context = thread.scheduler_state();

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

        auto &profile = context.m_profile;
        auto const state = thread.state();
        if (state != Thread::State::Ready && state != Thread::State::Running) {
            profile.recompute_effective_profile();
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
            profile.recompute_effective_profile();
            return;
        }

        scheduler.assert_thread_in_scheduler(&thread);

        using enum DequeueOptions;
        [[maybe_unused]]
        auto const dequeued = scheduler.dequeue_thread(&thread, Save | SkipClock);
        DEBUG_ASSERT(Status::Ok == dequeued);

        profile.recompute_effective_profile();

        [[maybe_unused]]
        auto const enqueued =
            scheduler.enqueue_thread(&thread, EnqueueOptions::Restore | EnqueueOptions::SkipClock);
        DEBUG_ASSERT(Status::Ok == enqueued);
        return;
    }
}

template <typename Target>
auto Scheduler::on_upstream_thread_base_profile_overrided(Thread &thread, Target &target) -> void {}

template <typename Upstream, typename Target>
auto Scheduler::join_node_to_pi_graph(Upstream &upstream, Target &target) -> void {}

template <typename Upstream, typename Target>
auto Scheduler::split_node_from_pi_graph(Upstream &upstream, Target &target) -> void {}

template auto Scheduler::on_upstream_thread_base_profile_overrided(Thread &, Thread &) -> void;
template auto Scheduler::on_upstream_thread_base_profile_overrided(Thread &, OwnedWaitQueue &)
    -> void;

template auto Scheduler::join_node_to_pi_graph(Thread &, OwnedWaitQueue &) -> void;
template auto Scheduler::join_node_to_pi_graph(OwnedWaitQueue &, Thread &) -> void;

template auto Scheduler::split_node_from_pi_graph(Thread &, OwnedWaitQueue &) -> void;
template auto Scheduler::split_node_from_pi_graph(OwnedWaitQueue &, Thread &) -> void;
} // namespace ours::task