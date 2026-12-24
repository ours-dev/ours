/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_STATE_HPP
#define OURS_TASK_SCHEDULER_STATE_HPP 1

#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/sync/types.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_types.hpp>

#include <atomic>

#include <gktl/mixin/comparable.hpp>
#include <ustl/chrono/duration.hpp>
#include <ustl/collections/intrusive/list_hook.hpp>
#include <ustl/collections/intrusive/set_hook.hpp>

// #include <cnl/fraction.hpp>

namespace ours::task {
class CpuAffinity {
    using Self = CpuAffinity;

  public:
    enum class Kind { Hard, Soft };

    /// Each affinity is a mask this object owns plus a pointer that usually aims at it. The owning
    /// form is the safe one, with the plain name: it copies the mask, so a temporary is fine. The
    /// tracking form exists because a thread whose affinity is "wherever is online" must keep
    /// following Cpu::online_mask() as secondaries come up, which a copy would freeze at the boot
    /// CPU alone. Both masks start out unrestricted (cpu_all_mask()), not null:
    /// get_available_mask() dereferences both unconditionally, and "not yet narrowed" is a wider
    /// set than any real machine, so a later set only restricts it.
    CpuAffinity()
        : m_owned_soft(cpu_all_mask())
        , m_owned_hard(cpu_all_mask())
        , m_soft_affinity(&m_owned_soft)
        , m_hard_affinity(&m_owned_hard) {}

    /// The pointers aim into this object, so a copy or move would leave the copy pointing at its
    /// own masks. A CpuAffinity lives inside a Thread's scheduling context and is built in place
    /// with it, so neither is needed.
    CpuAffinity(Self const &) = delete;
    CpuAffinity(Self &&) = delete;
    auto operator=(Self const &) -> Self & = delete;
    auto operator=(Self &&) -> Self & = delete;

    /// Takes a copy of |affinity_mask|: safe for any mask, a temporary included, unless the caller
    /// needs later changes to |affinity_mask| to be followed.
    FORCE_INLINE
    auto set_affinity_soft(CpuMask const &affinity_mask) -> void {
        m_owned_soft.store(affinity_mask, std::memory_order_relaxed);
        m_soft_affinity = &m_owned_soft;
    }

    FORCE_INLINE
    auto set_affinity_hard(CpuMask const &affinity_mask) -> void {
        m_owned_hard.store(affinity_mask, std::memory_order_relaxed);
        m_hard_affinity = &m_owned_hard;
    }

    /// Tracks |affinity_mask| in place instead of copying it, so later changes to it are changes to
    /// this thread's affinity. |affinity_mask| MUST outlive the thread: for masks that live as long
    /// as the kernel, Cpu::online_mask_live() above all; anything else wants the copying form. It
    /// is an atomic cell because secondaries publish themselves into Cpu's Online mask from their
    /// own bring-up path, so a plain reference would race.
    FORCE_INLINE
    auto set_affinity_soft_shared(std::atomic<CpuMask> const &affinity_mask) -> void {
        m_soft_affinity = &affinity_mask;
    }

    FORCE_INLINE
    auto set_affinity_hard_shared(std::atomic<CpuMask> const &affinity_mask) -> void {
        m_hard_affinity = &affinity_mask;
    }

    [[nodiscard]]
    auto get_available_mask(CpuMask const &mask) const -> CpuMask {
        // Relaxed: this only narrows a candidate set, a CPU that joins between the two loads is
        // simply not offered this time, and nothing is published through the masks.
        auto const available_mask = mask & m_hard_affinity->load(std::memory_order_relaxed);
        if (auto const available_mask_relaxed =
                available_mask & m_soft_affinity->load(std::memory_order_relaxed);
            available_mask_relaxed.any()) {
            return available_mask_relaxed;
        }

        return available_mask;
    }

  private:
    friend class Scheduler;

    /// Storage for the copying setters, read through the pointers below, never directly, because
    /// the sharing setters leave these stale on purpose. Atomic so the two pointers have one type:
    /// they aim here or at a kernel-lifetime mask other CPUs write. The owned case never contends,
    /// since an affinity is set under the thread's PI lock.
    std::atomic<CpuMask> m_owned_soft;
    std::atomic<CpuMask> m_owned_hard;

    std::atomic<CpuMask> const *m_soft_affinity;
    std::atomic<CpuMask> const *m_hard_affinity;
};

class RunQueueState {
    using Self = RunQueueState;

  public:
    /// TODO(SmallHuaZi): two gaps in this state machine, see the header comment
    /// of scheduler.cpp for the surrounding semantics.
    ///   1. DequeueDelayed has neither a setter nor a predicate below, so the
    ///      Status::Delayed path of Scheduler::reschedule_common cannot record
    ///      itself and leaves the object stuck in Rescheduling.
    ///   2. Rescheduling has no clearing point: a thread that is merely
    ///      preempted and re-queued (Scheduler::put_prev_thread) keeps it
    ///      forever, since only activate_thread sets Queueing back.
    enum class TransientState : u8 {
        /// The object is not on runqueue.
        None,
        /// The object is on runqueue.
        Queueing,
        /// The object was left on the runqueue by a deliberately delayed
        /// dequeue (see Fair::try_to_delay_dequeue, SCHED_DELAY_DEQUEUE).
        DequeueDelayed,
        /// Runnable, in flight between runqueues: never merely "off the runqueue", which is None.
        Migrating,
        /// The object is been rescheduling by current scheduler.
        Rescheduling,
    };

    /// Is it able to enqueue itself?
    auto is_active() const -> bool {
        return m_queue_state == Disposition::Enqueued;
    }

    auto on_enqueue() -> void {
        m_queue_state = Disposition::Enqueued;
    }

    auto on_dequeue() -> void {
        m_queue_state = Disposition::Associated;
    }

    auto is_transient_state_queueing() const -> bool {
        return m_transient_state.load(std::memory_order_acquire) == TransientState::Queueing;
    }

    auto is_transient_state_migrating() const -> bool {
        return m_transient_state.load(std::memory_order_acquire) == TransientState::Migrating;
    }

    auto is_transient_state_rescheduling() const -> bool {
        return m_transient_state.load(std::memory_order_acquire) == TransientState::Rescheduling;
    }

    /// Called only by scheduler
    auto set_transient_state_none() -> void {
        m_transient_state.store(TransientState::None, std::memory_order_release);
    }

    auto set_transient_state_queueing() -> void {
        m_transient_state.store(TransientState::Queueing, std::memory_order_release);
    }

    auto set_transient_state_migrating() -> void {
        m_transient_state.store(TransientState::Migrating, std::memory_order_release);
    }

    auto set_transient_state_rescheduling() -> void {
        m_transient_state.store(TransientState::Rescheduling, std::memory_order_release);
    }

  private:
    friend class SchedulerState;
    friend class Scheduler;

    enum class Disposition : u8 {
        Unassociated,
        Associated,
        Enqueued,
        Stolen,
    };
    Disposition m_queue_state{Disposition::Unassociated};
    /// Released on every write, so that who reads it also sees what the writer did before.
    std::atomic<TransientState> m_transient_state{TransientState::None};
};

/// The Fair discipline's private per-thread state, owned by the discipline that reads it. Nothing
/// outside `fair.*` reads these except through two accessors: `virtual_deadline()` (Fair's
/// run-queue comparator) and `vruntime()` (Fair's run queue).
/// SchedulerState holds one such sub-struct per discipline that has private per-thread state.
struct FairState {
    SchedTime deadline;
    SchedDuration vruntime;
    SchedDuration vdeadline;
    /// The service it was owed when it left the queue: its lag times the weight it had then,
    /// negative if it owed. Not the lag, which is virtual time and stands for another amount of
    /// service at another weight, and the weight can change before the thread is placed again.
    WeightedTime owed;
    /// What it owes and is not asked for while others wait for something it holds, in the same unit:
    /// negative, or zero (Fair::take_owed()).
    WeightedTime debt_aside;
    /// The service that was left of its request then, in the same unit and for the same reason. For
    /// a thread that is placed again without having slept, and goes on with the request.
    WeightedTime request_left;
    usize generations;
    /// Woken, and not run since (Fair::slice_left()).
    bool is_awaiting_first_run;
    /// Gave the CPU up (Fair::yield_thread()), and has not been picked since.
    bool has_yielded;
};

/// The round-robin discipline's per-thread state: where the thread stands in
/// its CPU's FIFO. Owned by RrRunQueue, which stamps a thread as it joins the
/// back of the queue and keeps the queue in the order of the stamps, so that a
/// thread taken out only to be placed again (DequeueOptions::Save, then
/// EnqueueOptions::Restore) goes back where it was rather than to the back.
struct RrState {
    /// The queue's count of arrivals when this thread last joined it.
    u64 ticket;
};

struct Metric {
    auto inc_context_switch_count(bool is_involuntary) -> void {
        if (is_involuntary) {
            num_uneager_context_switch += 1;
        } else {
            num_eager_context_switch += 1;
        }
    }

    usize num_eager_context_switch;
    usize num_uneager_context_switch;
};

class Timeslice {
  public:
    constexpr static auto TIMESLICE_EXTENSION_BIT = 31_bit;

    constexpr static auto TIMESLICE_CUSTOM_BIT = 30_bit;

    auto evaluate() -> bool;

    auto length() const -> SchedDuration {
        return SchedDuration(m_base);
    }

    auto has_timelice_extension() const -> bool {
        return m_extension & TIMESLICE_EXTENSION_BIT;
    }

    auto is_custom_timeslice() const -> bool {
        return m_extension & TIMESLICE_CUSTOM_BIT;
    }

  private:
    friend class Scheduler;
    friend class Fair;
    friend class RoundRobin;
    friend struct SchedulerTestAccess;

    u32 m_base;
    u32 m_extension;
};

class SchedulerState: public gktl::mixin::Comparable<SchedulerState> {
    using Self = SchedulerState;

  public:
    /// Every member, in declaration order, so a fresh context carries no indeterminate values.
    SchedulerState(BaseProfile profile)
        : m_affinity()
        , m_runqueue_state()
        , m_runqueue_hook()
        , m_rr_hook()
        , m_metric()
        , m_profile(profile)
        , m_schedule(find_schedule(profile.discipline))
        // Zero stands in for "not on a CPU yet", which readers test against INVALID_CPU_NUM, and 0
        // is a valid CPU number. Left alone deliberately (docs/repairs/260910/task-sched.md):
        // initialising them honestly turns on three branches never executed in this tree (the else
        // arm of Scheduler::Pi::common(), the migration check in set_cpu_affinity(), the "never
        // ran" arm of select_target_cpu()), and the first of them faults, so the change belongs
        // with those branches.
        , m_last_cpu()
        , m_curr_cpu()
        , m_wake_cpu()
        , m_exec_runtime()
        , m_prev_exec_runtime()
        , m_fair()
        , m_rr()
        , m_timeslice() {}

    FORCE_INLINE
    auto discipline() const -> Discipline {
        return m_profile.effective.discipline;
    }

    /// The schedule of this thread's discipline, to call through. Held here, not looked up from
    /// discipline() at each call, since the lookup is a function in another translation unit when
    /// the discipline is Fair. It is always the schedule of discipline(): both are set where the
    /// effective profile is, the constructor and recompute_profile(). Empty for a discipline
    /// nothing implements (Deadline), and a call through an empty one traps, which the assertion
    /// here says in words first.
    FORCE_INLINE
    auto schedule() const -> ustl::Ref<Schedule> {
        DEBUG_ASSERT(m_schedule, "No schedule for discipline[{}]",
                     std::to_underlying(discipline()));
        return m_schedule;
    }

    /// The same, for a caller that has an answer for a discipline nothing
    /// implements: the reference is empty then, and is tested before it is
    /// called.
    FORCE_INLINE
    auto schedule_if_any() const -> ustl::Ref<Schedule> {
        return m_schedule;
    }

    /// Works the effective profile out again and takes the schedule of the discipline it comes out
    /// as: the base profile can name another discipline (Thread::override_base_profile()), and the
    /// thread has to be called through the new one from then on. Called with the thread off its run
    /// queue, if it was on one: a queue holds a thread by its weight and is the discipline's.
    FORCE_INLINE
    auto recompute_profile() -> void {
        m_profile.recompute_effective_profile();
        m_schedule = find_schedule(discipline());
    }

    /// The virtual deadline this thread is ordered by in Fair's run queue. Reaches into FairState
    /// because both of its readers are Fair's own (the run-queue comparator and the preemption
    /// test) and have only a SchedulerState. It returns `vdeadline`, which Fair maintains, not
    /// `deadline`. A wait queue does not read it: its key is in a unit every discipline shares
    /// (see WaiterState::QueueKey). `FairState::deadline` has no accessor: it is the field a
    /// future Deadline discipline would want, and belongs in that discipline's state.
    FORCE_INLINE
    auto virtual_deadline() const -> SchedTime {
        return m_fair.vdeadline;
    }

    /// This thread's virtual clock, the one Fair's run queue measures its average, lag and
    /// eligibility on: the real time it has been charged, scaled by its weight
    /// (`to_virtual_time()`), from the queue's average less its `placement_lag()` when it was
    /// last placed (`Fair::adjust_vlag()`). An accessor because `FairRunQueue` is not a friend. Not
    /// comparable with `exec_runtime()`: that starts at zero and is not scaled by the weight.
    [[nodiscard]]
    FORCE_INLINE
    auto vruntime() const -> SchedDuration {
        return m_fair.vruntime;
    }

    /// Execution time charged to this thread so far: real time on a CPU, not any discipline's
    /// virtual time. Not comparable with Fair's `vruntime()`, the same quantity in virtual time:
    /// this one starts at zero and is not scaled by the weight.
    FORCE_INLINE
    auto exec_runtime() const -> SchedDuration {
        return m_exec_runtime;
    }

    /// What is left of the slice that started when this thread was last
    /// picked: the slice's length less the time charged since, never below
    /// zero. For a discipline that starts a slice at every pick by moving
    /// m_prev_exec_runtime, as round-robin does; Fair's slice is a request, kept
    /// across picks in its virtual deadline (Fair::slice_left()).
    [[nodiscard]]
    FORCE_INLINE
    auto remaining_slice() const -> SchedDuration {
        auto const left = m_timeslice.length() - (m_exec_runtime - m_prev_exec_runtime);
        if (left <= SchedDuration{0}) {
            return SchedDuration{0};
        }
        return left;
    }

    FORCE_INLINE
    auto weight() -> Weight {
        return m_profile.effective.weight;
    }

    FORCE_INLINE
    auto metric() -> Metric & {
        return m_metric;
    }

    /// The CPU this thread last ran on, or INVALID_CPU_NUM if it never has.
    /// Written when it leaves a CPU, in Scheduler::put_prev_thread().
    FORCE_INLINE
    auto last_cpu() const -> CpuNum {
        return m_last_cpu;
    }

    /// The CPU whose scheduler owns this thread -- running on it or queued on
    /// it -- or INVALID_CPU_NUM if no scheduler holds it. Written by
    /// Scheduler::enqueue_thread() and Scheduler::set_next_thread(), the two
    /// ways a thread comes to belong to a run queue.
    FORCE_INLINE
    auto curr_cpu() const -> CpuNum {
        return m_curr_cpu.load(std::memory_order_relaxed);
    }

    /// Whether the thread belongs to |cpu|'s run queue and is not on its way off it.
    ///
    /// Behavior: A move writes the thread Migrating under the lock of the run queue it leaves, and
    /// finishes under the lock of the one it goes to.
    ///
    /// Returns:
    ///   - true: it does, and no move takes it away while |cpu|'s run queue lock is held.
    ///   - false: it is elsewhere or between two queues.
    ///
    /// Pre:
    ///   - The caller holds |cpu|'s run queue lock.
    [[nodiscard]]
    FORCE_INLINE
    auto is_settled_on(CpuNum const cpu) const -> bool {
        // The state first. An arrival writes the CPU and then the state, so a
        // thread read as no longer Migrating is read with the CPU it reached.
        return !m_runqueue_state.is_transient_state_migrating() && curr_cpu() == cpu;
    }

    FORCE_INLINE
    auto runqueue_state() -> RunQueueState & {
        return m_runqueue_state;
    }

    FORCE_INLINE
    auto cpu_affinity() -> CpuAffinity & {
        return m_affinity;
    }

    template <typename NodeTraits>
    struct WaitQueueTraits;

  private:
    friend class Scheduler;
    friend class Fair;
    friend class RoundRobin;
    friend class RrRunQueue;
    friend class task::OwnedWaitQueue;
    friend struct SchedulerTestAccess;

    CpuAffinity m_affinity;
    RunQueueState m_runqueue_state;
    ustl::collections::intrusive::SetMemberHook<> m_runqueue_hook;

    /// The round-robin discipline's FIFO membership: a second hook rather than m_runqueue_hook,
    /// which is a set node for Fair's ordered RunQueue, since a list and a set do not share a node
    /// shape. A context is on at most one discipline's queue at a time.
    ustl::collections::intrusive::ListMemberHook<> m_rr_hook;

    Metric m_metric;

    Profile m_profile;

    /// The schedule of m_profile.effective.discipline; see schedule().
    ustl::Ref<Schedule> m_schedule;
    CpuNum m_last_cpu;
    std::atomic<CpuNum> m_curr_cpu;
    CpuNum m_wake_cpu;

    /// The framework's own accounting: how long this thread has run, and where
    /// the current slice started counting from (remaining_slice()). Every
    /// discipline charges time the same way -- `RunQueue::charge_current()` hands
    /// back the interval -- so these belong to the framework rather than to any
    /// one discipline.
    SchedDuration m_exec_runtime;
    SchedDuration m_prev_exec_runtime;

    /// One sub-struct per discipline that has private per-thread state. The queue hooks stay out of
    /// them: an intrusive container needs a pointer-to-member, which cannot reach into a nested
    /// struct.
    FairState m_fair;
    RrState m_rr;

    Timeslice m_timeslice;

  public:
    USTL_DECLARE_HOOK_OPTION(Self, m_runqueue_hook, RunQueueOption);
    USTL_DECLARE_HOOK_OPTION(Self, m_rr_hook, RrQueueOption);

    template <typename = void>
    using RunQueueTraits =
        ustl::collections::intrusive::Mhtraits<Self, decltype(Self::m_runqueue_hook),
                                               &Self::m_runqueue_hook>;
};

template <typename NodeTraits>
struct SchedulerState::WaitQueueTraits {};

} // namespace ours::task

#endif // OURS_TASK_SCHEDULER_STATE_HPP
