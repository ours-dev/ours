/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_PROFILES_HPP
#define OURS_TASK_SCHEDULER_PROFILES_HPP 1

#include <ours/compiler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_types.hpp>

namespace ours::task {
enum class Discipline {
    Normal,
    Deadline,
    Count,
};

struct BaseProfile {
    /// The priority is what the caller has and the weight is what the
    /// scheduler computes with, so the translation belongs here, at the one
    /// point a profile is made from a priority. It used to be dropped on the
    /// floor -- `weight()` value-initialized to 0 whatever the priority --
    /// and priority_to_weight() sat in common.hpp with no caller. A weight
    /// of 0 is not a low weight, it is no weight: every thread contributed
    /// nothing to the run queue's weight sum, and avg_vruntime() divided by
    /// that sum.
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

    /// Works out what the scheduler runs the thread at from what the thread has
    /// and what it inherits.
    ///
    /// The weights add. A thread that owns a lock others wait for stands in
    /// for them: it must get the CPU time they would have got, as well as its
    /// own, or the lock's owner is outweighed by threads the waiters outweigh
    /// and the waiters wait for as long as that lasts. So `inherited` holds the
    /// total weight of what waits behind the thread, not the largest of it.
    ///
    /// Called with the thread off its run queue, if it was on one, since a
    /// queued thread's place in it depends on its weight.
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