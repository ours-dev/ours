/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_SCHEDULER_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_SCHEDULER_TEST_ACCESS_HPP 1

#include <ours/assert.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/sync/chain_lock.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <concepts>
#include <string_view>
#include <utility>

#include <arch/auto_interrupt_disabler.hpp>
#include <kernel/kernel/task/sched/discipline.hpp>
#include <kernel/kernel/task/scheduler_impl.hpp>

namespace ours::task {
/// Test-only inspection and probe helpers over a CPU's Scheduler and FairScheduler under m_rqlock.
struct SchedulerTestAccess {
    static constexpr usize CAPACITY = 16;

    static constexpr SchedDuration LONG_SLICE = to_sched_duration(Milliseconds(64));

    static auto placement(Thread &thread) -> task::Placement::Value {
        return thread.scheduler_state().placement();
    }

    /// What a join of |thread| waits for.
    static auto exited(Thread &thread) -> sync::Event & {
        return thread.m_task_state.exited();
    }

    static auto exec_runtime(Thread &thread) -> SchedDuration {
        return thread.scheduler_state().exec_runtime();
    }

    static auto vruntime(Thread &thread) -> SchedDuration {
        return thread.scheduler_state().vruntime();
    }

    static auto virtual_deadline(Thread &thread) -> SchedTime {
        return thread.scheduler_state().virtual_deadline();
    }

    static auto deadline_state(Thread &thread) -> DeadlineDynamicState {
        auto &ctx = thread.scheduler_state();
        auto &scheduler = Scheduler::of(ctx.curr_cpu());
        Guard guard{scheduler.get_lock(), IrqSave};
        return ctx.m_deadline;
    }

    static auto deadline_next_event(CpuNum const cpu) -> ustl::Option<SchedTime> {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        scheduler.update_runtime();
        return sched::Discipline::of(DisciplineKind::Deadline)
            .next_event(scheduler, scheduler.m_clock);
    }

    static auto deadline_next_event_delta(CpuNum const cpu) -> ustl::Option<SchedDuration> {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        scheduler.update_runtime();
        auto const at = scheduler.m_clock;
        if (auto const when =
                sched::Discipline::of(DisciplineKind::Deadline).next_event(scheduler, at)) {
            return ustl::Option<SchedDuration>(*when - at);
        }
        return ustl::none();
    }

    static auto deadline_utilization(CpuNum const cpu) -> Utilization {
        return Scheduler::of(cpu).m_deadline.m_utilization.load(std::memory_order_relaxed);
    }

    static auto deadline_num_runnable(CpuNum const cpu) -> usize {
        return Scheduler::of(cpu).m_deadline.m_num_runnable.load(std::memory_order_relaxed);
    }

    static auto charge_cpu(CpuNum const cpu) -> void {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        scheduler.update_runtime();
    }

    /// Runs |body| with |cpu|'s run queue lock held and interrupts off, so that |cpu| finishes no
    /// switch meanwhile.
    template <std::invocable F>
    static auto with_run_queue_held(CpuNum const cpu, F &&body) -> void {
        Guard guard{Scheduler::of(cpu).get_lock(), IrqSave};
        std::forward<F>(body)();
    }

    static auto request_reschedule(CpuNum const cpu) -> void {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        scheduler.request_reschedule();
    }

    static auto nominate_fair(CpuNum const cpu, Thread &curr, Thread &next) -> bool {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        scheduler.update_runtime();
        return sched::Discipline::of(DisciplineKind::Normal).yield_thread(scheduler, curr, &next);
    }

    static auto fair_nominee(CpuNum const cpu) -> Thread * {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        return scheduler.m_fair.m_nominated;
    }

    static auto fair_next_event(CpuNum const cpu) -> ustl::Option<SchedTime> {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        scheduler.update_runtime();
        return sched::Discipline::of(DisciplineKind::Normal)
            .next_event(scheduler, scheduler.m_clock);
    }

    static auto fair_next_event_delta(CpuNum const cpu) -> ustl::Option<SchedDuration> {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        scheduler.update_runtime();
        auto const now = scheduler.m_clock;
        if (auto const when =
                sched::Discipline::of(DisciplineKind::Normal).next_event(scheduler, now)) {
            return ustl::Option<SchedDuration>(*when - now);
        }
        return ustl::none();
    }

    static auto current_switches() -> SchedulerState::Metrics {
        arch::AutoInterruptDisabler const no_interrupts;
        return Thread::Current::get()->scheduler_state().m_metrics;
    }

    static auto set_slice(Thread &thread, SchedDuration const slice) -> void {
        auto &timeslice = thread.scheduler_state().m_timeslice;
        timeslice.m_base = static_cast<u32>(slice.raw());
        timeslice.m_extension |= Timeslice::TIMESLICE_CUSTOM_BIT;
    }

    /// How many threads on the global list are called |name|.
    static auto num_spawned(std::string_view const name) -> usize {
        auto found = usize{0};
        Guard const guard{Thread::SPAWNED_THREADS_LOCK, IrqSave};
        for (auto const &thread: Thread::SPAWNED_THREADS) {
            if (std::string_view{thread.name()} == name) {
                ++found;
            }
        }
        return found;
    }

    struct Standing {
        Weight base{};
        Weight inherited{};
        Weight effective{};
        bool parked = false;
    };

    static auto standing(Thread &thread) -> Standing {
        Guard const guard{thread.get_pi_lock(), IrqSave};
        auto const &profile = thread.scheduler_state().m_profile;
        return {.base = profile.base.weight,
                .inherited = profile.inherited.inherited_weight,
                .effective = profile.effective.weight,
                .parked = thread.is_state_parked()};
    }

    struct Snapshot {
        static constexpr usize CAPACITY = SchedulerTestAccess::CAPACITY;
        Thread *queued[CAPACITY]{};
        usize num_queued = 0;
        Thread *current = nullptr;
        usize switches = 0;
    };

    struct Placements {
        SchedDuration before[CAPACITY]{};
        SchedDuration after[CAPACITY]{};
        usize count = 0;
    };

    struct Requests {
        struct Entry {
            Thread *thread = nullptr;
            SchedDuration vruntime{};
            SchedTime deadline{};
            SchedDuration lag{};
        };
        Entry entries[CAPACITY]{};
        usize count = 0;
    };

    static auto waiting_requests(CpuNum const cpu) -> Requests {
        auto &scheduler = Scheduler::of(cpu);
        Requests requests;
        Guard guard{scheduler.get_lock(), IrqSave};
        auto &queue = scheduler.m_fair;
        queue.for_each([&queue, &requests](SchedulerState &ctx) -> bool {
            if (requests.count == CAPACITY) {
                return false;
            }
            requests.entries[requests.count] = {.thread = Thread::of(&ctx),
                                                .vruntime = ctx.vruntime(),
                                                .deadline = ctx.virtual_deadline(),
                                                .lag = queue.lag_of(ctx)};
            requests.count += 1;
            return true;
        });
        return requests;
    }

    struct Running {
        Thread *thread = nullptr;
        SchedDuration lag{};
        SchedDuration request_left{};
        SchedTime deadline{};
        Weight weight{};
        Weight total_weight{};
        usize switches = 0;
    };

    static auto running(CpuNum const cpu) -> Running {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        return running_locked(scheduler, scheduler.m_fair);
    }

    static auto fair_load(CpuNum const cpu) -> Weight {
        return Scheduler::of(cpu).m_fair.load();
    }

    static auto fair_num_runnable(CpuNum const cpu) -> usize {
        return Scheduler::of(cpu).m_fair.num_runnable();
    }

    static auto accounting_matches(CpuNum const cpu) -> bool {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        usize fair_count = 0;
        Weight fair_total{};
        scheduler.m_fair.for_each([&](SchedulerState &ctx) -> bool {
            ++fair_count;
            fair_total += ctx.weight();
            return true;
        });

        usize deadline_count = 0;
        Utilization deadline_total{};
        for (auto const &ctx: scheduler.m_deadline.m_queue) {
            ++deadline_count;
            deadline_total += ctx.m_profile.effective.deadline.utilization;
        }
        auto const deadline_waiting = deadline_count;

        auto &current = scheduler.m_curr_thread->scheduler_state();
        if (current.runqueue_state().is_active()) {
            if (current.discipline() == DisciplineKind::Deadline) {
                ++deadline_count;
                deadline_total += current.m_profile.effective.deadline.utilization;
            } else {
                ++fair_count;
                fair_total += current.weight();
            }
        }
        return scheduler.num_runnable() == fair_count + deadline_count &&
               scheduler.m_fair.num_runnable() == fair_count &&
               scheduler.m_fair.load() == fair_total &&
               scheduler.m_deadline.m_num_queued == deadline_waiting &&
               scheduler.m_deadline.m_num_runnable.load(std::memory_order_relaxed) ==
                   deadline_count &&
               scheduler.m_deadline.m_utilization.load(std::memory_order_relaxed) == deadline_total;
    }

    static auto snapshot(CpuNum const cpu) -> Snapshot {
        auto &scheduler = Scheduler::of(cpu);
        Snapshot shot;
        Guard guard{scheduler.get_lock(), IrqSave};
        shot.switches = Scheduler::num_switches(cpu);
        shot.current = scheduler.m_curr_thread;
        scheduler.m_fair.for_each([&shot](SchedulerState &ctx) -> bool {
            if (shot.num_queued == Snapshot::CAPACITY) {
                return false;
            }
            shot.queued[shot.num_queued] = Thread::of(&ctx);
            shot.num_queued += 1;
            return true;
        });
        return shot;
    }

    struct Load {
        usize num_runnable = 0;
        Weight weight{};
    };

    static auto load(CpuNum const cpu) -> Load {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        return {.num_runnable = scheduler.m_fair.num_runnable(), .weight = scheduler.m_fair.load()};
    }

    static auto num_switches(CpuNum const cpu) -> usize {
        return Scheduler::num_switches(cpu);
    }

    static auto reschedule(CpuNum const cpu) -> void {
        Scheduler::Impl::reschedule_mask(CpuMask::of(cpu));
    }

    [[nodiscard]]
    static auto num_kept(CpuNum const cpu) -> u64 {
        return Scheduler::Impl::num_kept(cpu);
    }

    [[nodiscard]]
    static auto num_profile_reschedules(CpuNum const cpu) -> u64 {
        return Scheduler::Impl::num_profile_reschedules(cpu);
    }

    static auto place_waiting_again(CpuNum const cpu) -> Placements {
        auto &scheduler = Scheduler::of(cpu);
        Guard guard{scheduler.get_lock(), IrqSave};
        scheduler.update_runtime();
        return place_again_locked(scheduler, scheduler.m_fair);
    }

  private:
    TA_REQUIRES(scheduler.get_lock())
    static auto running_locked(Scheduler &scheduler, sched::FairRunQueue &queue) -> Running {
        Running running;
        auto *const thread = scheduler.m_curr_thread;
        auto &ctx = thread->scheduler_state();
        if (ctx.discipline() == DisciplineKind::Normal && ctx.runqueue_state().is_active()) {
            running = {.thread = thread,
                       .lag = queue.lag_of(ctx),
                       .request_left = ctx.virtual_deadline() - ctx.vruntime(),
                       .deadline = ctx.virtual_deadline(),
                       .weight = ctx.weight(),
                       .total_weight = queue.total_weight(),
                       .switches = Scheduler::num_switches(scheduler.m_which_cpu)};
        }
        return running;
    }

    TA_REQUIRES(scheduler.get_lock())
    static auto place_again_locked(Scheduler &scheduler, sched::FairRunQueue &queue) -> Placements {
        Placements placements;
        SchedulerState *waiting[CAPACITY]{};
        usize num_waiting = 0;
        queue.for_each([&waiting, &num_waiting](SchedulerState &ctx) -> bool {
            if (num_waiting == CAPACITY) {
                return false;
            }
            waiting[num_waiting] = &ctx;
            num_waiting += 1;
            return true;
        });

        for (usize i = 0; i < num_waiting; ++i) {
            placements.before[i] = queue.lag_of(*waiting[i]);
            round_trip(scheduler, *waiting[i]);
            placements.after[i] = queue.lag_of(*waiting[i]);
        }
        placements.count = num_waiting;
        return placements;
    }

    TA_REQUIRES(scheduler.get_lock())
    static auto round_trip(Scheduler &scheduler, SchedulerState &ctx) -> void {
        auto *const thread = Thread::of(&ctx);
        [[maybe_unused]]
        auto const dequeued = scheduler.dequeue_thread(thread, sched::DequeueOptions::None);
        DEBUG_ASSERT(dequeued);
        scheduler.enqueue_thread(thread, sched::EnqueueOptions::None);
    }
};
} // namespace ours::task

#endif // #ifndef OURS_KERNEL_TESTS_SCHEDULER_TEST_ACCESS_HPP
