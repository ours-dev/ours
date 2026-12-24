#include <ours/task/owned_wait_queue.hpp>

#include "ours/task/schedule.hpp"
#include "ours/task/scheduler.hpp"
#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>

namespace ours::task {
namespace {
    /// The reschedules a change of profile sent, kept by the CPU each was sent
    /// to (Scheduler::Current::num_profile_reschedules()).
    GKTL_COUNTER(SCHEDULE_PROFILE_RESCHEDULES, "schedule.profile_reschedules");
} // namespace

class Scheduler::Pi {
  public:
    /// The one body the four entries of Scheduler share: |upstream| is the node the propagation
    /// started from, |target| the node whose profile it reached, whose inputs (the base profile or
    /// the inherited one) the caller has written. Works out the effective profile from them again
    /// and puts |target| where it now belongs. |update_dynamic_params| is called with the old and
    /// the new effective profile once the new one is known, for what a discipline derives from a
    /// profile.
    ///
    /// The caller holds |target|'s lock: a thread's PI lock, with interrupts and preemption off,
    /// and, for a thread parked in a wait queue, the queue's lock too, or a queue's own lock. It
    /// holds no run queue lock, and this takes the run queue lock of the thread's CPU inside it,
    /// in the order PI lock, wait queue lock, run queue lock.
    template <typename Upstream, typename UpdateDynamicParams>
    static auto common(Upstream &upstream, Thread &thread,
                       UpdateDynamicParams update_dynamic_params) -> void;

    /// A queue is not scheduled and has no profile of its own, only the weights of its waiters,
    /// which the caller has written: there is nothing to place, only the callback to call.
    template <typename Upstream, typename UpdateDynamicParams>
    static auto common(Upstream &upstream, OwnedWaitQueue &owq,
                       UpdateDynamicParams update_dynamic_params) -> void;
};

/// A thread's effective profile is made of its base profile and the weight it inherits, and a
/// change of either is written by the caller and comes here with the thread's PI lock held.
///
/// A queued thread's place in its run queue, and the queue's total weight, depend on its weight,
/// so the weight cannot be changed in place: the thread comes off the queue, the profile is
/// recomputed, and it goes back on, the pair `Save | SkipClock` and `Restore | SkipClock` the
/// discipline sees as a re-placement and not as a sleep and a wakeup. The running thread goes
/// through the same pair: a discipline takes the thread off its run queue for the whole time it
/// runs, and so charges it and places it again without a queue to put it in or take it from.
///
/// The pair skips the clock, so that nothing is charged between its two halves, and the clock is
/// brought up to now before it. It stands at that CPU's last scheduling event, up to a slice ago,
/// since a CPU takes no tick while a thread runs, and what the running thread has run since then
/// was run at the old weights: charged after the change, it would count at the new ones.
///
/// The thread is taken by the CPU it names, `curr_cpu()`, under that CPU's run queue lock, which
/// nests inside the PI lock the caller holds. It may have left by the time the lock is held, and
/// it may be on its way: a thread that is Migrating is on no queue and still names the CPU it
/// left, so dequeuing it would take it off a queue it is not in and would leave the queue's count
/// and weight one thread short. That window is the two locks of a move, which no thread waits for
/// while it is in, so this waits for it to close, outside the lock, and reads where the thread is
/// again. SchedulerState::is_settled_on() asks both questions, in the order that a move which ends
/// between them cannot slip through.
///
/// A thread that is on no queue and not running -- one that has not started, or is asleep -- has
/// only its profile to recompute: its weight is read when it is enqueued, which is when it wakes.
/// A thread parked in a wait queue is placed there by its weight, so it is put back where its new
/// one gives it (WaitQueueBase::requeue_waiter_locked()), under the queue's lock, which the caller
/// holds. A thread a wake has taken off its queue but not yet placed on a run queue is parked and
/// in none, and has only its profile to recompute.
///
/// Whether the change may change who runs on that CPU is asked of the thread's discipline
/// (`profile_changed_preempt`), under the run queue lock, and a yes asks the CPU for a reschedule,
/// so that a thread boosted to let go of what a heavier one waits for need not wait for the end of
/// the running thread's slice. The answer is not worked out here from the weights: what a weight
/// means to the order of the queue, and what a reschedule does to the running thread, are the
/// discipline's to say (round-robin sends the running thread to the back of its queue at each, and
/// always answers no). After a no the change takes effect at the CPU's next reschedule for another
/// reason: the end of the slice, a block or a wakeup. A thread of another discipline than
/// the running one is not asked about: it is ranked by discipline, as a woken one is
/// (Scheduler::unpark_preempt()), so the CPU reschedules if the thread's discipline outranks the
/// running one's -- a new base profile may have moved it to another -- and not otherwise. Nor is a
/// CPU that runs its idle thread, which is always asked to reschedule, as there is nothing there
/// to weigh against. The request is sent once the run queue lock is gone, and is paid at the
/// requesting CPU's next preemption point, after the PI locks its caller holds are let go.
template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, Thread &thread,
                           UpdateDynamicParams update_dynamic_params) -> void {
    auto &context = thread.scheduler_state();
    auto &profile = context.m_profile;

    // A parked thread is on no run queue and on no CPU, and nothing wakes it while the caller
    // holds its PI lock, so its state does not change under this. Its wait queue's lock is the
    // caller's, held for any thread parked in one.
    if (thread.is_state_parked()) {
        auto const old_ep = profile.effective;
        context.recompute_profile();
        if (auto *const queue = thread.waiter_state().wait_queue(); queue != nullptr) {
            // Held by the chain walk that reached this thread, under its token.
            queue->get_lock().assert_held();
            queue->requeue_waiter_locked(&thread);
        }
        update_dynamic_params(upstream, thread, old_ep, profile.effective);
        return;
    }

    auto resched_cpu = INVALID_CPU_NUM;
    for (;;) {
        auto const which_cpu = context.curr_cpu();
        auto &scheduler = Scheduler::Current::get(which_cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};

        if (!context.is_settled_on(which_cpu)) {
            arch::spin_hint();
            continue;
        }

        auto const old_ep = profile.effective;

        if (!thread.is_state_runnable()) {
            context.recompute_profile();
            update_dynamic_params(upstream, thread, old_ep, profile.effective);
            return;
        }

        if (thread.is_state_ready() && !context.runqueue_state().is_active()) {
            // Picked to run next by a reschedule of this CPU that gave up the run queue lock to
            // wait for the PI lock this call holds, and so taken out of the queue
            // (Scheduler::pick_and_lock_next_thread()). Nothing is ordered by its weight, so the
            // new one is only recorded; that reschedule puts the thread back in the queue at it
            // when it has the lock again, and picks anew. Dequeuing it here would take a thread
            // off a queue it is not in.
            context.recompute_profile();
            update_dynamic_params(upstream, thread, old_ep, profile.effective);
            return;
        }

        scheduler.assert_thread_in_scheduler(&thread);

        scheduler.update_runtime();

        using enum DequeueOptions;
        [[maybe_unused]]
        auto const dequeued = scheduler.dequeue_thread(&thread, Save | SkipClock);
        DEBUG_ASSERT(Status::Ok == dequeued);

        context.recompute_profile();
        update_dynamic_params(upstream, thread, old_ep, profile.effective);

        [[maybe_unused]]
        auto const enqueued =
            scheduler.enqueue_thread(&thread, EnqueueOptions::Restore | EnqueueOptions::SkipClock);
        DEBUG_ASSERT(Status::Ok == enqueued);

        auto *const curr = scheduler.m_run_queue.current_thread();
        auto const theirs = curr->scheduler_state().discipline();
        if (curr->is_idle_thread() || context.discipline() > theirs) {
            resched_cpu = which_cpu;
        } else if (context.discipline() == theirs &&
                   context.schedule()->profile_changed_preempt(scheduler.m_run_queue, curr, &thread,
                                                               old_ep)) {
            resched_cpu = which_cpu;
        }
        break;
    }

    if (resched_cpu != INVALID_CPU_NUM) {
        SCHEDULE_PROFILE_RESCHEDULES.add(resched_cpu, 1);
        reschedule_mask(CpuMask::of(resched_cpu));
    }
}

template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, OwnedWaitQueue &owq,
                           UpdateDynamicParams update_dynamic_params) -> void {
    auto const ep = owq.effective_profile();
    update_dynamic_params(upstream, owq, ep, ep);
}

auto Scheduler::thread_base_profile_changed(Thread &thread) -> void {
    Pi::common(thread, thread,
               [](auto &, auto &, EffectiveProfile const &, EffectiveProfile const &) {});
}

template <typename Target>
auto Scheduler::upstream_thread_base_profile_changed(Thread const &upstream, Target &target)
    -> void {
    if constexpr (std::is_same_v<Target, Thread>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target,
               [](auto &, auto &, EffectiveProfile const &, EffectiveProfile const &) {});
}

template <typename Upstream, typename Target>
auto Scheduler::join_node_to_pi_graph(Upstream const &upstream, Target &target) -> void {
    if constexpr (std::is_same_v<Upstream, Target>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target,
               [](auto &, auto &, EffectiveProfile const &, EffectiveProfile const &) {});
}

template <typename Upstream, typename Target>
auto Scheduler::split_node_from_pi_graph(Upstream &upstream, Target &target) -> void {
    if constexpr (std::is_same_v<Upstream, Target>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target,
               [](auto &, auto &, EffectiveProfile const &, EffectiveProfile const &) {});
}

// The instantiations complete_propagate() and the base profile's writers need: an owner thread as
// target, from the thread or the queue the propagation started at. A queue as target is called
// for its callback alone.
template auto Scheduler::upstream_thread_base_profile_changed(Thread const &, Thread &) -> void;
template auto Scheduler::upstream_thread_base_profile_changed(Thread const &, OwnedWaitQueue &)
    -> void;
template auto Scheduler::join_node_to_pi_graph(Thread const &, Thread &) -> void;
template auto Scheduler::join_node_to_pi_graph(OwnedWaitQueue const &, Thread &) -> void;
template auto Scheduler::join_node_to_pi_graph(Thread const &, OwnedWaitQueue &) -> void;
template auto Scheduler::split_node_from_pi_graph(Thread &, Thread &) -> void;
template auto Scheduler::split_node_from_pi_graph(OwnedWaitQueue &, Thread &) -> void;
template auto Scheduler::split_node_from_pi_graph(Thread &, OwnedWaitQueue &) -> void;

auto Scheduler::Current::num_profile_reschedules(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_PROFILE_RESCHEDULES.get(cpu));
}
} // namespace ours::task