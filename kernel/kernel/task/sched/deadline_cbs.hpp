/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KERNEL_TASK_SCHED_DEADLINE_CBS_HPP
#define KERNEL_TASK_SCHED_DEADLINE_CBS_HPP 1

#include <ours/task/scheduler_profiles.hpp>

#include <algorithm>

#include <ffl/wider.hpp>

namespace ours::task::sched {

/// Live CBS service lag and active absolute deadline evaluated at one monotonic instant.
struct SinkSnapshot {
    SchedDuration lag{};
    SchedTime finish{SchedTime::max()};
};

/// CBS service lag at |at| under bandwidth |util|, positive when owed CPU time and negative when
/// ahead of fluid entitlement.
[[nodiscard]]
constexpr auto cbs_lag_at(DeadlineDynamicState const &dl, SchedTime const at,
                          Utilization const util) -> SchedDuration {
    return dl.time_slice_ns - (dl.finish_time - at) * util;
}

/// Proportional share of |total_lag| belonging to |share_util| out of |total_util|, widened
/// through 128-bit integer arithmetic.
[[nodiscard]]
constexpr auto scale_lag(SchedDuration const total_lag, Utilization const share_util,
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

/// Reconstructs `(start_time, finish_time, time_slice_ns)` at |at| from |util|, |deadline|,
/// |candidate_finish|, and conserved service |lag|.
constexpr auto reconstruct_cbs(DeadlineDynamicState &dl, SchedTime const at, Utilization const util,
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

    dl.start_time = finish - deadline;
    dl.finish_time = finish;
    dl.time_slice_ns = slice;
}

/// Evaluates the live CBS lag and active deadline of a `Thread` sink at |at|.
[[nodiscard]]
constexpr auto read_thread_cbs(DeadlineDynamicState const &dl, EffectiveProfile const &ep,
                               SchedTime const at, bool const was_active) -> SinkSnapshot {
    if (ep.discipline != DisciplineKind::Deadline) {
        return {};
    }
    auto const util = ep.deadline.utilization;
    if (was_active) {
        auto const finish =
            dl.finish_time > SchedTime{0} ? dl.finish_time : at + ep.deadline.deadline;
        return SinkSnapshot{.lag = cbs_lag_at(dl, at, util), .finish = finish};
    }
    if (dl.time_slice_ns <= SchedDuration{0} || at >= dl.finish_time ||
        dl.time_slice_ns > (dl.finish_time - at) * util) {
        return SinkSnapshot{.lag = SchedDuration{0}, .finish = at + ep.deadline.deadline};
    }
    return SinkSnapshot{.lag = cbs_lag_at(dl, at, util), .finish = dl.finish_time};
}

/// Commits reconstructed CBS parameters into |dl|, or clears |dl| on demotion to `Normal`.
constexpr auto write_sink_cbs(DeadlineDynamicState &dl, EffectiveProfile const &new_ep,
                              SchedTime const at, SchedTime const candidate_finish,
                              SchedDuration const lag) -> void {
    if (new_ep.discipline != DisciplineKind::Deadline) {
        dl = DeadlineDynamicState{};
        return;
    }
    auto const finish =
        candidate_finish != SchedTime::max() ? candidate_finish : at + new_ep.deadline.deadline;
    reconstruct_cbs(dl, at, new_ep.deadline.utilization, new_ep.deadline.deadline, finish, lag);
}

/// Keeps an intermediate blocked thread's `finish_time` current for wait-queue EDF ordering.
constexpr auto clamp_intermediate_finish(DeadlineDynamicState &dl, EffectiveProfile const &new_ep,
                                         SchedTime const at, SchedTime const hint_finish) -> void {
    if (new_ep.discipline != DisciplineKind::Deadline) {
        dl = DeadlineDynamicState{};
        return;
    }
    auto finish = at + new_ep.deadline.deadline;
    if (dl.finish_time > SchedTime{0}) {
        finish = std::min(finish, dl.finish_time);
    }
    if (hint_finish != SchedTime::max()) {
        finish = std::min(finish, hint_finish);
    }
    dl.finish_time = finish;
    dl.start_time = finish - new_ep.deadline.deadline;
}

/// Updates |dl| after a thread's own base profile changed from |old_ep| to |new_ep| at |at|.
constexpr auto cbs_base_changed(DeadlineDynamicState &dl, EffectiveProfile const &old_ep,
                                EffectiveProfile const &new_ep, SchedTime const at,
                                bool const was_active, bool const is_sink) -> void {
    if (!is_sink) {
        if (new_ep.discipline != DisciplineKind::Deadline) {
            dl = DeadlineDynamicState{};
        } else if (old_ep.discipline == DisciplineKind::Deadline && dl.finish_time > SchedTime{0}) {
            dl.finish_time = dl.start_time + new_ep.deadline.deadline;
        } else {
            dl.start_time = at;
            dl.finish_time = at + new_ep.deadline.deadline;
        }
        return;
    }

    if (new_ep.discipline != DisciplineKind::Deadline) {
        dl = DeadlineDynamicState{};
        return;
    }
    if (old_ep.discipline != DisciplineKind::Deadline) {
        dl.start_time = at;
        dl.finish_time = at + new_ep.deadline.deadline;
        dl.time_slice_ns = new_ep.deadline.capacity;
        return;
    }

    auto const prev = read_thread_cbs(dl, old_ep, at, was_active);
    auto const candidate_finish = (was_active || dl.finish_time > at)
                                      ? dl.start_time + new_ep.deadline.deadline
                                      : at + new_ep.deadline.deadline;
    write_sink_cbs(dl, new_ep, at, candidate_finish, prev.lag);
}

/// Updates |dl| after an upstream thread's base profile changed along a PI chain.
constexpr auto cbs_upstream_changed(DeadlineDynamicState &dl, EffectiveProfile const &old_ep,
                                    EffectiveProfile const &new_ep, SchedTime const at,
                                    bool const was_active, bool const is_sink,
                                    SchedTime const up_finish) -> void {
    if (!is_sink) {
        clamp_intermediate_finish(dl, new_ep, at, up_finish);
        return;
    }
    if (new_ep.discipline != DisciplineKind::Deadline) {
        dl = DeadlineDynamicState{};
        return;
    }
    if (old_ep.discipline != DisciplineKind::Deadline) {
        auto const candidate = std::min(at + new_ep.deadline.deadline, up_finish);
        write_sink_cbs(dl, new_ep, at, candidate, SchedDuration{0});
        return;
    }
    auto const prev = read_thread_cbs(dl, old_ep, at, was_active);
    auto next_lag = prev.lag;
    if (new_ep.uncapped_utilization < old_ep.uncapped_utilization &&
        old_ep.uncapped_utilization > Utilization{0}) {
        next_lag = scale_lag(prev.lag, new_ep.uncapped_utilization, old_ep.uncapped_utilization);
    }
    auto const candidate = std::min(dl.start_time + new_ep.deadline.deadline, up_finish);
    write_sink_cbs(dl, new_ep, at, candidate, next_lag);
}

/// Merges |up_snap| into |dl| when inherited load joins a thread's PI chain.
constexpr auto cbs_edge_joined(DeadlineDynamicState &dl, EffectiveProfile const &old_ep,
                               EffectiveProfile const &new_ep, SchedTime const at,
                               bool const was_active, bool const is_sink,
                               SinkSnapshot const &up_snap) -> void {
    if (!is_sink) {
        clamp_intermediate_finish(dl, new_ep, at, up_snap.finish);
        return;
    }
    auto const dst_snap = read_thread_cbs(dl, old_ep, at, was_active);
    write_sink_cbs(dl, new_ep, at, std::min(dst_snap.finish, up_snap.finish),
                   dst_snap.lag + up_snap.lag);
}

/// Splits conserved CBS lag out of |dl| when inherited load leaves a thread's PI chain, returning
/// the departed share to |up_dl| when |up_dl| and |up_ep| are provided.
constexpr auto cbs_edge_split(DeadlineDynamicState &dl, EffectiveProfile const &old_ep,
                              EffectiveProfile const &new_ep, SchedTime const at,
                              bool const was_active, bool const is_sink,
                              DeadlineDynamicState *const up_dl,
                              EffectiveProfile const *const up_ep) -> void {
    if (!is_sink) {
        if (new_ep.discipline != DisciplineKind::Deadline) {
            dl = DeadlineDynamicState{};
        }
        return;
    }

    auto const prev = read_thread_cbs(dl, old_ep, at, was_active);
    auto const lost_util = old_ep.uncapped_utilization - new_ep.uncapped_utilization;
    if (old_ep.discipline == DisciplineKind::Deadline && lost_util > Utilization{0} &&
        old_ep.uncapped_utilization > Utilization{0}) {
        auto const share_util = std::min(lost_util, old_ep.uncapped_utilization);
        auto const up_lag = scale_lag(prev.lag, share_util, old_ep.uncapped_utilization);
        auto const rem_lag = prev.lag - up_lag;

        if (up_dl != nullptr && up_ep != nullptr && up_ep->discipline == DisciplineKind::Deadline) {
            auto const stored = up_dl->finish_time;
            auto const up_candidate =
                stored > SchedTime{0} ? stored : at + up_ep->deadline.deadline;
            write_sink_cbs(*up_dl, *up_ep, at, up_candidate, up_lag);
        }

        write_sink_cbs(dl, new_ep, at, prev.finish, rem_lag);
        return;
    }

    if (new_ep.discipline != DisciplineKind::Deadline) {
        dl = DeadlineDynamicState{};
    }
}

} // namespace ours::task::sched

#endif // #ifndef KERNEL_TASK_SCHED_DEADLINE_CBS_HPP
