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

    if (auto const which_cpu = context.curr_cpu(); which_cpu != INVALID_CPU_NUM) {
        auto &scheduler = Scheduler::Current::get(which_cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};

        scheduler.assert_thread_in_scheduler(&thread);

        auto const state = thread.state();
        if (state == Thread::State::Ready) {
            using enum DequeueOptions;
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
            [[maybe_unused]]
            auto const status = scheduler.enqueue_thread(&thread, Restore | SkipClock);
            DEBUG_ASSERT(Status::Ok == status);
        } else if (state == Thread::State::Running) {
            scheduler.set_next_thread(&thread);
        }
    } else {
        auto const oldep = profile.effective;
        if (auto wq = thread.waiter_state().wait_queue(); wq != nullptr) {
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
/// Whether the change may change who runs on that CPU is asked of the
/// thread's discipline (`profile_changed_preempt`), under the run queue lock,
/// and a yes asks the CPU for a reschedule, so that a thread boosted to let go
/// of what a heavier one waits for need not wait for the end of the running
/// thread's slice. The answer is not worked out here from the weights: what a
/// weight means to the order of the queue, and what a reschedule does to the
/// running thread, are the discipline's to say (round-robin sends the running
/// thread to the back of its queue at each), and a discipline with no answer
/// gets no reschedule. No discipline answers yes yet -- round-robin never
/// will, and Fair has no answer of its own -- so for now a change takes effect
/// at the CPU's next reschedule for another reason: the end of the slice, a
/// block or a wakeup. A thread of another discipline than the running one is
/// not asked about: it is ranked by discipline, as a woken one is
/// (Scheduler::unpark_preempt()), so the CPU reschedules if the thread's
/// discipline outranks the running one's -- a new base profile may have moved
/// it to another -- and not otherwise. Nor is a CPU that runs its idle thread,
/// which is always asked to reschedule, as there is nothing there to weigh
/// against. The request is sent once the run queue lock is gone, and is paid at
/// the requesting CPU's next preemption point, after the PI locks its caller
/// holds are let go.
auto Scheduler::on_thread_profile_changed(Thread &thread) -> void {
    auto &context = thread.scheduler_state();

    auto resched_cpu = INVALID_CPU_NUM;
    for (;;) {
        auto const which_cpu = context.curr_cpu();
        auto &scheduler = Scheduler::Current::get(which_cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};

        if (context.curr_cpu() != which_cpu ||
            context.runqueue_state().is_transient_state_migrating()) {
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

        context.recompute_profile();

        [[maybe_unused]]
        auto const enqueued =
            scheduler.enqueue_thread(&thread, EnqueueOptions::Restore | EnqueueOptions::SkipClock);
        DEBUG_ASSERT(Status::Ok == enqueued);

        auto *const curr = scheduler.m_run_queue.current_thread();
        auto const theirs = curr->scheduler_state().discipline();
        if (curr->is_idle_thread() || context.discipline() > theirs) {
            resched_cpu = which_cpu;
        } else if (context.discipline() == theirs && context.schedule()->profile_changed_preempt(
                                                         scheduler.m_run_queue, curr, &thread)) {
            resched_cpu = which_cpu;
        }
        break;
    }

    if (resched_cpu != INVALID_CPU_NUM) {
        SCHEDULE_PROFILE_RESCHEDULES.add(resched_cpu, 1);
        reschedule_mask(CpuMask::of(resched_cpu));
    }
}

auto Scheduler::Current::num_profile_reschedules(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_PROFILE_RESCHEDULES.get(cpu));
}
} // namespace ours::task