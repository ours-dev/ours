/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <type_traits>

#include <ffl/wider.hpp>
#include <gktl/counter.hpp>
#include <kernel/kernel/task/scheduler_impl.hpp>

namespace ours::task {
namespace {
    /// Count of reschedules triggered by effective-profile updates on each CPU.
    GKTL_COUNTER(SCHEDULE_PROFILE_RESCHEDULES, "schedule.profile_reschedules");

    struct SinkSnapshot {
        SchedDuration lag{};
        SchedTime finish{SchedTime::max()};
    };

    /// CBS service lag at |at| under bandwidth |util|, positive when owed CPU time and negative
    /// when ahead of fluid entitlement.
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
    constexpr auto reconstruct_cbs(DeadlineDynamicState &dl, SchedTime const at,
                                   Utilization const util, SchedDuration const deadline,
                                   SchedTime const candidate_finish, SchedDuration lag) -> void {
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

    /// Evaluates the live CBS lag and active deadline of an unowned `OwnedWaitQueue` sink at |at|.
    [[nodiscard]]
    constexpr auto read_owq_cbs(DeadlineDynamicState const &dl, EffectiveProfile const &ep,
                                SchedTime const at) -> SinkSnapshot {
        if (ep.discipline != DisciplineKind::Deadline ||
            ep.uncapped_utilization <= Utilization{0}) {
            return {};
        }
        if (dl.finish_time <= SchedTime{0} && dl.time_slice_ns <= SchedDuration{0}) {
            return SinkSnapshot{.lag = SchedDuration{0}, .finish = at + ep.deadline.deadline};
        }
        return SinkSnapshot{
            .lag = cbs_lag_at(dl, at, ep.uncapped_utilization),
            .finish = dl.finish_time,
        };
    }

    /// Commits reconstructed CBS parameters into |dl|, or clears |dl| on demotion to `Normal`.
    constexpr auto write_sink_cbs(DeadlineDynamicState &dl, EffectiveProfile const &new_ep,
                                  Utilization const sink_util, SchedTime const at,
                                  SchedTime const candidate_finish, SchedDuration const lag)
        -> void {
        if (new_ep.discipline != DisciplineKind::Deadline) {
            dl = DeadlineDynamicState{};
            return;
        }
        auto const finish =
            candidate_finish != SchedTime::max() ? candidate_finish : at + new_ep.deadline.deadline;
        reconstruct_cbs(dl, at, sink_util, new_ep.deadline.deadline, finish, lag);
    }

    /// Derives an OwnedWaitQueue's scheduling profile view directly from its inherited profile.
    [[nodiscard]]
    constexpr auto effective_of(InheritedProfile const &ipv) -> EffectiveProfile {
        EffectiveProfile ep{};
        ep.weight = ipv.inherited_weight;
        ep.uncapped_utilization = ipv.uncapped_utilization;
        if (ipv.uncapped_utilization > Utilization{0}) {
            auto const capped = std::min(ipv.uncapped_utilization, MAX_DEADLINE_UTILIZATION);
            ep.discipline = DisciplineKind::Deadline;
            ep.deadline = DeadlineParams{capped, ipv.min_deadline};
        }
        return ep;
    }

    /// Keeps an intermediate blocked thread's `finish_time` current for wait-queue EDF ordering.
    constexpr auto clamp_intermediate_finish(DeadlineDynamicState &dl,
                                             EffectiveProfile const &new_ep, SchedTime const at,
                                             SchedTime const hint_finish) -> void {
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
} // namespace

class Scheduler::Pi {
  public:
    /// Recomputes |thread|'s effective profile under its PI lock and re-places active run-queue
    /// membership across a `Save` / `Restore` pair, dispatching either `profile_changed` within
    /// one discipline or `switched_from` + `switched_to` across disciplines.
    template <typename Upstream, typename UpdateDynamicParams>
    static auto common(Upstream &upstream, Thread &thread,
                       UpdateDynamicParams update_dynamic_params) -> void;

    /// Propagates dynamic parameters across an `OwnedWaitQueue` node in the PI graph.
    template <typename Upstream, typename UpdateDynamicParams>
    static auto common(Upstream &upstream, OwnedWaitQueue &owq, InheritedProfile const &old_ipv,
                       UpdateDynamicParams update_dynamic_params) -> void;

    /// Splits conserved CBS lag between |up| and |target_dl| when a PI edge is removed.
    template <typename Upstream>
    static auto split_sink_cbs(Upstream &up, DeadlineDynamicState &target_dl,
                               EffectiveProfile const &old_ep, EffectiveProfile const &new_ep,
                               SchedTime at, SinkSnapshot const &prev, Utilization rem_sink_util)
        -> void;
};

template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, Thread &thread,
                           UpdateDynamicParams update_dynamic_params) -> void {
    auto &context = thread.scheduler_state();

    auto resched_cpu = INVALID_CPU_NUM;
    Impl::with_thread_rq(thread, [&](Scheduler &scheduler) {
        scheduler.get_lock().assert_held();

        auto const at = scheduler.m_clock;
        auto const was_active = context.m_runqueue_state.is_active();
        auto const old_ep = context.m_profile.effective;
        auto const recompute = [&] {
            context.recompute_profile();
            update_dynamic_params(upstream, thread, old_ep, context.m_profile.effective, at,
                                  was_active);
        };

        if (!was_active) {
            recompute();
            return;
        }

        Impl::assert_thread_in_scheduler(scheduler, &thread);

        // with_thread_rq() already charged the running thread at old_ep before any profile mutation.
        [[maybe_unused]]
        auto const dequeued = scheduler.dequeue_thread(&thread, DequeueOptions::Save);
        DEBUG_ASSERT(dequeued);

        recompute();

        if (old_ep.discipline != context.m_profile.effective.discipline) {
            Impl::schedule_of(scheduler, old_ep.discipline).switched_from(thread);
        }

        scheduler.enqueue_thread(&thread, EnqueueOptions::Restore);

        // A blocking thread relinquishes the CPU on its own without requesting preemption.
        if (thread.is_state_runnable() && scheduler.check_profile_preempt(thread, old_ep)) {
            resched_cpu = scheduler.m_which_cpu;
        }
    });

    if (auto *const queue = thread.waiter_state().wait_queue(); queue != nullptr) {
        queue->get_lock().assert_held();
        queue->requeue_waiter_locked(&thread);
    }

    if (resched_cpu != INVALID_CPU_NUM) {
        SCHEDULE_PROFILE_RESCHEDULES.add(resched_cpu, 1);
        Impl::reschedule_mask(CpuMask::of(resched_cpu));
    }
}

template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, OwnedWaitQueue &owq, InheritedProfile const &old_ipv,
                           UpdateDynamicParams update_dynamic_params) -> void {
    auto const at = to_sched_time(time::SteadyClock::now());
    auto const old_ep = effective_of(old_ipv);
    auto const new_ep = effective_of(owq.m_ipv);
    update_dynamic_params(upstream, owq, old_ep, new_ep, at, true);
}

auto Scheduler::thread_base_profile_changed(Thread &thread) -> void {
    Pi::common(thread, thread,
               [](Thread &, Thread &target, EffectiveProfile const &old_ep,
                  EffectiveProfile const &new_ep, SchedTime const at, bool const was_active) {
                   auto &dl = target.scheduler_state().m_deadline;
                   if (target.waiter_state().is_queued_owned()) {
                       if (new_ep.discipline != DisciplineKind::Deadline) {
                           dl = DeadlineDynamicState{};
                       } else if (old_ep.discipline == DisciplineKind::Deadline &&
                                  dl.finish_time > SchedTime{0}) {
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
                   write_sink_cbs(dl, new_ep, new_ep.deadline.utilization, at, candidate_finish,
                                  prev.lag);
               });
}

auto Scheduler::upstream_thread_base_profile_changed(Thread const &upstream, Thread &target)
    -> void {
    DEBUG_ASSERT(&upstream != &target);
    Pi::common(
        upstream, target,
        [](Thread const &up, Thread &dst, EffectiveProfile const &old_ep,
           EffectiveProfile const &new_ep, SchedTime const at, bool const was_active) {
            auto const &up_ctx = up.scheduler_state();
            auto const up_finish =
                up_ctx.m_profile.effective.discipline == DisciplineKind::Deadline &&
                        up_ctx.m_deadline.finish_time > SchedTime{0}
                    ? up_ctx.m_deadline.finish_time
                    : SchedTime::max();

            auto &dl = dst.scheduler_state().m_deadline;
            if (dst.waiter_state().is_queued_owned()) {
                clamp_intermediate_finish(dl, new_ep, at, up_finish);
                return;
            }
            if (new_ep.discipline != DisciplineKind::Deadline) {
                dl = DeadlineDynamicState{};
                return;
            }
            if (old_ep.discipline != DisciplineKind::Deadline) {
                auto const candidate = std::min(at + new_ep.deadline.deadline, up_finish);
                write_sink_cbs(dl, new_ep, new_ep.deadline.utilization, at, candidate,
                               SchedDuration{0});
                return;
            }
            auto const prev = read_thread_cbs(dl, old_ep, at, was_active);
            auto next_lag = prev.lag;
            if (new_ep.uncapped_utilization < old_ep.uncapped_utilization &&
                old_ep.uncapped_utilization > Utilization{0}) {
                next_lag =
                    scale_lag(prev.lag, new_ep.uncapped_utilization, old_ep.uncapped_utilization);
            }
            auto const candidate = std::min(dl.start_time + new_ep.deadline.deadline, up_finish);
            write_sink_cbs(dl, new_ep, new_ep.deadline.utilization, at, candidate, next_lag);
        });
}

auto Scheduler::upstream_thread_base_profile_changed(Thread const &upstream, OwnedWaitQueue &target,
                                                     InheritedProfile const &old_ipv) -> void {
    Pi::common(
        upstream, target, old_ipv,
        [](Thread const &up, OwnedWaitQueue &dst, EffectiveProfile const &old_ep,
           EffectiveProfile const &new_ep, SchedTime const at, bool) {
            if (dst.m_owner != nullptr) {
                return;
            }
            auto const &up_ctx = up.scheduler_state();
            auto const up_finish =
                up_ctx.m_profile.effective.discipline == DisciplineKind::Deadline &&
                        up_ctx.m_deadline.finish_time > SchedTime{0}
                    ? up_ctx.m_deadline.finish_time
                    : SchedTime::max();

            auto &dl = dst.m_dynamic_deadline;
            if (new_ep.discipline != DisciplineKind::Deadline) {
                dl = DeadlineDynamicState{};
                return;
            }
            if (old_ep.discipline != DisciplineKind::Deadline) {
                auto const candidate = std::min(at + new_ep.deadline.deadline, up_finish);
                write_sink_cbs(dl, new_ep, new_ep.uncapped_utilization, at, candidate,
                               SchedDuration{0});
                return;
            }
            auto const prev = read_owq_cbs(dl, old_ep, at);
            auto next_lag = prev.lag;
            if (new_ep.uncapped_utilization < old_ep.uncapped_utilization &&
                old_ep.uncapped_utilization > Utilization{0}) {
                next_lag =
                    scale_lag(prev.lag, new_ep.uncapped_utilization, old_ep.uncapped_utilization);
            }
            auto const candidate = std::min(dl.start_time + new_ep.deadline.deadline, up_finish);
            write_sink_cbs(dl, new_ep, new_ep.uncapped_utilization, at, candidate, next_lag);
        });
}

template <typename Upstream>
auto Scheduler::join_node_to_pi_graph(Upstream const &upstream, Thread &target) -> void {
    if constexpr (std::is_same_v<Upstream, Thread>) {
        DEBUG_ASSERT(&upstream != &target);
        bool const target_is_sink = !target.waiter_state().is_queued_owned();
        // Charge the contending running thread on its own CPU before lending its remaining slice to
        // a remote CPU sink.
        if (target_is_sink && &upstream == Thread::Current::get() &&
            upstream.scheduler_state().discipline() == DisciplineKind::Deadline &&
            upstream.scheduler_state().curr_cpu() != target.scheduler_state().curr_cpu()) {
            auto &here = Scheduler::current();
            Guard const guard{here.get_lock(), IrqSave};
            here.update_runtime();
        }
    }
    Pi::common(upstream, target,
               [](Upstream const &up, Thread &dst, EffectiveProfile const &old_ep,
                  EffectiveProfile const &new_ep, SchedTime const at, bool const was_active) {
                   SinkSnapshot up_snap{};
                   if constexpr (std::is_same_v<Upstream, Thread>) {
                       auto const &up_ctx = up.scheduler_state();
                       up_snap = read_thread_cbs(up_ctx.m_deadline, up_ctx.m_profile.effective, at,
                                                 up_ctx.m_runqueue_state.is_active());
                   } else {
                       up_snap = read_owq_cbs(up.m_dynamic_deadline, effective_of(up.m_ipv), at);
                   }

                   auto &dl = dst.scheduler_state().m_deadline;
                   if (dst.waiter_state().is_queued_owned()) {
                       clamp_intermediate_finish(dl, new_ep, at, up_snap.finish);
                       return;
                   }
                   auto const dst_snap = read_thread_cbs(dl, old_ep, at, was_active);
                   write_sink_cbs(dl, new_ep, new_ep.deadline.utilization, at,
                                  std::min(dst_snap.finish, up_snap.finish),
                                  dst_snap.lag + up_snap.lag);
               });
}

template <typename Upstream>
auto Scheduler::join_node_to_pi_graph(Upstream const &upstream, OwnedWaitQueue &target,
                                      InheritedProfile const &old_ipv) -> void {
    if constexpr (std::is_same_v<Upstream, OwnedWaitQueue>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    if constexpr (std::is_same_v<Upstream, Thread>) {
        // Charge the contending running thread on its own CPU before lending its remaining slice to
        // an unowned wait queue sink.
        if (target.m_owner == nullptr && &upstream == Thread::Current::get() &&
            upstream.scheduler_state().discipline() == DisciplineKind::Deadline) {
            auto &here = Scheduler::current();
            Guard const guard{here.get_lock(), IrqSave};
            here.update_runtime();
        }
    }
    Pi::common(upstream, target, old_ipv,
               [](Upstream const &up, OwnedWaitQueue &dst, EffectiveProfile const &old_ep,
                  EffectiveProfile const &new_ep, SchedTime const at, bool) {
                   if (dst.m_owner != nullptr) {
                       return;
                   }
                   SinkSnapshot up_snap{};
                   if constexpr (std::is_same_v<Upstream, Thread>) {
                       auto const &up_ctx = up.scheduler_state();
                       up_snap = read_thread_cbs(up_ctx.m_deadline, up_ctx.m_profile.effective, at,
                                                 up_ctx.m_runqueue_state.is_active());
                   } else {
                       up_snap = read_owq_cbs(up.m_dynamic_deadline, effective_of(up.m_ipv), at);
                   }

                   auto &dl = dst.m_dynamic_deadline;
                   auto const dst_snap = read_owq_cbs(dl, old_ep, at);
                   write_sink_cbs(dl, new_ep, new_ep.uncapped_utilization, at,
                                  std::min(dst_snap.finish, up_snap.finish),
                                  dst_snap.lag + up_snap.lag);
               });
}

template <typename Upstream>
auto Scheduler::Pi::split_sink_cbs(Upstream &up, DeadlineDynamicState &target_dl,
                                   EffectiveProfile const &old_ep, EffectiveProfile const &new_ep,
                                   SchedTime const at, SinkSnapshot const &prev,
                                   Utilization const rem_sink_util) -> void {
    auto const lost_util = old_ep.uncapped_utilization - new_ep.uncapped_utilization;
    if (old_ep.discipline == DisciplineKind::Deadline && lost_util > Utilization{0} &&
        old_ep.uncapped_utilization > Utilization{0}) {
        auto const share_util = std::min(lost_util, old_ep.uncapped_utilization);
        auto const up_lag = scale_lag(prev.lag, share_util, old_ep.uncapped_utilization);
        auto const rem_lag = prev.lag - up_lag;

        if constexpr (std::is_same_v<Upstream, Thread>) {
            auto &up_ctx = up.scheduler_state();
            auto const &up_ep = up_ctx.m_profile.effective;
            if (up_ep.discipline == DisciplineKind::Deadline) {
                auto const stored = up_ctx.m_deadline.finish_time;
                auto const up_candidate =
                    stored > SchedTime{0} ? stored : at + up_ep.deadline.deadline;
                write_sink_cbs(up_ctx.m_deadline, up_ep, up_ep.deadline.utilization, at,
                               up_candidate, up_lag);
            }
        } else {
            auto const up_ep = effective_of(up.m_ipv);
            if (up_ep.discipline == DisciplineKind::Deadline) {
                write_sink_cbs(up.m_dynamic_deadline, up_ep, up_ep.uncapped_utilization, at,
                               prev.finish, up_lag);
            }
        }

        write_sink_cbs(target_dl, new_ep, rem_sink_util, at, prev.finish, rem_lag);
        return;
    }

    if (new_ep.discipline != DisciplineKind::Deadline) {
        target_dl = DeadlineDynamicState{};
    }
}

template <typename Upstream>
auto Scheduler::split_node_from_pi_graph(Upstream &upstream, Thread &target) -> void {
    if constexpr (std::is_same_v<Upstream, Thread>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target,
               [](Upstream &up, Thread &dst, EffectiveProfile const &old_ep,
                  EffectiveProfile const &new_ep, SchedTime const at, bool const was_active) {
                   auto &dl = dst.scheduler_state().m_deadline;
                   if (dst.waiter_state().is_queued_owned()) {
                       if (new_ep.discipline != DisciplineKind::Deadline) {
                           dl = DeadlineDynamicState{};
                       }
                       return;
                   }
                   Pi::split_sink_cbs(up, dl, old_ep, new_ep, at,
                                      read_thread_cbs(dl, old_ep, at, was_active),
                                      new_ep.deadline.utilization);
               });
}

template <typename Upstream>
auto Scheduler::split_node_from_pi_graph(Upstream &upstream, OwnedWaitQueue &target,
                                         InheritedProfile const &old_ipv) -> void {
    if constexpr (std::is_same_v<Upstream, OwnedWaitQueue>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target, old_ipv,
               [](Upstream &up, OwnedWaitQueue &dst, EffectiveProfile const &old_ep,
                  EffectiveProfile const &new_ep, SchedTime const at, bool) {
                   auto &dl = dst.m_dynamic_deadline;
                   if (dst.m_owner != nullptr) {
                       if (new_ep.discipline != DisciplineKind::Deadline) {
                           dl = DeadlineDynamicState{};
                       }
                       return;
                   }
                   Pi::split_sink_cbs(up, dl, old_ep, new_ep, at, read_owq_cbs(dl, old_ep, at),
                                      new_ep.uncapped_utilization);
               });
}

template auto Scheduler::join_node_to_pi_graph(Thread const &, Thread &) -> void;
template auto Scheduler::join_node_to_pi_graph(OwnedWaitQueue const &, Thread &) -> void;
template auto Scheduler::join_node_to_pi_graph(Thread const &, OwnedWaitQueue &,
                                               InheritedProfile const &) -> void;
template auto Scheduler::join_node_to_pi_graph(OwnedWaitQueue const &, OwnedWaitQueue &,
                                               InheritedProfile const &) -> void;
template auto Scheduler::split_node_from_pi_graph(Thread &, Thread &) -> void;
template auto Scheduler::split_node_from_pi_graph(OwnedWaitQueue &, Thread &) -> void;
template auto Scheduler::split_node_from_pi_graph(Thread &, OwnedWaitQueue &,
                                                  InheritedProfile const &) -> void;
template auto Scheduler::split_node_from_pi_graph(OwnedWaitQueue &, OwnedWaitQueue &,
                                                  InheritedProfile const &) -> void;

auto Scheduler::Impl::num_profile_reschedules(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_PROFILE_RESCHEDULES.get(cpu));
}
} // namespace ours::task
