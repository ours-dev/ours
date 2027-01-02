/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KERNEL_TASK_SCHED_DISCIPLINE_HPP
#define KERNEL_TASK_SCHED_DISCIPLINE_HPP 1

#include <ours/cpu_mask.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/thread.hpp>

#include <span>

#include <ustl/function/function_ref.hpp>
#include <ustl/option.hpp>

namespace ours::task::sched {

/// Event payload passed to `Discipline::update_thread_pi()` under the target CPU's run queue lock.
struct PiUpdate {
    enum class Kind : u8 {
        BaseChanged,
        UpstreamChanged,
        Joined,
        Split,
    };

    Kind kind = Kind::BaseChanged;
    SchedTime at{};
    EffectiveProfile old_ep{};
    bool was_active = false;
    Thread const *upstream = nullptr;
    Thread *split_upstream = nullptr;
    SchedTime hint_finish{SchedTime::max()};
};

/// Context passed to `Discipline::should_preempt_thread()` for same-discipline preemption checks.
struct PreemptReason {
    enum class Kind : u8 {
        Unpark,
        ProfileChanged,
        SwitchedTo,
    };

    Kind kind = Kind::Unpark;
    EffectiveProfile const *old_ep = nullptr;
};

/// Callback bridge through which an unlocked `Discipline::balance()` asks outer `Scheduler` to
/// lock a source CPU, select movable waiting threads of this discipline, and migrate the batch.
class Puller {
  public:
    using IsMovableFn = ustl::function::FunctionRef<bool(Thread const &)>;
    using SelectFn = ustl::function::FunctionRef<usize(Scheduler &victim_rq, IsMovableFn is_movable,
                                                       std::span<Thread *> out_batch)>;

    /// The CPU pulling waiting threads toward itself.
    [[nodiscard]]
    FORCE_INLINE
    auto thief_cpu() const -> CpuNum {
        return m_thief;
    }

    /// The candidate CPUs permitted as pull sources during this balance pass.
    [[nodiscard]]
    FORCE_INLINE
    auto allowed_victims() const -> CpuMask const & {
        return m_allowed_victims;
    }

    /// Records that the discipline passed its policy and rate-limit gates and began scanning
    /// topology domains.
    auto note_look() -> void;

    /// Locks |victim|, invokes |select| on its scheduler, and migrates the chosen threads.
    ///
    /// Returns:
    ///   - None: |victim| was inactive or |select| chose zero threads.
    ///   - Some: the number of threads attached to `thief_cpu()`, or 0 if routed elsewhere.
    [[nodiscard]]
    auto pull_from(CpuNum victim, SelectFn select) -> ustl::Option<usize>;

  private:
    friend class task::Scheduler;

    Puller(CpuNum const thief, CpuMask const &allowed_victims, bool &looked,
           TimePoint<> &look_start)
        : m_thief(thief)
        , m_allowed_victims(allowed_victims)
        , m_looked(looked)
        , m_look_start(look_start) {}

    CpuNum m_thief;
    CpuMask m_allowed_victims;
    bool &m_looked;
    TimePoint<> &m_look_start;
};

/// Global stateless policy contract for one scheduling discipline (Linux `sched_class` analogue).
///
/// Each `DisciplineKind` maps to one immutable instance via `Discipline::of()`. Queue mutations
/// run under outer `Scheduler`'s `m_rqlock` (O(1) or strictly bounded, lock-free, allocation-free,
/// no IPIs); unlocked placement and balance methods read only atomics and immutable topology.
class Discipline {
  public:
    /// Returns the global policy instance for |kind|.
    [[nodiscard]]
    static auto of(DisciplineKind kind) -> Discipline const &;

    /// Whether a running thread of this discipline must be charged on its local CPU before lending
    /// its remaining budget to a remote PI sink.
    [[nodiscard]]
    constexpr auto charges_before_lending() const noexcept -> bool {
        return m_charges_before_lending;
    }

    /// Inserts |thread| into |rq|'s active set for this discipline with |options|.
    virtual auto enqueue_thread(Scheduler &rq, Thread &thread, EnqueueOptions options) const
        -> void = 0;

    /// Removes |thread| from |rq|'s active set according to |options|.
    ///
    /// Returns:
    ///   - true: |thread| left the discipline's active set.
    ///   - false: an ineligible sleeper remained active under delayed dequeue.
    [[nodiscard]]
    virtual auto dequeue_thread(Scheduler &rq, Thread &thread, DequeueOptions options) const
        -> bool = 0;

    /// Selects the next thread of this discipline to run on |rq|, considering |curr|.
    ///
    /// Returns:
    ///   - Non-null: the chosen thread, which may be |curr|.
    ///   - Null: no thread of this discipline is eligible to run.
    [[nodiscard]]
    virtual auto pick_thread(Scheduler &rq, Thread &curr) const -> Thread * = 0;

    /// Returns |prev| from the running slot to this discipline's waiting structure if still active.
    virtual auto put_prev_thread(Scheduler &rq, Thread &prev) const -> void = 0;

    /// Installs |next| as this discipline's running thread on |rq|.
    virtual auto set_next_thread(Scheduler &rq, Thread &next) const -> void = 0;

    /// Charges |elapsed| of execution time to |curr|.
    ///
    /// Returns:
    ///   - true: |curr| exhausted its slice or budget and requires a reschedule.
    ///   - false: |curr| remains within its current allocation.
    [[nodiscard]]
    virtual auto update_thread(Scheduler &rq, Thread &curr, SchedDuration elapsed) const
        -> bool = 0;

    /// Earliest queue-clock instant after |at| when this discipline requires timer re-evaluation
    /// on |rq|.
    [[nodiscard]]
    virtual auto next_event(Scheduler &rq, SchedTime at) const -> ustl::Option<SchedTime> {
        return ustl::none();
    }

    /// Forfeits |curr|'s turn when |target| is null, or nominates |target| (a ready same-discipline
    /// thread queued on |rq|) for directed yield.
    ///
    /// Returns:
    ///   - true: yield or nomination was recorded.
    ///   - false: directed yield is unsupported by this discipline.
    virtual auto yield_thread(Scheduler &rq, Thread &curr, Thread *target = nullptr) const
        -> bool = 0;

    /// Whether |target| preempts |curr| within this discipline for |reason|.
    [[nodiscard]]
    virtual auto should_preempt_thread(Scheduler &rq, Thread &curr, Thread &target,
                                       PreemptReason const &reason) const -> bool = 0;

    /// Cleans up discipline-private state on |rq| after |target| transitions out of this
    /// discipline.
    virtual auto switched_from(Scheduler &rq, Thread &target) const -> void {}

    /// Chooses a destination CPU for |thread| unlocked from |prev_cpu| under |options|.
    ///
    /// Pre:
    ///   - |thread|'s hard affinity intersects at least one online CPU.
    [[nodiscard]]
    virtual auto select_thread_cpu(Thread &thread, CpuNum prev_cpu, UnparkOptions options) const
        -> CpuNum = 0;

    /// Returns any idle peer CPUs not already in |exclude| to kick for |waiter| queued on |rq|.
    [[nodiscard]]
    virtual auto find_idle_peer(Scheduler &rq, Thread const &waiter, CpuMask const &exclude) const
        -> CpuMask {
        return {};
    }

    /// Pulls or redistributes runnable work for this discipline onto |rq| unlocked through
    /// |puller|.
    [[nodiscard]]
    virtual auto balance(Scheduler &rq, BalanceMode mode, Puller &puller) const -> usize {
        return 0;
    }

    /// Visits movable waiting threads in this discipline on |rq| until |visit| returns false.
    virtual auto for_each_waiting(Scheduler &rq,
                                  ustl::function::FunctionRef<bool(Thread &)> visit) const
        -> void = 0;

    /// Updates |target|'s discipline-owned dynamic state for PI |update|.
    virtual auto update_thread_pi([[maybe_unused]] Thread &target,
                                  [[maybe_unused]] PiUpdate const &update) const -> void {}

  protected:
    explicit constexpr Discipline(bool const charges_before_lending = false)
        : m_charges_before_lending(charges_before_lending) {}

    ~Discipline() = default;

    [[nodiscard]]
    FORCE_INLINE
    static auto fair_rq(Scheduler &rq) -> FairRunQueue & {
        return rq.m_fair;
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto fair_rq(Scheduler const &rq) -> FairRunQueue const & {
        return rq.m_fair;
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto deadline_rq(Scheduler &rq) -> DeadlineRunQueue & {
        return rq.m_deadline;
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto deadline_rq(Scheduler const &rq) -> DeadlineRunQueue const & {
        return rq.m_deadline;
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto rq_cpu(Scheduler const &rq) -> CpuNum {
        return rq.m_which_cpu;
    }

    TA_REQUIRES(rq.get_lock())
    [[nodiscard]]
    FORCE_INLINE
    static auto rq_clock(Scheduler &rq) -> SchedTime {
        return rq.m_clock;
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto state_of(Thread &thread) -> SchedulerState & {
        return thread.scheduler_state();
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto state_of(Thread const &thread) -> SchedulerState const & {
        return thread.scheduler_state();
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto deadline_of(SchedulerState &state) -> DeadlineDynamicState & {
        return state.m_deadline;
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto deadline_of(SchedulerState const &state) -> DeadlineDynamicState const & {
        return state.m_deadline;
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto effective_of(SchedulerState const &state) -> EffectiveProfile const & {
        return state.m_profile.effective;
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto is_active(SchedulerState const &state) -> bool {
        return state.m_runqueue_state.is_active();
    }

  private:
    bool m_charges_before_lending;
};

/// Returns the global `DisciplineKind::Normal` policy singleton.
[[nodiscard]]
auto fair_discipline() -> Discipline const &;

/// Returns the global `DisciplineKind::Deadline` policy singleton.
[[nodiscard]]
auto deadline_discipline() -> Discipline const &;

/// Invokes |fn| once for each distinct `Discipline` in `{old_kind, new_kind}`.
template <typename Fn>
auto for_each_affected(DisciplineKind const old_kind, DisciplineKind const new_kind, Fn &&fn)
    -> void {
    fn(Discipline::of(old_kind));
    if (new_kind != old_kind) {
        fn(Discipline::of(new_kind));
    }
}

} // namespace ours::task::sched

#endif // #ifndef KERNEL_TASK_SCHED_DISCIPLINE_HPP
