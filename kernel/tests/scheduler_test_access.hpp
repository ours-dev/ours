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
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <arch/auto_interrupt_disabler.hpp>

namespace ours::task {
/// What the tests read of a CPU's scheduler and ask of it, each in one hold of its run queue lock.
/// The scheduler's one friend among the tests, so it is defined once, here.
struct SchedulerTestAccess {
    static constexpr usize CAPACITY = 16;

    /// The slice of the threads whose turns a test times: tens of times what a wakeup, a timer or a
    /// busy host adds, which the scheduling period is not. The rules that end a turn do not depend
    /// on the length.
    static constexpr SchedDuration LONG_SLICE = to_sched_duration(Milliseconds(64));

    static auto placement(Thread &thread) -> task::Placement::Value {
        return Scheduler::state_of(thread).placement();
    }

    /// What |thread| has been charged so far. Its own to read while it runs.
    static auto exec_runtime(Thread &thread) -> SchedDuration {
        return Scheduler::state_of(thread).exec_runtime();
    }

    /// The calling thread's switch counts, sampled without a preemption between them.
    static auto current_switches() -> SchedulerState::Metrics {
        arch::AutoInterruptDisabler const no_interrupts;
        return Scheduler::state_of(*Thread::Current::get()).m_metrics;
    }

    /// Gives |thread|, which has not run yet, a slice of |slice| in place of the scheduling period,
    /// and with it a request of that length under Fair.
    static auto set_slice(Thread &thread, SchedDuration const slice) -> void {
        auto &timeslice = Scheduler::state_of(thread).m_timeslice;
        timeslice.m_base = static_cast<u32>(slice.raw());
        timeslice.m_extension |= Timeslice::TIMESLICE_CUSTOM_BIT;
    }

    /// A thread's weights, and whether it is parked, read in one hold of its PI lock, under which
    /// all of them are written.
    struct Standing {
        Weight base{};
        Weight inherited{};
        Weight effective{};
        /// What it has added to the owned queue it waits in, zero if it waits in none.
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

    /// The threads waiting in the CPU's queue, from the head, the thread running there, and how
    /// many times it has switched threads.
    struct Snapshot {
        static constexpr usize CAPACITY = SchedulerTestAccess::CAPACITY;
        Thread *queued[CAPACITY]{};
        usize num_queued = 0;
        Thread *current = nullptr;
        usize switches = 0;
    };

    /// What each thread that waited in a CPU's queue was owed just before it was taken out of the
    /// queue and placed in it again, and just after.
    struct Placements {
        SchedDuration before[CAPACITY]{};
        SchedDuration after[CAPACITY]{};
        usize count = 0;
    };

    /// Where each thread that waits in a CPU's queue stands: its virtual time, and the virtual time
    /// its request ends at. A waiting thread is charged nothing, so both are what it left the CPU,
    /// or was placed, with. What it is owed moves with the thread that runs, and is as of the last
    /// time that one was charged. All zero under a discipline that keeps no virtual time.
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
        auto &queue = scheduler.m_run_queue.queue<Discipline::Normal>();
        queue.for_each([&queue, &requests](SchedulerState &ctx) -> bool {
            if (requests.count == CAPACITY) {
                return false;
            }
            requests.entries[requests.count] = {.thread = Scheduler::thread_of(ctx),
                                                .vruntime = ctx.vruntime(),
                                                .deadline = ctx.virtual_deadline(),
                                                .lag = lag_or_zero(queue, ctx)};
            requests.count += 1;
            return true;
        });
        return requests;
    }

    /// The thread running on a CPU as Fair's pick sees it: what it is owed, how much of its request
    /// is left, both in its own virtual time and as of the last time it was charged, and the weights
    /// of everything that wants to run there. |thread| is null if the CPU runs no thread that
    /// competes, or under a discipline that keeps no lag.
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
        return running_locked(scheduler, scheduler.m_run_queue.queue<Discipline::Normal>());
    }

    /// Whether the count and weight agree with the waiting and running competitors on |cpu|.
    static auto accounting_matches(CpuNum const cpu) -> bool {
        auto &scheduler = Scheduler::of(cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        auto &rq = scheduler.m_run_queue;
        usize count = 0;
        Weight total{};
        rq.queue<Discipline::Normal>().for_each([&](SchedulerState &ctx) -> bool {
            ++count;
            total += ctx.weight();
            return true;
        });
        auto &current = Scheduler::state_of(*rq.current());
        if (current.runqueue_state().is_active()) {
            ++count;
            total += current.weight();
        }
        return scheduler.num_runnable() == count && scheduler.load() == total;
    }

    static auto snapshot(CpuNum const cpu) -> Snapshot {
        auto &scheduler = Scheduler::of(cpu);
        Snapshot shot;
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        shot.switches = scheduler.m_num_switches;
        shot.current = scheduler.m_run_queue.current();
        scheduler.m_run_queue.queue<Discipline::Normal>().for_each(
            [&shot](SchedulerState &ctx) -> bool {
                if (shot.num_queued == Snapshot::CAPACITY) {
                    return false;
                }
                shot.queued[shot.num_queued] = Scheduler::thread_of(ctx);
                shot.num_queued += 1;
                return true;
            });
        return shot;
    }

    /// The threads on a CPU's queue, the one it runs counted, and the weight it counts for them.
    struct Load {
        usize num_runnable = 0;
        Weight weight{};
    };

    static auto load(CpuNum const cpu) -> Load {
        auto &scheduler = Scheduler::of(cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        return {.num_runnable = scheduler.num_runnable(), .weight = scheduler.load()};
    }

    /// How many times |cpu| has switched threads.
    static auto num_switches(CpuNum const cpu) -> usize {
        auto &scheduler = Scheduler::of(cpu);
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        return scheduler.m_num_switches;
    }

    static auto reschedule(CpuNum const cpu) -> void {
        Scheduler::reschedule_mask(CpuMask::of(cpu));
    }

    /// The local reschedule while the caller already holds |curr|'s PI lock.
    /// Thread::Current::reschedule() would only record a pending request.
    static auto reschedule(Thread *curr) -> void {
        Scheduler::reschedule(curr);
    }

    /// The number of picks on |cpu| that have left the running thread where it was.
    [[nodiscard]]
    static auto num_kept(CpuNum const cpu) -> u64 {
        return Scheduler::num_kept(cpu);
    }

    /// How many reschedules a change of profile has sent |cpu|.
    [[nodiscard]]
    static auto num_profile_reschedules(CpuNum const cpu) -> u64 {
        return Scheduler::num_profile_reschedules(cpu);
    }

    /// Takes each waiting thread of |cpu| out of the queue and places it again, one after another.
    /// Nothing runs and nothing is charged in between, so a thread is owed the same before and
    /// after. Empty under a discipline that keeps no lag.
    static auto place_waiting_again(CpuNum const cpu) -> Placements {
        auto &scheduler = Scheduler::of(cpu);
        task::RunQueueGuard guard{scheduler};
        return place_again_locked(scheduler, scheduler.m_run_queue.queue<Discipline::Normal>());
    }

  private:
    template <typename Queue>
    static auto lag_or_zero(Queue &queue, SchedulerState &ctx) -> SchedDuration {
        if constexpr (requires { queue.lag_of(ctx); }) {
            return queue.lag_of(ctx);
        } else {
            return SchedDuration{0};
        }
    }

    template <typename Queue>
    TA_REQUIRES(scheduler.get_lock())
    static auto running_locked(Scheduler &scheduler, Queue &queue) -> Running {
        Running running;
        if constexpr (requires(SchedulerState &ctx) { queue.lag_of(ctx); }) {
            auto *const thread = scheduler.m_run_queue.current();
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
        }
        return running;
    }

    template <typename Queue>
    TA_REQUIRES(scheduler.get_lock())
    static auto place_again_locked(Scheduler &scheduler, Queue &queue) -> Placements {
        Placements placements;
        if constexpr (requires(SchedulerState &ctx) { queue.lag_of(ctx); }) {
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
        }
        return placements;
    }

    TA_REQUIRES(scheduler.get_lock())
    static auto round_trip(Scheduler &scheduler, SchedulerState &ctx) -> void {
        auto *const thread = Scheduler::thread_of(ctx);
        [[maybe_unused]]
        auto const dequeued = scheduler.dequeue_thread(thread, DequeueOptions::None);
        DEBUG_ASSERT(Status::Ok == dequeued);
        [[maybe_unused]]
        auto const enqueued = scheduler.enqueue_thread(thread, EnqueueOptions::None);
        DEBUG_ASSERT(Status::Ok == enqueued);
    }
};
} // namespace ours::task

#endif // #ifndef OURS_KERNEL_TESTS_SCHEDULER_TEST_ACCESS_HPP
