/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_PROFILES_HPP
#define OURS_TASK_SCHEDULER_PROFILES_HPP 1

#include <ours/compiler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_types.hpp>

#include <algorithm>
#include <array>
#include <utility>

#include <ffl/wider.hpp>

namespace ours::task {
/// The classes of thread, each scheduled its own way, in ascending order of rank.
enum class Discipline {
    Normal,
    Deadline,
    Count,
};

/// Whether discipline |a| ranks above |b|, which the pick and the preemption check both go by.
constexpr auto outranks(Discipline const a, Discipline const b) -> bool {
    return std::to_underlying(a) > std::to_underlying(b);
}

/// Every discipline, the highest rank first: the order in which a pick asks them.
inline constexpr std::array DISCIPLINES_BY_RANK{Discipline::Deadline, Discipline::Normal};

static_assert(
    [] {
        // Each below the one before, the first below Count, and as many as there are.
        auto above = Discipline::Count;
        for (auto const discipline: DISCIPLINES_BY_RANK) {
            if (!outranks(above, discipline)) {
                return false;
            }
            above = discipline;
        }
        return DISCIPLINES_BY_RANK.size() == std::to_underlying(Discipline::Count);
    }(),
    "a pick asks every discipline, in the order preemption ranks them");

/// Single-CPU effective bandwidth ceiling for one runnable deadline entity (`100%` of one core).
inline constexpr Utilization MAX_DEADLINE_UTILIZATION{1};

/// Constant-bandwidth reservation parameters (`capacity` of execution within each `deadline`
/// period, and their fixed-point ratio `utilization`).
struct DeadlineParams {
    constexpr DeadlineParams() = default;

    /// Builds an active reservation from |capacity_ns| and |deadline_ns|.
    ///
    /// Behavior: clamps tiny positive ratios to `Utilization::epsilon()` so `is_active()` holds
    /// for every active deadline reservation.
    ///
    /// Pre:
    ///   - `0 < capacity_ns && capacity_ns <= deadline_ns`.
    constexpr DeadlineParams(SchedDuration const capacity_ns, SchedDuration const deadline_ns)
        : capacity(capacity_ns)
        , deadline(deadline_ns)
        , utilization(std::max(Utilization::from_ratio(capacity_ns.raw(), deadline_ns.raw()),
                               Utilization::epsilon())) {
        DEBUG_ASSERT(SchedDuration{0} < capacity && capacity <= deadline);
    }

    /// Builds an active reservation from |util| and |deadline_ns|.
    ///
    /// Behavior: derives `capacity` as `deadline_ns * util`, clamped to at least one nanosecond.
    ///
    /// Pre:
    ///   - `0 < util && util <= MAX_DEADLINE_UTILIZATION`.
    ///   - `0 < deadline_ns`.
    constexpr DeadlineParams(Utilization const util, SchedDuration const deadline_ns)
        : capacity(std::max(deadline_ns * util, SchedDuration{1}))
        , deadline(deadline_ns)
        , utilization(util) {
        DEBUG_ASSERT(Utilization{0} < utilization && utilization <= MAX_DEADLINE_UTILIZATION);
        DEBUG_ASSERT(SchedDuration{0} < deadline);
    }

    /// Whether these parameters carry an active deadline reservation.
    [[nodiscard]]
    constexpr auto is_active() const -> bool {
        return utilization > Utilization{0};
    }

    constexpr auto operator==(DeadlineParams const &) const -> bool = default;

    SchedDuration capacity{};
    SchedDuration deadline{};
    Utilization utilization{};
};

/// Live Constant Bandwidth Server (CBS) period window and remaining slice held at PI graph sinks.
struct DeadlineDynamicState {
    /// Initializes a fresh period starting at |at| with |capacity| and |deadline|.
    constexpr auto reset(SchedTime const at, SchedDuration const capacity,
                         SchedDuration const deadline) -> void {
        start_time = at;
        finish_time = at + deadline;
        time_slice_ns = capacity;
    }

    /// Initializes a fresh period starting at |at| from |params|.
    constexpr auto reset(SchedTime const at, DeadlineParams const &params) -> void {
        reset(at, params.capacity, params.deadline);
    }

    /// Applies the CBS wakeup rule at |at| against |params|.
    ///
    /// Behavior: assigns a fresh period `[at, at + deadline]` when the stored period has expired
    /// or retaining `time_slice_ns` before `finish_time` would exceed `params.utilization`;
    /// otherwise preserves the active period and remaining slice so rapid sleep/wake cycles cannot
    /// amplify bandwidth.
    constexpr auto activate_wakeup(SchedTime const at, DeadlineParams const &params) -> void {
        if (time_slice_ns <= SchedDuration{0} || at >= finish_time ||
            time_slice_ns > (finish_time - at) * params.utilization) {
            reset(at, params);
        }
    }

    /// Rolls an exhausted slice forward across as many periods of |params| as needed to restore a
    /// positive `time_slice_ns` without throttling.
    ///
    /// Returns:
    ///   - true: `time_slice_ns` was zero or negative and the period window advanced.
    ///   - false: `time_slice_ns` remained positive.
    [[nodiscard]]
    constexpr auto advance_exhausted(DeadlineParams const &params) -> bool {
        if (time_slice_ns > SchedDuration{0}) {
            return false;
        }
        auto const periods = (-time_slice_ns).raw() / params.capacity.raw() + 1;
        start_time = finish_time + params.deadline * (periods - 1);
        finish_time = start_time + params.deadline;
        time_slice_ns += params.capacity * periods;
        return true;
    }

    /// Forfeits the remaining budget of the active period at |at| and enters the next period.
    ///
    /// Behavior: refuses to advance further once `start_time` already lies ahead of |at|, bounding
    /// repeated yields to at most one period ahead of the clock.
    ///
    /// Returns:
    ///   - true: the current period was forfeited and advanced by one `params.deadline`.
    ///   - false: `start_time` already lay ahead of |at|.
    [[nodiscard]]
    constexpr auto forfeit_slice(SchedTime const at, DeadlineParams const &params) -> bool {
        if (at < start_time) {
            return false;
        }
        start_time = finish_time;
        finish_time = start_time + params.deadline;
        time_slice_ns = params.capacity;
        return true;
    }

    /// The CBS service lag at |at| under bandwidth |util|, positive when owed CPU time and
    /// negative when ahead of fluid entitlement.
    [[nodiscard]]
    constexpr auto lag_at(SchedTime const at, Utilization const util) const -> SchedDuration {
        return time_slice_ns - (finish_time - at) * util;
    }

    /// The CBS service lag of an off-queue thread at |at| under |util|, capped at zero so idle
    /// sleep never banks positive credit while negative lag from spent budget is preserved.
    [[nodiscard]]
    constexpr auto wakeup_lag_at(SchedTime const at, Utilization const util) const
        -> SchedDuration {
        if (time_slice_ns <= SchedDuration{0} || at >= finish_time) {
            return SchedDuration{0};
        }
        return std::min(lag_at(at, util), SchedDuration{0});
    }

    /// Reconstructs `(start_time, finish_time, time_slice_ns)` at |at| from |util|, |deadline|,
    /// |candidate_finish|, and conserved service |lag|.
    ///
    /// Behavior: clamps |lag| to `[-2 * capacity, capacity]`, advances `finish_time` by whole
    /// periods when the slice for |candidate_finish| is already spent, and pulls `finish_time`
    /// earlier when positive lag exceeds one period's capacity before |candidate_finish|.
    ///
    /// Pre:
    ///   - `0 < util` and `0 < deadline`.
    ///
    /// Post:
    ///   - `finish_time - start_time == deadline`.
    ///   - `0 < time_slice_ns && time_slice_ns <= std::max(deadline * util, SchedDuration{1})`.
    constexpr auto reconstruct(SchedTime const at, Utilization const util,
                               SchedDuration const deadline, SchedTime const candidate_finish,
                               SchedDuration lag) -> void {
        DEBUG_ASSERT(Utilization{0} < util);
        DEBUG_ASSERT(SchedDuration{0} < deadline);

        auto const capacity = std::max(deadline * util, SchedDuration{1});
        lag = std::clamp(lag, -(capacity * i64{2}), capacity);

        auto finish = candidate_finish;
        auto slice = lag + (finish - at) * util;
        if (slice <= SchedDuration{0}) {
            auto const periods = (-slice).raw() / capacity.raw() + 1;
            finish += deadline * periods;
            slice = std::clamp(lag + (finish - at) * util, SchedDuration{1}, capacity);
        } else if (slice > capacity) {
            finish = at + deadline - (lag / util);
            slice = capacity;
        }

        start_time = finish - deadline;
        finish_time = finish;
        time_slice_ns = slice;
    }

    /// Reconstructs `(start_time, finish_time, time_slice_ns)` at |at| from |params|,
    /// |candidate_finish|, and conserved service |lag|.
    constexpr auto reconstruct(SchedTime const at, DeadlineParams const &params,
                               SchedTime const candidate_finish, SchedDuration const lag) -> void {
        reconstruct(at, params.utilization, params.deadline, candidate_finish, lag);
    }

    /// The proportional share of |total_lag| belonging to |share_util| out of |total_util|.
    ///
    /// Behavior: widens through 128-bit integer arithmetic and returns |total_lag| unchanged when
    /// `share_util == total_util`.
    ///
    /// Pre:
    ///   - `0 <= share_util && share_util <= total_util && 0 < total_util`.
    [[nodiscard]]
    static constexpr auto scale_lag(SchedDuration const total_lag, Utilization const share_util,
                                    Utilization const total_util) -> SchedDuration {
        DEBUG_ASSERT(Utilization{0} <= share_util && share_util <= total_util);
        DEBUG_ASSERT(Utilization{0} < total_util);
        if (share_util == total_util) {
            return total_lag;
        }
        auto const num = static_cast<ffl::Wider<i64>>(total_lag.raw()) *
                         static_cast<ffl::Wider<i64>>(share_util.raw());
        return SchedDuration::from_raw(
            static_cast<i64>(num / static_cast<ffl::Wider<i64>>(total_util.raw())));
    }

    constexpr auto operator==(DeadlineDynamicState const &) const -> bool = default;

    SchedTime start_time{};
    SchedTime finish_time{};
    SchedDuration time_slice_ns{};
};

struct BaseProfile {
    /// Translates |priority| into a `Discipline::Normal` base weight.
    constexpr explicit BaseProfile(i32 const priority, bool const is_inheritable = true)
        : weight(priority_to_weight(static_cast<usize>(priority)))
        , deadline()
        , discipline(Discipline::Normal)
        , inheritable(is_inheritable) {}

    /// Builds a `Discipline::Deadline` base profile from |params|.
    ///
    /// Pre:
    ///   - `params.is_active()`.
    constexpr explicit BaseProfile(DeadlineParams const &params, bool const is_inheritable = true)
        : weight(Weight{0})
        , deadline(params)
        , discipline(Discipline::Deadline)
        , inheritable(is_inheritable) {
        DEBUG_ASSERT(params.is_active());
    }

    ~BaseProfile() = default;

    Weight weight{};
    DeadlineParams deadline{};
    Discipline discipline{Discipline::Normal};
    bool inheritable = true;
};

/// The profile used by the active scheduling discipline on a CPU.
struct EffectiveProfile {
    constexpr EffectiveProfile() = default;
    ~EffectiveProfile() = default;

    constexpr explicit EffectiveProfile(BaseProfile const &bp)
        : weight(bp.weight)
        , initial_timeslice_ns()
        , deadline(bp.deadline)
        , uncapped_utilization(bp.deadline.utilization)
        , discipline(bp.discipline) {}

    auto notify_base_profile_overrided() -> void {}

    Weight weight{};
    SchedDuration initial_timeslice_ns{};
    DeadlineParams deadline{};
    Utilization uncapped_utilization{};
    Discipline discipline{Discipline::Normal};
};

/// Aggregated upstream priority-inheritance values accumulated across wait queues.
struct InheritedProfile {
    using Self = InheritedProfile;

    [[nodiscard]]
    constexpr auto snapshot() const -> Self {
        return *this;
    }

    /// Whether any upstream contributor carries a deadline reservation.
    [[nodiscard]]
    constexpr auto has_deadline() const -> bool {
        return uncapped_utilization > Utilization{0};
    }

    /// Whether neither normal weight nor deadline utilization is inherited.
    [[nodiscard]]
    constexpr auto is_empty() const -> bool {
        return inherited_weight == Weight{0} && uncapped_utilization == Utilization{0};
    }

    constexpr auto operator==(InheritedProfile const &) const -> bool = default;

    Weight inherited_weight{};
    Utilization uncapped_utilization{};
    SchedDuration min_deadline{SchedDuration::max()};
};

struct Profile {
    FORCE_INLINE
    constexpr Profile(BaseProfile const &profile)
        : base(profile), effective(profile), inherited() {}

    ~Profile() = default;

    /// Combines `base` and `inherited` into `effective` while the thread is off its run queue.
    ///
    /// Behavior: sums weights unconditionally so an intermediate normal thread promoted to
    /// `Discipline::Deadline` still forwards normal weight downstream, promotes to
    /// `Discipline::Deadline` whenever either `base` or `inherited` carries deadline utilization,
    /// caps effective utilization at `MAX_DEADLINE_UTILIZATION`, and selects the tightest relative
    /// deadline.
    constexpr auto recompute_effective_profile() -> void {
        effective.weight = base.weight + inherited.inherited_weight;

        auto const total_util = total_deadline_utilization();
        effective.uncapped_utilization = total_util;
        if (total_util > Utilization{0}) {
            auto min_dl = inherited.min_deadline;
            if (base.discipline == Discipline::Deadline) {
                min_dl = std::min(min_dl, base.deadline.deadline);
            }
            auto const capped_util = std::min(total_util, MAX_DEADLINE_UTILIZATION);
            effective.discipline = Discipline::Deadline;
            effective.deadline = DeadlineParams{capped_util, min_dl};
        } else {
            effective.discipline = Discipline::Normal;
            effective.deadline = DeadlineParams{};
        }
    }

    /// The uncapped sum of base and inherited deadline utilizations on this thread.
    [[nodiscard]]
    constexpr auto total_deadline_utilization() const -> Utilization {
        auto total = inherited.uncapped_utilization;
        if (base.discipline == Discipline::Deadline) {
            total += base.deadline.utilization;
        }
        return total;
    }

    /// The profile values this thread lends downstream when blocking on an owned wait queue.
    ///
    /// Behavior: includes `base` alongside `inherited` when `base.inheritable` is set, and
    /// forwards `inherited` alone otherwise.
    [[nodiscard]]
    constexpr auto inheritable_profile() const -> InheritedProfile {
        if (!base.inheritable) {
            return inherited;
        }
        auto const total_util = total_deadline_utilization();
        auto min_dl = SchedDuration::max();
        if (total_util > Utilization{0}) {
            min_dl = inherited.min_deadline;
            if (base.discipline == Discipline::Deadline) {
                min_dl = std::min(min_dl, base.deadline.deadline);
            }
        }
        return InheritedProfile{
            .inherited_weight = base.weight + inherited.inherited_weight,
            .uncapped_utilization = total_util,
            .min_deadline = min_dl,
        };
    }

    BaseProfile base;
    EffectiveProfile effective;
    InheritedProfile inherited;
};

/// A thread that inherits nothing runs at its own weight, and one that inherits
/// runs at its own and what it inherits.
static_assert(
    [] {
        constexpr auto OWN = priority_to_weight(LOWEST_PRIORITY + 8);
        constexpr auto WAITER = priority_to_weight(HIGHEST_PRIORITY);

        auto profile = Profile{BaseProfile{static_cast<i32>(LOWEST_PRIORITY + 8)}};
        profile.recompute_effective_profile();
        if (profile.effective.weight != OWN) {
            return false;
        }

        profile.inherited.inherited_weight = WAITER;
        profile.recompute_effective_profile();
        if (profile.effective.weight != OWN + WAITER) {
            return false;
        }

        profile.inherited.inherited_weight = Weight{};
        profile.recompute_effective_profile();
        return profile.effective.weight == OWN;
    }(),
    "the effective weight is the base weight and the inherited weight");

/// Deadline reservations preserve exact capacity across common sub-second periods and cap combined
/// effective utilization at 1.0 while keeping uncapped totals exact.
static_assert(
    [] {
        constexpr DeadlineParams P1{SchedDuration{1'000'000}, SchedDuration{3'000'000}};
        constexpr DeadlineParams P2{SchedDuration{4'000'000}, SchedDuration{5'000'000}};
        if (P1.deadline * P1.utilization != P1.capacity) {
            return false;
        }

        auto profile = Profile{BaseProfile{static_cast<i32>(DEFAULT_PRIORITY)}};
        profile.inherited.uncapped_utilization = P1.utilization + P2.utilization;
        profile.inherited.min_deadline = P1.deadline;
        profile.recompute_effective_profile();
        if (profile.effective.discipline != Discipline::Deadline ||
            profile.effective.deadline.utilization != MAX_DEADLINE_UTILIZATION ||
            profile.effective.deadline.deadline != P1.deadline ||
            profile.effective.deadline.capacity != P1.deadline) {
            return false;
        }

        DeadlineDynamicState state{};
        state.reset(SchedTime{0}, P1);
        state.time_slice_ns -= SchedDuration{1'250'000};
        auto const lag_before = state.lag_at(SchedTime{1'250'000}, P1.utilization);
        if (!state.advance_exhausted(P1)) {
            return false;
        }
        return state.lag_at(SchedTime{1'250'000}, P1.utilization) == lag_before;
    }(),
    "deadline profile recomputation and CBS rollover preserve invariants");

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULER_PROFILES_HPP
