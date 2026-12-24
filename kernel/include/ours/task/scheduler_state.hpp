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
#include <ustl/util/enum_bits.hpp>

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

/// Where a thread is among the run queues: a CPU and what the thread is there, read and written as
/// one value.
///
/// Every write that names a CPU, and every write that moves a thread away from it, is made under
/// that CPU's run queue lock. So with the lock of CPU X held, "it is at X and not Migrating" stays
/// true, and anything read without the lock is a hint to be checked again under it.
class Placement {
  public:
    enum class State : u8 {
        /// In no queue and on no CPU: not started, parked, asleep, suspended or dead.
        OffQueue,
        /// Waits in the queue of its CPU.
        Queued,
        /// Is what its CPU runs.
        Running,
        /// Runnable and between two queues. Never merely off a queue, which is OffQueue.
        Migrating,
    };

    struct Value {
        /// The CPU it is at, or was at last. 0 for one never placed.
        CpuNum cpu;
        State state;
    };

    [[nodiscard]]
    FORCE_INLINE
    auto load() const -> Value {
        // Relaxed: what a reader may rely on comes from the run queue lock, not from this load.
        return m_value.load(std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto mark_queued(CpuNum const cpu) -> void {
        store({cpu, State::Queued});
    }

    FORCE_INLINE
    auto mark_running(CpuNum const cpu) -> void {
        store({cpu, State::Running});
    }

    /// Keeps the CPU: it names the one the thread is leaving until the thread is queued again.
    FORCE_INLINE
    auto mark_migrating() -> void {
        store({load().cpu, State::Migrating});
    }

    /// Keeps the CPU, which is where the thread was last.
    FORCE_INLINE
    auto mark_off_queue() -> void {
        store({load().cpu, State::OffQueue});
    }

  private:
    FORCE_INLINE
    auto store(Value const value) -> void {
        m_value.store(value, std::memory_order_relaxed);
    }

    std::atomic<Value> m_value{Value{}};
    static_assert(std::atomic<Value>::is_always_lock_free);
};

/// A thread's membership in its scheduling discipline, protected by the run queue lock.
class RunQueueState {
  public:
    /// Whether the thread competes for the CPU, including while it runs.
    ///
    /// Behavior: a profile change can remove and restore membership without changing Placement.
    [[nodiscard]]
    constexpr auto is_active() const -> bool {
        return !!(m_flags & Flags::Active);
    }

    constexpr auto on_enqueue() -> void {
        m_flags |= Flags::Active;
    }

    constexpr auto on_dequeue() -> void {
        m_flags &= ~Flags::Active;
    }

  private:
    enum class Flags : u8 {
        Active = 0_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    Flags m_flags{};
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
        , m_metrics()
        , m_profile(profile)
        , m_schedule(find_schedule(profile.discipline))
        // Zero stands in for "not on a CPU yet" here and in m_placement, which readers test against
        // INVALID_CPU_NUM, and 0 is a valid CPU number. Left alone deliberately
        // (docs/repairs/260910/task-sched.md):
        // initialising them honestly turns on three branches never executed in this tree (the else
        // arm of Scheduler::Pi::common(), the migration check in set_cpu_affinity(), the "never
        // ran" arm of select_target_cpu()), and the first of them faults, so the change belongs
        // with those branches.
        , m_last_cpu()
        , m_placement()
        , m_wake_cpu()
        , m_on_cpu()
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

    /// The length of the running slice less the time charged since it started, never below zero.
    ///
    /// Behavior: for a discipline that starts a slice by moving m_prev_exec_runtime, as
    /// round-robin does; Fair's slice is a request, kept across picks in its virtual deadline
    /// (Fair::slice_left()).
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

    /// The CPU this thread last ran on, or INVALID_CPU_NUM if it never has.
    /// Written when it leaves a CPU, in Scheduler::put_prev_thread().
    FORCE_INLINE
    auto last_cpu() const -> CpuNum {
        return m_last_cpu;
    }

    /// Whether a CPU is on the thread's stack: from the pick that chooses it until the switch away
    /// from it is over, on the far side.
    ///
    /// Behavior: it says the thread may not be run, moved or freed yet, whatever its placement
    /// says. A thread it is set on is in no queue but that CPU's, and the CPU takes no lock between
    /// letting go of its run queue lock and clearing it, so anyone may wait for it with any lock
    /// held. Set under that CPU's run queue lock; the clear is a release and this an acquire, so
    /// what the CPU wrote while it was on the stack is seen.
    [[nodiscard]]
    FORCE_INLINE
    auto on_cpu() const -> bool {
        return m_on_cpu.load(std::memory_order_acquire);
    }

    /// The CPU of placement(): the one it is queued or running on, or was last.
    [[nodiscard]]
    FORCE_INLINE
    auto curr_cpu() const -> CpuNum {
        return m_placement.load().cpu;
    }

    [[nodiscard]]
    FORCE_INLINE
    auto placement() const -> Placement::Value {
        return m_placement.load();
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

    struct Metrics {
        usize blocking = 0;
        usize nonblocking = 0;
    };

    /// Counts a switch away from this thread under its run queue lock.
    ///
    /// Behavior: a yield that switches threads counts as nonblocking because the caller
    /// stays runnable. Picking the same thread again counts neither way.
    auto record_context_switch(bool const is_blocking) -> void {
        if (is_blocking) {
            ++m_metrics.blocking;
        } else {
            ++m_metrics.nonblocking;
        }
    }

    CpuAffinity m_affinity;
    RunQueueState m_runqueue_state;
    ustl::collections::intrusive::SetMemberHook<> m_runqueue_hook;

    /// The round-robin discipline's FIFO membership: a second hook rather than m_runqueue_hook,
    /// which is a set node for Fair's ordered RunQueue, since a list and a set do not share a node
    /// shape. A context is on at most one discipline's queue at a time.
    ustl::collections::intrusive::ListMemberHook<> m_rr_hook;

    Metrics m_metrics;

    Profile m_profile;

    /// The schedule of m_profile.effective.discipline; see schedule().
    ustl::Ref<Schedule> m_schedule;
    CpuNum m_last_cpu;
    Placement m_placement;
    CpuNum m_wake_cpu;
    /// Set by the CPU that picks the thread and cleared by it once it has switched away; see
    /// on_cpu().
    std::atomic<bool> m_on_cpu;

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
