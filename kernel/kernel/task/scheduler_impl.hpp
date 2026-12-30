/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KERNEL_TASK_SCHEDULER_IMPL_HPP
#define KERNEL_TASK_SCHEDULER_IMPL_HPP 1

#include <ours/task/scheduler.hpp>

#include <utility> // std::to_underlying

#include <arch/spin_hint.hpp>

namespace ours::task {
/// The scheduler's helpers that more than one of its sources calls.
struct Scheduler::Impl {
    /// Runs |f| under the lock of the run queue |thread| is on.
    ///
    /// Behavior: |f| gets the guard. Retries while |thread| is between two run queues.
    template <typename Option = sync::NoIrqSave, typename F>
    static auto with_thread_rq(Thread &thread, F f) -> void;

    TA_REQUIRES(self.get_lock())
    static auto schedule_of(Scheduler &self, Discipline discipline) -> ISchedule &;

    TA_REQUIRES(self.get_lock())
    static auto enqueue_thread(Scheduler &self, Thread *thread, EnqueueOptions options) -> void;

    TA_REQUIRES(self.get_lock())
    [[nodiscard]]
    static auto dequeue_thread(Scheduler &self, Thread *thread, DequeueOptions options) -> bool;

    /// Whether the change of |thread|'s profile from |old_ep| calls for a reschedule.
    TA_REQUIRES(self.get_lock())
    [[nodiscard]]
    static auto check_profile_preempt(Scheduler &self, Thread &thread,
                                      EffectiveProfile const &old_ep) -> bool;

    static auto assert_thread_in_scheduler(Scheduler &self, Thread *thread) -> void;

    /// Asks each CPU of |mask| to reschedule.
    ///
    /// Behavior: this CPU does so at its next preemption point, not inside the call.
    static auto reschedule_mask(CpuMask const &mask) -> void;

    [[nodiscard]]
    static auto num_kept(CpuNum cpu) -> u64;

    [[nodiscard]]
    static auto num_profile_reschedules(CpuNum cpu) -> u64;
};

FORCE_INLINE
inline auto Scheduler::Impl::schedule_of(Scheduler &self, Discipline const discipline)
    -> ISchedule & {
    auto *const schedule = self.m_schedules[std::to_underlying(discipline)];
    DEBUG_ASSERT(schedule != nullptr, "No scheduler for discipline[{}]",
                 std::to_underlying(discipline));
    return *schedule;
}

template <typename Option, typename F>
auto Scheduler::Impl::with_thread_rq(Thread &thread, F f) -> void {
    auto &state = thread.scheduler_state();
    for (;;) {
        auto const cpu = state.curr_cpu();
        auto &self = of(cpu);
        {
            RunQueueGuard<Option> guard{self};
            // A Migrating thread sits between two run queue locks and still names the source CPU;
            // spin with the lock dropped until attach_thread() lands it.
            auto const at = state.placement();
            if (at.cpu == cpu && at.state != Placement::State::Migrating) {
                f(guard);
                return;
            }
        }
        arch::spin_hint();
    }
}
} // namespace ours::task

#endif // #ifndef KERNEL_TASK_SCHEDULER_IMPL_HPP
