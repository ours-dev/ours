/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_PROFILES_HPP
#define OURS_TASK_SCHEDULER_PROFILES_HPP 1

#include <ours/compiler.hpp>
#include <ours/task/scheduler_common.hpp>

#include <algorithm>
#include <array>
#include <utility>

namespace ours::task {
/// The classes of thread, each scheduled its own way, in ascending order of rank.
enum class DisciplineKind {
    Normal,
    Deadline,
    Count,
};

/// Whether discipline |a| ranks above |b|, which the pick and the preemption check both go by.
constexpr auto outranks(DisciplineKind const a, DisciplineKind const b) -> bool {
    return std::to_underlying(a) > std::to_underlying(b);
}

/// Every discipline, the highest rank first: the order in which a pick asks them.
inline constexpr std::array DISCIPLINES_BY_RANK{DisciplineKind::Deadline, DisciplineKind::Normal};

static_assert(
    [] {
        // Each below the one before, the first below Count, and as many as there are.
        auto above = DisciplineKind::Count;
        for (auto const discipline: DISCIPLINES_BY_RANK) {
            if (!outranks(above, discipline)) {
                return false;
            }
            above = discipline;
        }
        return DISCIPLINES_BY_RANK.size() == std::to_underlying(DisciplineKind::Count);
    }(),
    "a pick asks every discipline, in the order preemption ranks them");

/// Single-CPU effective bandwidth ceiling for one runnable deadline entity (`100%` of one core).
inline constexpr Utilization MAX_DEADLINE_UTILIZATION{1};

// Every byte a thread is made of has a name: a gap is a padding member, sized to be renamed into
// the next field that needs the room.
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wpadded"

/// Constant-bandwidth reservation parameters (`capacity` of execution within each `deadline`
/// period, and their fixed-point ratio `utilization`).
struct DeadlineParams {
    constexpr DeadlineParams() = default;

    /// Builds an active reservation from |capacity_ns| and |deadline_ns|.
    ///
    /// Behavior: clamps tiny positive ratios to `Utilization::epsilon()` so every active
    /// reservation carries positive utilization.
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

    constexpr auto operator==(DeadlineParams const &) const -> bool = default;

    SchedDuration capacity{};
    SchedDuration deadline{};
    Utilization utilization{};
};

/// Live Constant Bandwidth Server (CBS) period window and remaining slice held at PI graph sinks.
struct DeadlineDynamicState {
    constexpr auto operator==(DeadlineDynamicState const &) const -> bool = default;

    SchedTime start_time{};
    SchedTime finish_time{};
    SchedDuration time_slice_ns{};
};

struct BaseProfile {
    /// Translates |priority| into a `DisciplineKind::Normal` base weight.
    constexpr explicit BaseProfile(i32 const priority, bool const is_inheritable = true)
        : weight(priority_to_weight(static_cast<usize>(priority)))
        , deadline()
        , discipline(DisciplineKind::Normal)
        , inheritable(is_inheritable) {}

    /// Builds a `DisciplineKind::Deadline` base profile from |params|.
    ///
    /// Pre:
    ///   - `Utilization{0} < params.utilization`.
    constexpr explicit BaseProfile(DeadlineParams const &params, bool const is_inheritable = true)
        : weight(Weight{0})
        , deadline(params)
        , discipline(DisciplineKind::Deadline)
        , inheritable(is_inheritable) {
        DEBUG_ASSERT(Utilization{0} < params.utilization);
    }

    ~BaseProfile() = default;

    constexpr auto operator==(BaseProfile const &) const -> bool = default;

    Weight weight{};
    DeadlineParams deadline{};
    DisciplineKind discipline{DisciplineKind::Normal};
    bool inheritable = true;
    u8 padding0{};
    u16 padding1{};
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
    DisciplineKind discipline{DisciplineKind::Normal};
    u32 padding0{};
};

/// Aggregated upstream priority-inheritance values accumulated across wait queues.
struct InheritedProfile {
    using Self = InheritedProfile;

    [[nodiscard]]
    constexpr auto snapshot() const -> Self {
        return *this;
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
    /// `DisciplineKind::Deadline` still forwards normal weight downstream, promotes to
    /// `DisciplineKind::Deadline` whenever either `base` or `inherited` carries deadline
    /// utilization, caps effective utilization at `MAX_DEADLINE_UTILIZATION`, and selects the
    /// tightest relative deadline.
    constexpr auto recompute_effective_profile() -> void {
        effective.weight = base.weight + inherited.inherited_weight;

        auto total_util = inherited.uncapped_utilization;
        if (base.discipline == DisciplineKind::Deadline) {
            total_util += base.deadline.utilization;
        }
        effective.uncapped_utilization = total_util;
        if (total_util > Utilization{0}) {
            auto min_dl = inherited.min_deadline;
            if (base.discipline == DisciplineKind::Deadline) {
                min_dl = std::min(min_dl, base.deadline.deadline);
            }
            auto const capped_util = std::min(total_util, MAX_DEADLINE_UTILIZATION);
            effective.discipline = DisciplineKind::Deadline;
            effective.deadline = DeadlineParams{capped_util, min_dl};
        } else {
            effective.discipline = DisciplineKind::Normal;
            effective.deadline = DeadlineParams{};
        }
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
        return profile.effective.discipline == DisciplineKind::Deadline &&
               profile.effective.uncapped_utilization == P1.utilization + P2.utilization &&
               profile.effective.deadline.utilization == MAX_DEADLINE_UTILIZATION &&
               profile.effective.deadline.deadline == P1.deadline &&
               profile.effective.deadline.capacity == P1.deadline;
    }(),
    "deadline profile recomputation caps effective bandwidth while keeping uncapped totals exact");
#pragma clang diagnostic pop

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULER_PROFILES_HPP
