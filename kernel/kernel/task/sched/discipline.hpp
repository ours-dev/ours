/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KERNEL_TASK_SCHED_DISCIPLINE_HPP
#define KERNEL_TASK_SCHED_DISCIPLINE_HPP 1

#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/thread.hpp>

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

/// Global stateless policy contract for one scheduling discipline.
///
/// Each `DisciplineKind` maps to a single immutable instance via `Discipline::of()`. Methods run
/// bounded, O(1), lock-free, allocation-free policy updates under outer `Scheduler`'s locks.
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

    /// Updates |target|'s discipline-owned dynamic state for |update|.
    virtual auto update_thread_pi([[maybe_unused]] Thread &target,
                                  [[maybe_unused]] PiUpdate const &update) const -> void {}

  protected:
    explicit constexpr Discipline(bool const charges_before_lending = false)
        : m_charges_before_lending(charges_before_lending) {}

    ~Discipline() = default;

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
