/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_PROFILES_HPP
#define OURS_TASK_SCHEDULER_PROFILES_HPP 1

#include <ours/compiler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_types.hpp>

#include <array>
#include <utility>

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

struct BaseProfile {
    /// The priority is what the caller has and the weight is what the scheduler computes with, so
    /// the translation is made here, at the one point a profile is made from a priority. A weight
    /// of 0 is no weight: every thread would contribute nothing to the run queue's weight sum.
    constexpr explicit BaseProfile(i32 priority, bool inheritible = true)
        : weight(priority_to_weight(static_cast<usize>(priority))), discipline() {}

    ~BaseProfile() = default;

    Weight weight;
    Discipline discipline{Discipline::Normal};
};

/// The profile which be really used by scheduler in scheduling work.
struct EffectiveProfile {
    EffectiveProfile() = default;
    ~EffectiveProfile() = default;

    constexpr explicit EffectiveProfile(BaseProfile const &bp)
        : weight(bp.weight), discipline(bp.discipline) {}

    auto notify_base_profile_overrided() -> void {}

    Weight weight;
    SchedDuration initial_timeslice_ns;
    Discipline discipline{Discipline::Normal};
};

/// The profile which tracks all of inherited values from upstream.
struct InheritedProfile {
    using Self = InheritedProfile;

    auto snapshot() -> Self {
        return Self(*this);
    }

    Weight inherited_weight;
};

struct Profile {
    FORCE_INLINE
    constexpr Profile(BaseProfile const &profile)
        : base(profile), effective(profile), inherited() {}

    ~Profile() = default;

    /// Works out what the scheduler runs the thread at from what the thread has and what it
    /// inherits. The weights add: a thread that owns a lock others wait for stands in for them and
    /// must get the CPU time they would have got, as well as its own, so `inherited` holds the
    /// total weight of what waits behind the thread, not the largest. Called with the thread off
    /// its run queue, if it was on one, since a queued thread's place depends on its weight.
    constexpr auto recompute_effective_profile() -> void {
        effective.weight = base.weight + inherited.inherited_weight;
        effective.discipline = base.discipline;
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

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULER_PROFILES_HPP