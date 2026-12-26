/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <type_traits>

#include <gktl/counter.hpp>

namespace ours::task {
namespace {
    /// Count of reschedules triggered by effective-profile updates on each CPU.
    GKTL_COUNTER(SCHEDULE_PROFILE_RESCHEDULES, "schedule.profile_reschedules");

    struct SinkSnapshot {
        SchedDuration lag{};
        SchedTime finish{SchedTime::max()};
    };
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
    static auto common(Upstream &upstream, OwnedWaitQueue &owq,
                       UpdateDynamicParams update_dynamic_params) -> void;

    [[nodiscard]]
    static auto is_sink(Thread const &thread) -> bool {
        return !thread.waiter_state().has_pi_contribution();
    }

    [[nodiscard]]
    static auto is_sink(OwnedWaitQueue const &owq) -> bool {
        return owq.m_owner == nullptr;
    }

    [[nodiscard]]
    static auto dynamic_of(Thread &thread) -> DeadlineDynamicState & {
        return thread.scheduler_state().m_deadline;
    }

    [[nodiscard]]
    static auto dynamic_of(Thread const &thread) -> DeadlineDynamicState const & {
        return thread.scheduler_state().m_deadline;
    }

    [[nodiscard]]
    static auto dynamic_of(OwnedWaitQueue &owq) -> DeadlineDynamicState & {
        return owq.m_dynamic_deadline;
    }

    [[nodiscard]]
    static auto dynamic_of(OwnedWaitQueue const &owq) -> DeadlineDynamicState const & {
        return owq.m_dynamic_deadline;
    }

    [[nodiscard]]
    static auto effective_of(Thread const &thread) -> EffectiveProfile const & {
        return thread.scheduler_state().m_profile.effective;
    }

    [[nodiscard]]
    static auto effective_of(OwnedWaitQueue const &owq) -> EffectiveProfile const & {
        return owq.m_effective;
    }

    [[nodiscard]]
    static auto sink_utilization(Thread const &, EffectiveProfile const &ep) -> Utilization {
        return ep.deadline.utilization;
    }

    [[nodiscard]]
    static auto sink_utilization(OwnedWaitQueue const &, EffectiveProfile const &ep)
        -> Utilization {
        return ep.uncapped_utilization;
    }

    /// Evaluates the live CBS lag and active deadline of a sink `Thread` at |at|.
    [[nodiscard]]
    static auto read_sink(Thread const &thread, EffectiveProfile const &ep, SchedTime const at,
                          bool const was_active) -> SinkSnapshot {
        if (ep.discipline != Discipline::Deadline) {
            return {};
        }
        auto const &dl = dynamic_of(thread);
        auto const util = ep.deadline.utilization;
        if (was_active) {
            auto const finish =
                dl.finish_time > SchedTime{0} ? dl.finish_time : at + ep.deadline.deadline;
            return SinkSnapshot{.lag = dl.lag_at(at, util), .finish = finish};
        }
        if (dl.time_slice_ns <= SchedDuration{0} || at >= dl.finish_time ||
            dl.time_slice_ns > (dl.finish_time - at) * util) {
            return SinkSnapshot{.lag = SchedDuration{0}, .finish = at + ep.deadline.deadline};
        }
        return SinkSnapshot{.lag = dl.lag_at(at, util), .finish = dl.finish_time};
    }

    /// Evaluates the live CBS lag and active deadline of an unowned sink `OwnedWaitQueue` at |at|.
    [[nodiscard]]
    static auto read_sink(OwnedWaitQueue const &owq, EffectiveProfile const &ep, SchedTime const at,
                          [[maybe_unused]] bool const was_active) -> SinkSnapshot {
        if (ep.discipline != Discipline::Deadline || ep.uncapped_utilization <= Utilization{0}) {
            return {};
        }
        auto const &dl = dynamic_of(owq);
        if (dl.finish_time <= SchedTime{0} && dl.time_slice_ns <= SchedDuration{0}) {
            return SinkSnapshot{.lag = SchedDuration{0}, .finish = at + ep.deadline.deadline};
        }
        return SinkSnapshot{
            .lag = dl.lag_at(at, ep.uncapped_utilization),
            .finish = dl.finish_time,
        };
    }

    ///Evaluates |upstream|'s CBS state immediately prior to joining the PI graph at |at|.
    [[nodiscard]]
    static auto read_joining_upstream(Thread const &upstream, SchedTime const at) -> SinkSnapshot {
        auto const &ep = effective_of(upstream);
        auto const active = upstream.scheduler_state().runqueue_state().is_active();
        return read_sink(upstream, ep, at, active);
    }

    [[nodiscard]]
    static auto read_joining_upstream(OwnedWaitQueue const &upstream, SchedTime const at)
        -> SinkSnapshot {
        return read_sink(upstream, effective_of(upstream), at, true);
    }

    template <typename Target>
    static auto write_sink(Target &target, EffectiveProfile const &new_ep, SchedTime const at,
                           SchedTime const candidate_finish, SchedDuration const lag) -> void {
        auto &dl = dynamic_of(target);
        if (new_ep.discipline != Discipline::Deadline) {
            dl = DeadlineDynamicState{};
            return;
        }
        auto const util = sink_utilization(target, new_ep);
        auto const finish =
            candidate_finish != SchedTime::max() ? candidate_finish : at + new_ep.deadline.deadline;
        dl.reconstruct(at, util, new_ep.deadline.deadline, finish, lag);
    }

    static auto update_intermediate_finish(Thread &target, EffectiveProfile const &new_ep,
                                           SchedTime const at, SchedTime const hint_finish)
        -> void {
        auto &dl = dynamic_of(target);
        if (new_ep.discipline != Discipline::Deadline) {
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

    static auto update_intermediate_finish(OwnedWaitQueue &, EffectiveProfile const &, SchedTime,
                                           SchedTime) -> void {}

    static auto on_base_profile_changed(Thread &thread, EffectiveProfile const &old_ep,
                                        EffectiveProfile const &new_ep, SchedTime const at,
                                        bool const was_active) -> void {
        auto &dl = dynamic_of(thread);
        if (!is_sink(thread)) {
            if (new_ep.discipline != Discipline::Deadline) {
                dl = DeadlineDynamicState{};
            } else if (old_ep.discipline == Discipline::Deadline && dl.finish_time > SchedTime{0}) {
                dl.finish_time = dl.start_time + new_ep.deadline.deadline;
            } else {
                dl.start_time = at;
                dl.finish_time = at + new_ep.deadline.deadline;
            }
            return;
        }

        if (new_ep.discipline != Discipline::Deadline) {
            dl = DeadlineDynamicState{};
            return;
        }
        if (old_ep.discipline != Discipline::Deadline) {
            dl.reset(at, new_ep.deadline);
            return;
        }

        auto const prev = read_sink(thread, old_ep, at, was_active);
        auto const candidate_finish = (was_active || dl.finish_time > at)
                                          ? dl.start_time + new_ep.deadline.deadline
                                          : at + new_ep.deadline.deadline;
        write_sink(thread, new_ep, at, candidate_finish, prev.lag);
    }

    template <typename Target>
    static auto on_upstream_base_profile_changed(Thread const &upstream, Target &target,
                                                 EffectiveProfile const &old_ep,
                                                 EffectiveProfile const &new_ep, SchedTime const at,
                                                 bool const was_active) -> void {
        auto const &up_ep = effective_of(upstream);
        auto const up_finish = up_ep.discipline == Discipline::Deadline &&
                                       dynamic_of(upstream).finish_time > SchedTime{0}
                                   ? dynamic_of(upstream).finish_time
                                   : SchedTime::max();

        if (!is_sink(target)) {
            update_intermediate_finish(target, new_ep, at, up_finish);
            return;
        }

        auto &dl = dynamic_of(target);
        if (new_ep.discipline != Discipline::Deadline) {
            dl = DeadlineDynamicState{};
            return;
        }
        if (old_ep.discipline != Discipline::Deadline) {
            auto const candidate = std::min(at + new_ep.deadline.deadline, up_finish);
            write_sink(target, new_ep, at, candidate, SchedDuration{0});
            return;
        }

        auto const prev = read_sink(target, old_ep, at, was_active);
        auto next_lag = prev.lag;
        if (new_ep.uncapped_utilization < old_ep.uncapped_utilization &&
            old_ep.uncapped_utilization > Utilization{0}) {
            next_lag = DeadlineDynamicState::scale_lag(prev.lag, new_ep.uncapped_utilization,
                                                       old_ep.uncapped_utilization);
        }
        auto candidate = dl.start_time + new_ep.deadline.deadline;
        if (up_finish != SchedTime::max()) {
            candidate = std::min(candidate, up_finish);
        }
        write_sink(target, new_ep, at, candidate, next_lag);
    }

    template <typename Upstream, typename Target>
    static auto on_join(Upstream const &upstream, Target &target, EffectiveProfile const &old_ep,
                        EffectiveProfile const &new_ep, SchedTime const at, bool const was_active)
        -> void {
        auto const up_snap = read_joining_upstream(upstream, at);
        if (!is_sink(target)) {
            update_intermediate_finish(target, new_ep, at, up_snap.finish);
            return;
        }

        if (new_ep.discipline != Discipline::Deadline) {
            dynamic_of(target) = DeadlineDynamicState{};
            return;
        }

        auto const target_snap = read_sink(target, old_ep, at, was_active);
        auto const candidate_finish = std::min(target_snap.finish, up_snap.finish);
        auto const merged_lag = target_snap.lag + up_snap.lag;
        write_sink(target, new_ep, at, candidate_finish, merged_lag);
    }

    template <typename Upstream, typename Target>
    static auto on_split(Upstream &upstream, Target &target, EffectiveProfile const &old_ep,
                         EffectiveProfile const &new_ep, SchedTime const at, bool const was_active)
        -> void {
        if (!is_sink(target)) {
            if (new_ep.discipline != Discipline::Deadline) {
                dynamic_of(target) = DeadlineDynamicState{};
            }
            return;
        }

        auto &target_dl = dynamic_of(target);
        auto const lost_util = old_ep.uncapped_utilization - new_ep.uncapped_utilization;
        if (old_ep.discipline == Discipline::Deadline && lost_util > Utilization{0} &&
            old_ep.uncapped_utilization > Utilization{0}) {
            auto const prev = read_sink(target, old_ep, at, was_active);
            auto const share_util = std::min(lost_util, old_ep.uncapped_utilization);
            auto const up_lag =
                DeadlineDynamicState::scale_lag(prev.lag, share_util, old_ep.uncapped_utilization);
            auto const rem_lag = prev.lag - up_lag;

            auto const &up_ep = effective_of(upstream);
            if (up_ep.discipline == Discipline::Deadline) {
                SchedTime up_candidate = SchedTime::max();
                if constexpr (std::is_same_v<Upstream, Thread>) {
                    auto const stored = dynamic_of(upstream).finish_time;
                    up_candidate = stored > SchedTime{0} ? stored : at + up_ep.deadline.deadline;
                } else {
                    up_candidate = prev.finish;
                }
                write_sink(upstream, up_ep, at, up_candidate, up_lag);
            }

            if (new_ep.discipline == Discipline::Deadline) {
                write_sink(target, new_ep, at, prev.finish, rem_lag);
            } else {
                target_dl = DeadlineDynamicState{};
            }
            return;
        }

        if (new_ep.discipline != Discipline::Deadline) {
            target_dl = DeadlineDynamicState{};
        }
    }
};

template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, Thread &thread,
                           UpdateDynamicParams update_dynamic_params) -> void {
    auto &context = thread.scheduler_state();

    auto resched_cpu = INVALID_CPU_NUM;
    with_thread_rq(thread, [&](auto &guard) {
        auto &scheduler = guard.scheduler();
        scheduler.get_lock().assert_held();

        auto const at = scheduler.queue_clock();
        auto const was_active = context.runqueue_state().is_active();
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

        scheduler.assert_thread_in_scheduler(&thread);

        // RunQueueGuard already charged the running thread at old_ep before any profile mutation.
        [[maybe_unused]]
        auto const dequeued = scheduler.dequeue_thread(&thread, DequeueOptions::Save);
        DEBUG_ASSERT(dequeued);

        recompute();

        if (old_ep.discipline != context.m_profile.effective.discipline) {
            scheduler.schedule_of(old_ep.discipline).switched_from(thread);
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
        reschedule_mask(CpuMask::of(resched_cpu));
    }
}

template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, OwnedWaitQueue &owq,
                           UpdateDynamicParams update_dynamic_params) -> void {
    auto const at = to_sched_time(time::SteadyClock::now());
    auto const old_ep = owq.m_effective;
    owq.recompute_effective_profile();
    update_dynamic_params(upstream, owq, old_ep, owq.m_effective, at, true);
}

auto Scheduler::thread_base_profile_changed(Thread &thread) -> void {
    Pi::common(thread, thread,
               [](Thread &, Thread &target, EffectiveProfile const &old_ep,
                  EffectiveProfile const &new_ep, SchedTime const at, bool const was_active) {
                   Pi::on_base_profile_changed(target, old_ep, new_ep, at, was_active);
               });
}

template <typename Target>
auto Scheduler::upstream_thread_base_profile_changed(Thread const &upstream, Target &target)
    -> void {
    if constexpr (std::is_same_v<Target, Thread>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target,
               [](Thread const &up, Target &dst, EffectiveProfile const &old_ep,
                  EffectiveProfile const &new_ep, SchedTime const at, bool const was_active) {
                   Pi::on_upstream_base_profile_changed(up, dst, old_ep, new_ep, at, was_active);
               });
}

template <typename Upstream, typename Target>
auto Scheduler::join_node_to_pi_graph(Upstream const &upstream, Target &target) -> void {
    if constexpr (std::is_same_v<Upstream, Target>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    if constexpr (std::is_same_v<Upstream, Thread>) {
        // Charge the contending running thread on its own CPU before lending its remaining slice to
        // a remote CPU or unowned wait queue sink.
        if (Pi::is_sink(target) && &upstream == Thread::Current::get() &&
            Pi::effective_of(upstream).discipline == Discipline::Deadline) {
            bool shares_rq = false;
            if constexpr (std::is_same_v<Target, Thread>) {
                shares_rq =
                    upstream.scheduler_state().curr_cpu() == target.scheduler_state().curr_cpu();
            }
            if (!shares_rq) {
                RunQueueGuard const charge_here{Scheduler::current()};
            }
        }
    }
    Pi::common(upstream, target,
               [](Upstream const &up, Target &dst, EffectiveProfile const &old_ep,
                  EffectiveProfile const &new_ep, SchedTime const at,
                  bool const was_active) { Pi::on_join(up, dst, old_ep, new_ep, at, was_active); });
}

template <typename Upstream, typename Target>
auto Scheduler::split_node_from_pi_graph(Upstream &upstream, Target &target) -> void {
    if constexpr (std::is_same_v<Upstream, Target>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target,
               [](Upstream &up, Target &dst, EffectiveProfile const &old_ep,
                  EffectiveProfile const &new_ep, SchedTime const at, bool const was_active) {
                   Pi::on_split(up, dst, old_ep, new_ep, at, was_active);
               });
}

template auto Scheduler::upstream_thread_base_profile_changed(Thread const &, Thread &) -> void;
template auto Scheduler::upstream_thread_base_profile_changed(Thread const &, OwnedWaitQueue &)
    -> void;
template auto Scheduler::join_node_to_pi_graph(Thread const &, Thread &) -> void;
template auto Scheduler::join_node_to_pi_graph(OwnedWaitQueue const &, Thread &) -> void;
template auto Scheduler::join_node_to_pi_graph(Thread const &, OwnedWaitQueue &) -> void;
template auto Scheduler::join_node_to_pi_graph(OwnedWaitQueue const &, OwnedWaitQueue &) -> void;
template auto Scheduler::split_node_from_pi_graph(Thread &, Thread &) -> void;
template auto Scheduler::split_node_from_pi_graph(OwnedWaitQueue &, Thread &) -> void;
template auto Scheduler::split_node_from_pi_graph(Thread &, OwnedWaitQueue &) -> void;
template auto Scheduler::split_node_from_pi_graph(OwnedWaitQueue &, OwnedWaitQueue &) -> void;

auto Scheduler::num_profile_reschedules(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_PROFILE_RESCHEDULES.get(cpu));
}
} // namespace ours::task
