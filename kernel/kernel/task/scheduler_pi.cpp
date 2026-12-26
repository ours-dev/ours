/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>

#include <type_traits>

#include <gktl/counter.hpp>

namespace ours::task {
namespace {
    /// Count of reschedules triggered by effective-profile updates on each CPU.
    GKTL_COUNTER(SCHEDULE_PROFILE_RESCHEDULES, "schedule.profile_reschedules");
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
};

template <typename Upstream, typename UpdateDynamicParams>
auto Scheduler::Pi::common(Upstream &upstream, Thread &thread,
                           UpdateDynamicParams update_dynamic_params) -> void {
    auto &context = thread.scheduler_state();

    auto resched_cpu = INVALID_CPU_NUM;
    with_thread_rq(thread, [&](auto &guard) {
        auto &scheduler = guard.scheduler();
        scheduler.get_lock().assert_held();

        auto const old_ep = context.m_profile.effective;
        auto const recompute = [&] {
            context.recompute_profile();
            update_dynamic_params(upstream, thread, old_ep, context.m_profile.effective);
        };

        if (!context.runqueue_state().is_active()) {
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
    auto const ep = owq.effective_profile();
    update_dynamic_params(upstream, owq, ep, ep);
}

auto Scheduler::thread_base_profile_changed(Thread &thread) -> void {
    Pi::common(thread, thread,
               [](auto &, auto &, EffectiveProfile const &, EffectiveProfile const &) {});
}

template <typename Target>
auto Scheduler::upstream_thread_base_profile_changed(Thread const &upstream, Target &target)
    -> void {
    if constexpr (std::is_same_v<Target, Thread>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target,
               [](auto &, auto &, EffectiveProfile const &, EffectiveProfile const &) {});
}

template <typename Upstream, typename Target>
auto Scheduler::join_node_to_pi_graph(Upstream const &upstream, Target &target) -> void {
    if constexpr (std::is_same_v<Upstream, Target>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target,
               [](auto &, auto &, EffectiveProfile const &, EffectiveProfile const &) {});
}

template <typename Upstream, typename Target>
auto Scheduler::split_node_from_pi_graph(Upstream &upstream, Target &target) -> void {
    if constexpr (std::is_same_v<Upstream, Target>) {
        DEBUG_ASSERT(&upstream != &target);
    }
    Pi::common(upstream, target,
               [](auto &, auto &, EffectiveProfile const &, EffectiveProfile const &) {});
}

template auto Scheduler::upstream_thread_base_profile_changed(Thread const &, Thread &) -> void;
template auto Scheduler::upstream_thread_base_profile_changed(Thread const &, OwnedWaitQueue &)
    -> void;
template auto Scheduler::join_node_to_pi_graph(Thread const &, Thread &) -> void;
template auto Scheduler::join_node_to_pi_graph(OwnedWaitQueue const &, Thread &) -> void;
template auto Scheduler::join_node_to_pi_graph(Thread const &, OwnedWaitQueue &) -> void;
template auto Scheduler::split_node_from_pi_graph(Thread &, Thread &) -> void;
template auto Scheduler::split_node_from_pi_graph(OwnedWaitQueue &, Thread &) -> void;
template auto Scheduler::split_node_from_pi_graph(Thread &, OwnedWaitQueue &) -> void;

auto Scheduler::num_profile_reschedules(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_PROFILE_RESCHEDULES.get(cpu));
}
} // namespace ours::task
