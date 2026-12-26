/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_SCHEDULER_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_SCHEDULER_TEST_ACCESS_HPP 1

#include <ours/assert.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <arch/auto_interrupt_disabler.hpp>

namespace ours::task {
/// Test-only inspection and probe helpers over a CPU's Scheduler and FairScheduler under m_rqlock.
struct SchedulerTestAccess {
    static constexpr usize CAPACITY = 16;

    static constexpr SchedDuration LONG_SLICE = to_sched_duration(Milliseconds(64));

    static auto placement(Thread &thread) -> task::Placement::Value {
        return Scheduler::state_of(thread).placement();
    }

    static auto exec_runtime(Thread &thread) -> SchedDuration {
        return Scheduler::state_of(thread).exec_runtime();
    }

    static auto vruntime(Thread &thread) -> SchedDuration {
        return Scheduler::state_of(thread).vruntime();
    }

    static auto virtual_deadline(Thread &thread) -> SchedTime {
        return Scheduler::state_of(thread).virtual_deadline();
    }

    static auto charge_cpu(CpuNum const cpu) -> void {
        auto &scheduler = Scheduler::of(cpu);
        task::RunQueueGuard guard{scheduler};
    }

    static auto mark_preempt_pending(CpuNum const cpu) -> void {
        auto &scheduler = Scheduler::of(cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        scheduler.m_curr_thread->preemption_state().add_pending(scheduler.m_which_cpu);
    }

    static auto nominate_fair(CpuNum const cpu, Thread &curr, Thread &next) -> bool {
        auto &scheduler = Scheduler::of(cpu);
        task::RunQueueGuard guard{scheduler};
        return scheduler.m_fair.yield_to_thread(curr, next);
    }

    static auto fair_nominee(CpuNum const cpu) -> Thread * {
        auto &scheduler = Scheduler::of(cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        return scheduler.m_fair.m_nominated;
    }

    static auto fair_next_event(CpuNum const cpu) -> ustl::Option<SchedTime> {
        auto &scheduler = Scheduler::of(cpu);
        task::RunQueueGuard guard{scheduler};
        return scheduler.m_fair.next_event(scheduler.m_clock);
    }

    static auto fair_next_event_delta(CpuNum const cpu) -> ustl::Option<SchedDuration> {
        auto &scheduler = Scheduler::of(cpu);
        task::RunQueueGuard guard{scheduler};
        auto const now = scheduler.m_clock;
        if (auto const when = scheduler.m_fair.next_event(now)) {
            return ustl::Option<SchedDuration>(*when - now);
        }
        return ustl::none();
    }

    static auto current_switches() -> SchedulerState::Metrics {
        arch::AutoInterruptDisabler const no_interrupts;
        return Scheduler::state_of(*Thread::Current::get()).m_metrics;
    }

    static auto set_slice(Thread &thread, SchedDuration const slice) -> void {
        auto &timeslice = Scheduler::state_of(thread).m_timeslice;
        timeslice.m_base = static_cast<u32>(slice.raw());
        timeslice.m_extension |= Timeslice::TIMESLICE_CUSTOM_BIT;
    }

    struct Standing {
        Weight base{};
        Weight inherited{};
        Weight effective{};
        Weight contribution{};
        bool parked = false;
    };

    static auto standing(Thread &thread) -> Standing {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> const guard{thread.get_pi_lock()};
        auto const &profile = Scheduler::state_of(thread).m_profile;
        return {.base = profile.base.weight,
                .inherited = profile.inherited.inherited_weight,
                .effective = profile.effective.weight,
                .contribution = thread.waiter_state().pi_contribution(),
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
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        auto &queue = scheduler.m_fair.m_queue;
        queue.for_each([&queue, &requests](SchedulerState &ctx) -> bool {
            if (requests.count == CAPACITY) {
                return false;
            }
            requests.entries[requests.count] = {.thread = Scheduler::thread_of(ctx),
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
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        return running_locked(scheduler, scheduler.m_fair.m_queue);
    }

    static auto fair_load(CpuNum const cpu) -> Weight {
        return Scheduler::of(cpu).m_fair.load();
    }

    static auto fair_num_runnable(CpuNum const cpu) -> usize {
        return Scheduler::of(cpu).m_fair.num_runnable();
    }

    static auto accounting_matches(CpuNum const cpu) -> bool {
        auto &scheduler = Scheduler::of(cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        auto &queue = scheduler.m_fair.m_queue;
        usize count = 0;
        Weight total{};
        queue.for_each([&](SchedulerState &ctx) -> bool {
            ++count;
            total += ctx.weight();
            return true;
        });
        auto &current = Scheduler::state_of(*scheduler.m_curr_thread);
        if (current.runqueue_state().is_active()) {
            ++count;
            total += current.weight();
        }
        return scheduler.num_runnable() == count && scheduler.m_fair.num_runnable() == count &&
               scheduler.m_fair.load() == total;
    }

    static auto snapshot(CpuNum const cpu) -> Snapshot {
        auto &scheduler = Scheduler::of(cpu);
        Snapshot shot;
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        shot.switches = scheduler.m_num_switches;
        shot.current = scheduler.m_curr_thread;
        scheduler.m_fair.m_queue.for_each([&shot](SchedulerState &ctx) -> bool {
            if (shot.num_queued == Snapshot::CAPACITY) {
                return false;
            }
            shot.queued[shot.num_queued] = Scheduler::thread_of(ctx);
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
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        return {.num_runnable = scheduler.m_fair.num_runnable(), .weight = scheduler.m_fair.load()};
    }

    static auto num_switches(CpuNum const cpu) -> usize {
        auto &scheduler = Scheduler::of(cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        return scheduler.m_num_switches;
    }

    static auto reschedule(CpuNum const cpu) -> void {
        Scheduler::reschedule_mask(CpuMask::of(cpu));
    }

    [[nodiscard]]
    static auto num_kept(CpuNum const cpu) -> u64 {
        return Scheduler::num_kept(cpu);
    }

    [[nodiscard]]
    static auto num_profile_reschedules(CpuNum const cpu) -> u64 {
        return Scheduler::num_profile_reschedules(cpu);
    }

    static auto place_waiting_again(CpuNum const cpu) -> Placements {
        auto &scheduler = Scheduler::of(cpu);
        task::RunQueueGuard guard{scheduler};
        return place_again_locked(scheduler, scheduler.m_fair.m_queue);
    }

  private:
    TA_REQUIRES(scheduler.get_lock())
    static auto running_locked(Scheduler &scheduler, FairRunQueue &queue) -> Running {
        Running running;
        auto *const thread = scheduler.m_curr_thread;
        auto &ctx = Scheduler::state_of(*thread);
        if (ctx.discipline() == Discipline::Normal && ctx.runqueue_state().is_active()) {
            running = {.thread = thread,
                       .lag = queue.lag_of(ctx),
                       .request_left = ctx.virtual_deadline() - ctx.vruntime(),
                       .deadline = ctx.virtual_deadline(),
                       .weight = ctx.weight(),
                       .total_weight = queue.total_weight(),
                       .switches = scheduler.m_num_switches};
        }
        return running;
    }

    TA_REQUIRES(scheduler.get_lock())
    static auto place_again_locked(Scheduler &scheduler, FairRunQueue &queue) -> Placements {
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
        auto *const thread = Scheduler::thread_of(ctx);
        [[maybe_unused]]
        auto const dequeued = scheduler.dequeue_thread(thread, DequeueOptions::None);
        DEBUG_ASSERT(dequeued);
        scheduler.enqueue_thread(thread, EnqueueOptions::None);
    }
};
} // namespace ours::task

#endif // #ifndef OURS_KERNEL_TESTS_SCHEDULER_TEST_ACCESS_HPP
