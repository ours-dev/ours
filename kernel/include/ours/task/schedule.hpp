/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULE_HPP
#define OURS_TASK_SCHEDULE_HPP 1

#include <ours/compiler.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/status.hpp>
#include <ours/task/scheduler_config.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_types.hpp>

#include <ustl/dyn.hpp>
#include <ustl/option.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::task {
/// [[=bits::Enumask]]
enum class EnqueueOptions {
    None,

    /// Paired with DequeueOptions::Sleep. Make thread runnable.
    WakeUp = 1_bit,

    /// The thread comes from another run queue. Scheduler::activate_thread() adds it for one that
    /// is Migrating.
    Migrated = 2_bit,

    /// Paired with DequeueOptions::Save
    Restore = 3_bit,

    /// Paired with DequeueOptions::Simulate. An enqueue that inserts nothing. Read by no
    /// discipline.
    Simulate = 4_bit,

    /// The thread goes to the front of the queue. Read by no discipline.
    Front = 10_bit,

    Initial = 11_bit,

    /// The thread stays on this CPU. Read by no discipline: a wakeup is kept on the calling CPU
    /// with UnparkOptions::ThisCpu.
    ThisCpu = 12_bit,
};
USTL_ENABLE_ENUM_BITMASK(EnqueueOptions);

/// [[=bits::Enumask]]
enum class DequeueOptions {
    None,

    /// Paired with EnqueueOptions::WakeUp. Make thread no longer runnable.
    Sleep = 1_bit,

    /// The thread leaves for another run queue. Passed by no caller: Scheduler::deactivate_thread()
    /// is called with None.
    Migrating = 2_bit,

    /// Paired with EnqueueOptions::Restore
    Save = 3_bit,

    /// Paired with EnqueueOptions::Simulate. A dequeue that takes nothing out. Read by no
    /// discipline.
    Simulate = 4_bit,

    /// The thread leaves the queue now: the discipline may not answer Status::Delayed. Passed by no
    /// caller.
    Delayed = 10_bit,
};
USTL_ENABLE_ENUM_BITMASK(DequeueOptions);

/// What the scheduler asks of a discipline, as an interface in the sense of
/// ustl::Dyn: a discipline is a plain class that has these member functions,
/// with no base class and no virtual function, and the Scheduler reaches it
/// through a ustl::Ref<Schedule>.
///
/// Six methods have no default, so a discipline must have them: enqueue_thread, dequeue_thread,
/// evaluate_next_thread, slice_left, on_thread_tick and num_queued. Every other method is optional.
/// A discipline without it gets the answer written beside the method below -- nothing, or a status
/// -- once, where the method is declared, instead of in every discipline.
///
/// The named accessors check the caller's lock before the erased call. In their
/// annotations |first| is the RunQueue argument. A discipline can also declare
/// `TA_REQUIRES(rq.lock())` on its implementation to check the body.

/// [Required] Insert |thread| to runqueue.
///
/// Return Status::Ok if enqueue action really happened.
USTL_DYN_MEMBER(EnqueueThread, enqueue_thread, TA_REQUIRES(first.lock()));

/// [Required] Remove |thread| from runqueue.
///
/// Return Status::Ok if dequeue action really happened. Status::Delayed if delay
/// to dequeue.
USTL_DYN_MEMBER(DequeueThread, dequeue_thread, TA_REQUIRES(first.lock()));

/// [Required] The thread that should run next on |rq|'s CPU, or null if this
/// discipline has none.
///
/// Behavior: the disciplines are asked in order of rank (DISCIPLINES_BY_RANK), and the first answer
/// is taken. A discipline that ranks above another answers |curr|, the running thread, while that
/// is its own and can run on; after a null the CPU may go to a lower one.
USTL_DYN_MEMBER(EvaluateNextThread, evaluate_next_thread, TA_REQUIRES(first.lock()));

/// [Required] How long |next| may run before |rq|'s CPU has to pick again.
///
/// Behavior: asked at every pick, for the thread set_next_thread() has just made the running
/// one or for the running thread the pick kept. The CPU's preemption deadline is set from the
/// answer (Scheduler::set_slice_deadline()) and nothing else ends a slice, so this is also
/// where a discipline says when a waiting thread gets the CPU with nothing happening to it.
USTL_DYN_MEMBER(SliceLeft, slice_left, TA_REQUIRES(first.lock()));

/// [Required] A scheduling tick came while |curr| ran; |queued| says whether it is on the run
/// queue.
///
/// Behavior: called by nobody, as a slice ends at the CPU's preemption deadline.
USTL_DYN_MEMBER(OnThreadTick, on_thread_tick, TA_REQUIRES(first.lock()));

/// [Required] The number of threads queued on |rq|'s CPU for this discipline.
USTL_DYN_MEMBER(NumQueued, num_queued, TA_REQUIRES(first.lock()));

/// [Optional, does nothing] |curr| yields the CPU.
USTL_DYN_MEMBER_OR(YieldThread, yield_thread, ustl::dyn::Ignore{}, TA_REQUIRES(first.lock()));

/// [Optional, Status::NotSupported] |curr| yields to |next| in particular.
USTL_DYN_MEMBER_OR(YieldToThread, yield_to_thread, ustl::dyn::Returns<Status::NotSupported>{},
                   TA_REQUIRES(first.lock()));

/// [Optional, true] Whether |thread|, newly in |rq| or newly reweighted there, makes its CPU pick
/// again.
///
/// Behavior: |old_weight| is none for a thread that came, woken or moved in, and the weight it had
/// for one reweighted, which may be |curr|, the running thread. Asked only when both are of this
/// discipline and |curr| is not the idle thread, with the clock up to date; |curr| may be about to
/// block, and the answer then changes nothing. A reschedule is also how the CPU learns of a new
/// waiter as it sets the deadline, so a no for a thread that came has to leave that deadline right.
///
/// Returns:
///   - true: pick again. The safe answer, at the price of a reschedule.
///   - false: the change takes effect at the CPU's next reschedule for another reason.
USTL_DYN_MEMBER_OR(EvaluatePreempt, evaluate_preempt, ustl::dyn::Returns<true>{},
                   TA_REQUIRES(first.lock()));

/// [Optional, does nothing] Takes the CPU from |prev|, the running thread.
///
/// Behavior: also called for a thread that yields and may be picked again, and not when a
/// pick otherwise keeps the running thread.
USTL_DYN_MEMBER_OR(PutPrevThread, put_prev_thread, ustl::dyn::Ignore{}, TA_REQUIRES(first.lock()));

/// [Optional, does nothing] Makes |next| the running thread.
///
/// Behavior: not called when a pick keeps the running thread, unless it yielded.
USTL_DYN_MEMBER_OR(SetNextThread, set_next_thread, ustl::dyn::Ignore{}, TA_REQUIRES(first.lock()));

/// [Optional, does nothing] Charges |curr|, the running thread, up to the clock.
///
/// Behavior: a slice or request found spent is renewed here, as slice_left() is asked of a
/// kept thread with no set_next_thread() before it.
USTL_DYN_MEMBER_OR(UpdateThread, update_thread, ustl::dyn::Ignore{}, TA_REQUIRES(first.lock()));

/// [Optional, Status::Unimplemented] Replace the base profile of |thread|.
USTL_DYN_MEMBER_OR(OverrideThreadBaseProfile, override_thread_base_profile,
                   ustl::dyn::Returns<Status::Unimplemented>{}, TA_REQUIRES(first.lock()));

/// [Optional, does nothing] |thread| was created, or is an idle thread its CPU adopts
/// (Scheduler::init_first_thread()), and belongs to this discipline.
USTL_DYN_MEMBER_OR(OnThreadInit, on_thread_init, ustl::dyn::Ignore{});

/// [Optional, does nothing] |thread| is gone.
///
/// Behavior: not called, as Scheduler::on_thread_dead() does not pass it on.
USTL_DYN_MEMBER_OR(OnThreadDead, on_thread_dead, ustl::dyn::Ignore{});

/// [Optional, does nothing] |thread| was just woken and enqueued.
USTL_DYN_MEMBER_OR(OnThreadUnpark, on_thread_unpark, ustl::dyn::Ignore{},
                   TA_REQUIRES(first.lock()));

/// [Optional, INVALID_CPU_NUM] Attempts to assign a target CPU on which |thread|
/// will run, among |candidates|. INVALID_CPU_NUM if it has no preference.
USTL_DYN_MEMBER_OR(SelectTargetCpu, select_target_cpu, ustl::dyn::Returns<INVALID_CPU_NUM>{});

/// [Optional, Status::Unsupported] Migrates |thread| onto new CPU specified by
/// |cpunum|. Return Status::Ok if the migration was performed.
USTL_DYN_MEMBER_OR(MigrateThread, migrate_thread, ustl::dyn::Returns<Status::Unsupported>{});

using Schedule = ustl::Dyn<
    ustl::Method<EnqueueThread, auto(RunQueue &, Thread *, EnqueueOptions)->Status>,
    ustl::Method<DequeueThread, auto(RunQueue &, Thread *, DequeueOptions)->Status>,
    ustl::Method<EvaluateNextThread, auto(RunQueue &, Thread *)->Thread *>,
    ustl::Method<SliceLeft, auto(RunQueue &, Thread *)->SchedDuration>,
    ustl::Method<OnThreadTick, auto(RunQueue &, Thread *, bool)->void>,
    ustl::Method<NumQueued, auto(RunQueue &)->usize>,
    ustl::Method<YieldThread, auto(RunQueue &, Thread *)->void>,
    ustl::Method<YieldToThread, auto(RunQueue &, Thread *, Thread *)->Status>,
    ustl::Method<EvaluatePreempt, auto(RunQueue &, Thread *, Thread *, ustl::Option<Weight>)->bool>,
    ustl::Method<PutPrevThread, auto(RunQueue &, Thread *)->void>,
    ustl::Method<SetNextThread, auto(RunQueue &, Thread *)->void>,
    ustl::Method<UpdateThread, auto(RunQueue &, Thread *)->void>,
    ustl::Method<OverrideThreadBaseProfile,
                 auto(RunQueue &, Thread *, BaseProfile const &)->Status>,
    ustl::Method<OnThreadInit, auto(RunQueue &, Thread *)->void>,
    ustl::Method<OnThreadDead, auto(RunQueue &, Thread *)->void>,
    ustl::Method<OnThreadUnpark, auto(RunQueue &, Thread *)->void>,
    ustl::Method<SelectTargetCpu, auto(Thread *, CpuMask const &)->CpuNum>,
    ustl::Method<MigrateThread, auto(Thread *, CpuNum)->Status>>;

/// The schedule that implements |discipline|, or an empty reference when none
/// does -- Deadline has none today. It is the one place that knows which class
/// each discipline is; a thread's SchedulerState holds the answer for its own
/// discipline (SchedulerState::schedule()), so a call on a thread does not ask
/// again.
///
/// Defined in scheduler.cpp, where the choice of the normal discipline is made
/// at build time (`sched_normal_discipline`).
auto find_schedule(Discipline discipline) -> ustl::Ref<Schedule>;

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULE_HPP
