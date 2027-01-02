/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Placing a thread on a scheduler goes through two layers, both under this CPU's run queue lock
// (`get_lock()`):
//
//     attach_thread / detach_thread  -- residency: which CPU owns it
//     enqueue_thread / dequeue_thread -- queueing:  where it sits inside its discipline
//
// [enqueue_thread / dequeue_thread]
//
// The queueing layer delegates insertion and removal to the thread's `ISchedule` child and updates
// the CPU runnable count once the thread actually joins or leaves the discipline's active set.
// When `dequeue_thread()` returns false (delayed dequeue of an ineligible sleeper), the entity
// remains active in the discipline and the counter stays unchanged.
//
// [attach_thread / detach_thread]
//
// The residency layer maintains `Placement`: `detach_thread` marks the thread `Migrating` and
// removes it without delay under the source lock; `attach_thread` tags arriving `Migrating`
// threads with `EnqueueOptions::Migrated`, enqueues them, and records `Placement::Queued` under
// the destination lock. No path ever holds two CPUs' run queue locks simultaneously.

#include <ours/cpu.hpp>
#include <ours/ipi_service.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/cpu_node_map.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer_queue.hpp>

#include <array>
#include <atomic>
#include <utility>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>
#include <gktl/init_hook.hpp>
#include <heap/new.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <kernel/kernel/task/sched/discipline.hpp>
#include <kernel/kernel/task/scheduler_impl.hpp>
#include <ktl/rwonce.hpp>
#include <sched_balance/steal_budget.hpp>
#include <sched_checker/count_log.hpp>
#include <sched_domain/sched_domain.hpp>

using ours::sync::SpinLock;

namespace ours::task {
using sched::BalanceMode;
using sched::DequeueOptions;
using sched::EnqueueOptions;
using sched::ISchedule;
namespace {
    // Of the context switches: those to the idle thread, and those that took the CPU from a thread
    // that would have gone on. A switch is both when that thread may not stay, by its budget or its
    // affinity, and no other is there to run.
    GKTL_COUNTER(SCHEDULE_IDLE_PAST, "schedule.idle_past");
    GKTL_COUNTER(SCHEDULE_PREEMPT_PAST, "schedule.preempt_past");
    GKTL_COUNTER(SCHEDULE_CONTEXT_SWITCHES, "schedule.context_switches");
    GKTL_COUNTER(SCHEDULE_KEPT, "schedule.kept");
    GKTL_COUNTER(SCHEDULE_YIELD_PAST, "schedule.yield_past");
    GKTL_COUNTER(SCHEDULE_STEAL_LOOKS, "schedule.steal_looks");
    GKTL_COUNTER(SCHEDULE_STEALS, "schedule.steals");
    GKTL_COUNTER(SCHEDULE_STEAL_NS, "schedule.steal_ns");
    GKTL_COUNTER_DEFINE(SCHEDULE_STEAL_MAX_NS, "schedule.steal_max_ns", Max);
    GKTL_COUNTER(SCHEDULE_PROFILE_RESCHEDULES, "schedule.profile_reschedules");
    using Transaction = kconcurrent::ChainLockTransaction;

    /// Whether |queued| may be moved to |thief|, one of the CPUs of |active|.
    ///
    /// Pre:
    ///   - The caller holds the lock of the run queue |queued| is on.
    auto is_movable(Thread const &queued, CpuNum const thief, CpuMask const &active) -> bool {
        if (!queued.is_state_ready() || queued.scheduler_state().on_cpu()) {
            return false;
        }
        return queued.scheduler_state().cpu_affinity().get_available_mask(active).test(thief);
    }

    auto wait_until_off_cpu(Thread const &thread) -> void {
        while (thread.scheduler_state().on_cpu()) {
            arch::spin_hint();
        }
    }

    FORCE_INLINE
    auto is_misplaced(Thread const &thread, CpuNum const cpu) -> bool {
        auto const hard = thread.scheduler_state().cpu_affinity().hard_mask();
        if (hard.test(cpu)) [[likely]] {
            return false;
        }
        return (hard & Scheduler::peek_active_mask()).any();
    }
} // namespace

struct Scheduler::Local {
    TA_REQUIRES(self.m_rqlock)
    [[nodiscard]]
    FORCE_INLINE
    static auto is_current_charged(Scheduler const &self) -> bool {
        return self.m_curr_started_time == self.m_clock;
    }

    TA_REQUIRES(self.get_lock())
    FORCE_INLINE
    static auto log_count(Scheduler &self) -> void {
        if (self.m_count_log != nullptr) [[unlikely]] {
            self.m_count_log->record(to_time_point(self.m_clock), self.num_runnable());
        }
    }

    FORCE_INLINE
    static auto schedule_unlocked(Scheduler &self, DisciplineKind const discipline) -> ISchedule & {
        auto *const schedule = self.m_schedules[std::to_underlying(discipline)];
        DEBUG_ASSERT(schedule != nullptr, "No scheduler for discipline[{}]",
                     std::to_underlying(discipline));
        return *schedule;
    }

    template <typename Visit>
    TA_REQUIRES(self.get_lock())
    static auto for_each_waiting(Scheduler &self, Visit &&visit) -> void {
        bool more = true;
        for (auto const discipline: DISCIPLINES_BY_RANK) {
            if (auto *const schedule = self.m_schedules[std::to_underlying(discipline)];
                schedule != nullptr && more) {
                schedule->for_each_waiting([&visit, &more](Thread &thread) -> bool {
                    more = visit(thread);
                    return more;
                });
            }
        }
    }

    template <auto Option = IrqSave, typename F>
    static auto with_target_rq(Thread *thread, CpuNum const first, F f) -> CpuNum {
        for (auto cpu = first;; cpu = select_cpu_for(*thread, UnparkOptions::None)) {
            auto &self = of(cpu);
            self.m_canary.verify<Scheduler>();

            Guard guard{self.get_lock(), Option};
            self.update_runtime();
            // Refused only while some active CPU can run the thread, which the retry then names.
            if (self.is_state_active() ||
                !thread->scheduler_state().cpu_affinity().hard_intersects(peek_active_mask())) {
                f(self);
                return cpu;
            }
        }
    }

    TA_REQUIRES(target.get_pi_lock())
    static auto reprofile_thread(Thread &target, sched::PiUpdate update) -> void {
        auto &context = target.scheduler_state();

        auto resched_cpu = INVALID_CPU_NUM;
        Impl::with_thread_rq(target, [&](Scheduler &scheduler) {
            scheduler.get_lock().assert_held();

            update.at = scheduler.m_clock;
            update.was_active = context.m_runqueue_state.is_active();
            update.old_ep = context.m_profile.effective;

            auto const recompute = [&] {
                context.recompute_profile();
                auto const new_kind = context.m_profile.effective.discipline;
                sched::for_each_affected(update.old_ep.discipline, new_kind,
                                         [&](sched::Discipline const &discipline) {
                                             discipline.update_thread_pi(target, update);
                                         });
            };

            if (!update.was_active) {
                recompute();
                return;
            }

            Impl::assert_thread_in_scheduler(scheduler, &target);

            // with_thread_rq() already charged the running thread at old_ep before any profile
            // mutation.
            [[maybe_unused]]
            auto const dequeued = scheduler.dequeue_thread(&target, DequeueOptions::Save);
            DEBUG_ASSERT(dequeued);

            recompute();

            if (update.old_ep.discipline != context.m_profile.effective.discipline) {
                Impl::schedule_of(scheduler, update.old_ep.discipline).switched_from(target);
            }

            scheduler.enqueue_thread(&target, EnqueueOptions::Restore);

            // A blocking thread relinquishes the CPU on its own without requesting preemption.
            if (target.is_state_runnable() &&
                scheduler.check_profile_preempt(target, update.old_ep)) {
                resched_cpu = scheduler.m_which_cpu;
            }
        });

        if (resched_cpu != INVALID_CPU_NUM) {
            SCHEDULE_PROFILE_RESCHEDULES.add(resched_cpu, 1);
            Impl::reschedule_mask(CpuMask::of(resched_cpu));
        }
    }
};

auto sched::ISchedule::Puller::note_look() -> void {
    if (!m_looked) {
        m_looked = true;
        m_look_start = time::SteadyClock::now();
        SCHEDULE_STEAL_LOOKS.add(m_thief, 1);
    }
}

auto sched::ISchedule::Puller::pull_from(CpuNum const victim_cpu, SelectFn const &select)
    -> ustl::Option<usize> {
    auto &thief = Scheduler::of(m_thief);
    thief.m_canary.verify<Scheduler>();
    DEBUG_ASSERT(Thread::Current::preemption_state().is_held_off_by_scope(),
                 "Scheduler::balance() holds preemption off for every pull");

    std::array<Thread *, sched_balance::MAX_BATCH> batch{};
    usize count = 0;
    {
        auto &victim = Scheduler::of(victim_cpu);
        Guard guard{victim.get_lock(), IrqSave};
        victim.update_runtime();
        if (!victim.is_state_active()) {
            return ustl::none();
        }

        auto const active_mask = Scheduler::peek_active_mask();
        auto const thief_cpu = m_thief;
        IsMovableFn const movable = [thief_cpu, active_mask](Thread const &queued) -> bool {
            return is_movable(queued, thief_cpu, active_mask);
        };

        count = select(Scheduler::Impl::schedule_of(victim, m_discipline), movable, batch);
        DEBUG_ASSERT(count <= batch.size());
        for (usize i = 0; i < count; ++i) {
            victim.detach_thread(batch[i]);
        }
    }
    if (count == 0) {
        return ustl::none();
    }

    bool queued_on_thief = false;
    {
        Guard guard{thief.get_lock(), IrqSave};
        thief.update_runtime();
        if (thief.is_state_active()) {
            for (usize i = 0; i < count; ++i) {
                thief.attach_thread(batch[i], EnqueueOptions::None);
                Scheduler::Impl::schedule_of(thief, batch[i]->scheduler_state().discipline())
                    .on_thread_migrated(*batch[i], m_thief);
            }
            queued_on_thief = true;
        }
    }

    if (!queued_on_thief) {
        CpuMask moved_to;
        for (usize i = 0; i < count; ++i) {
            Scheduler::finish_migration(batch[i], moved_to);
        }
        Scheduler::Impl::reschedule_mask(moved_to);
        return ustl::Option<usize>(usize{0});
    }

    if (m_thief != mm::CpuLocal::current_cpu()) {
        Scheduler::Impl::reschedule_mask(CpuMask::of(m_thief));
    }
    return ustl::Option<usize>(count);
}

auto Scheduler::waiter_for(CpuNum const thief) -> ustl::Option<Waiter> {
    m_canary.verify<Self>();

    Guard guard{get_lock(), IrqSave};
    if (!is_state_active()) {
        return ustl::NONE;
    }
    // One object to capture: the walk's callback holds no more than three pointers' worth.
    struct {
        CpuNum thief;
        CpuMask active;
        usize num_left;
        ustl::Option<Thread &> found;
    } walk{thief, peek_active_mask(), sched_balance::MAX_SCAN, ustl::NONE};
    m_fair.for_each_waiting([&walk](Thread &queued) -> bool {
        if (is_movable(queued, walk.thief, walk.active)) {
            walk.found = ustl::Option<Thread &>{queued};
            return false;
        }
        walk.num_left -= 1;
        return walk.num_left > 0;
    });
    if (walk.found.is_none()) {
        return ustl::NONE;
    }
    return Waiter{walk.found->m_name, num_runnable()};
}

auto Scheduler::trampoline_handoff() -> void {
    auto &self = current();
    self.m_canary.verify<Self>();

    // Completing the switch may wake a thread that should run before this one. As the scope ends,
    // with interrupts on, that request is taken; a thread resumed in reschedule_common() takes it
    // in Thread::Current, which called that.
    AutoPreemptDisabler const no_preemption;

    // Complete the switch before interrupts are enabled: the outgoing thread keeps on_cpu set
    // until complete_context_switch(), and an earlier interrupt could wake it and deadlock waiting.
    Self::complete_context_switch();

    // x86_switch_context() does not carry RFLAGS into a fresh stack frame, so enable IRQs here.
    arch::local_irq_enable();
}

auto Scheduler::select_cpu_for(Thread &thread, UnparkOptions const options) -> CpuNum {
    auto const prev_cpu = thread.is_state_initial() ? mm::CpuLocal::current_cpu()
                                                    : thread.scheduler_state().curr_cpu();
    return Local::schedule_unlocked(of(prev_cpu), thread.scheduler_state().discipline())
        .select_thread_cpu(thread, prev_cpu, options);
}

auto Scheduler::on_thread_init(Thread *thread, [[maybe_unused]] BaseProfile const &profile,
                               CpuNum target_cpu) -> void {
    auto &context = thread->scheduler_state();

    Guard thread_guard{thread->get_pi_lock(), IrqSave};

    // Install affinity before select_cpu_for() filters candidates through it.
    if (INVALID_CPU_NUM == target_cpu) {
        // Track online_mask_live() dynamically so threads spawned on the boot CPU before AP
        // bring-up are not frozen to CPU 0.
        context.m_affinity.set_affinity_hard_shared(Cpu::online_mask_live());
        target_cpu = select_cpu_for(*thread, UnparkOptions::Initial);
    } else {
        context.m_affinity.set_affinity_hard(CpuMask::of(target_cpu));
    }

    auto &self = of(target_cpu);
    self.m_canary.verify<Self>();
    Guard rq_guard{self.get_lock(), sync::NoIrqSave};
    Impl::schedule_of(self, context.discipline()).on_thread_init(*thread);
}

auto Scheduler::init_first_thread(Thread *thread, CpuNum cpunum) -> void {
    DEBUG_ASSERT(thread);

    auto &self = of(cpunum);
    self.m_canary.verify<Self>();

    auto &context = thread->scheduler_state();
    Guard thread_guard{thread->get_pi_lock(), IrqSave};
    Guard rq_guard{self.get_lock(), sync::NoIrqSave};

    context.m_affinity.set_affinity_hard(CpuMask::of(cpunum));
    context.m_placement.mark_running(cpunum);
    context.m_on_cpu.store(true, std::memory_order_relaxed);
    context.m_last_cpu = cpunum;

    self.m_curr_thread = thread;
    self.m_curr_started_time = self.update_clock();
    if (thread->is_idle_thread()) {
        self.m_idle_thread = thread;
    }
}

auto Scheduler::on_thread_dead(Thread *thread) -> void {
    DEBUG_ASSERT(thread);
    // An exit tells who frees the thread while it is still on its stack, ahead of its last switch.
    wait_until_off_cpu(*thread);
    auto &context = thread->scheduler_state();
    DEBUG_ASSERT(context.placement().state == Placement::State::OffQueue);

    auto &self = of(context.curr_cpu());
    self.m_canary.verify<Self>();
    Guard rq_guard{self.get_lock(), IrqSave};
    Impl::schedule_of(self, context.discipline()).on_thread_dead(*thread);
}

auto Scheduler::place_woken_thread(Thread *thread, UnparkOptions const options, CpuMask &pending)
    -> CpuNum {
    wait_until_off_cpu(*thread);
    auto const first = select_cpu_for(*thread, options);
    return Local::with_target_rq<sync::NoIrqSave>(
        thread, first, [thread, &pending](Scheduler &target) {
            target.get_lock().assert_held();
            thread->get_pi_lock().assert_held();
            DEBUG_ASSERT(thread != target.m_curr_thread);
            DEBUG_ASSERT(thread->is_state_wakeable());

            thread->set_state_ready();
            target.attach_thread(thread, EnqueueOptions::WakeUp);
            thread->scheduler_state().m_wake_cpu = target.m_which_cpu;

            auto const preempt = target.check_unpark_preempt(*thread);
            if (preempt) {
                pending.set(target.m_which_cpu);
            }
            pending |= Impl::schedule_of(target, thread->scheduler_state().discipline())
                           .on_thread_unpark(*target.m_curr_thread, *thread, preempt, pending);
        });
}

auto Scheduler::unpark_thread(Thread *thread, UnparkOptions const options) -> CpuNum {
    DEBUG_ASSERT(thread != Thread::Current::get());
    CpuMask pending;
    auto const target_cpu = place_woken_thread(thread, options, pending);
    Impl::reschedule_mask(pending);
    return target_cpu;
}

auto Scheduler::unpark_thread(Thread::UnparkList threads, UnparkOptions const options) -> void {
    AutoEagerReschedDisabler const until_all_are_queued;
    CpuMask pending;
    while (!threads.empty()) {
        auto *const thread = &threads.front().value();
        threads.pop_front();
        thread->m_canary.verify<Thread>();

        Guard const thread_guard{thread->get_pi_lock(), IrqSave};
        thread->waiter_state().end_wait(thread);
        place_woken_thread(thread, options, pending);
    }
    Impl::reschedule_mask(pending);
}

auto Scheduler::Impl::reschedule_mask(CpuMask const &mask) -> void {
    if (mask.none()) {
        return;
    }

    auto *const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Thread>();
    auto &preemption_state = current_thread->preemption_state();
    auto const cpu = mm::CpuLocal::current_cpu();
    auto remote = mask;
    remote.set(cpu, false);
    if (remote.any()) {
        preemption_state.request_remote(remote);
    }
    if (mask.test(cpu)) {
        // The caller holds PI locks or is in an interrupt handler, so this CPU switches when
        // preemption comes back on, and only that makes sure that it does.
        DEBUG_ASSERT(preemption_state.is_held_off_by_scope(),
                     "a reschedule is asked for with nothing ahead that would carry it out");
        RescheduleRequest::raise();
    }
}

CPU_LOCAL_OBJECT(Scheduler, Scheduler::PER_CPU, cpu);

INIT_CODE
Scheduler::Scheduler(CpuNum const cpunum)
    : m_which_cpu(cpunum) {
    m_fair.init(cpunum);
    m_deadline.init(cpunum);
}

auto Scheduler::balance(BalanceMode const mode, CpuMask const &victims) -> usize {
    m_canary.verify<Self>();
    if (!is_state_active()) {
        return 0;
    }

    AutoPreemptDisabler const no_preemption;
    bool looked = false;
    TimePoint<> look_start{};
    usize total_pulled = 0;

    for (auto const discipline: DISCIPLINES_BY_RANK) {
        if (auto *const schedule = m_schedules[std::to_underlying(discipline)];
            schedule != nullptr) {
            ISchedule::Puller puller{m_which_cpu, discipline, victims, looked, look_start};
            auto const pulled = schedule->balance(mode, puller);
            total_pulled += pulled;
            if (pulled > 0 && mode == BalanceMode::Idle) {
                break;
            }
        }
    }

    if (looked) {
        auto const ns =
            static_cast<isize>(Nanoseconds(time::SteadyClock::now() - look_start).count());
        SCHEDULE_STEAL_NS.add(m_which_cpu, ns);
        SCHEDULE_STEAL_MAX_NS.max(m_which_cpu, ns);
        if (total_pulled > 0) {
            SCHEDULE_STEALS.add(m_which_cpu, static_cast<isize>(total_pulled));
        }
    }
    return total_pulled;
}

auto Scheduler::Impl::assert_thread_in_scheduler(Scheduler &self, Thread *thread) -> void {
    [[maybe_unused]]
    auto &ctx = thread->scheduler_state();

    DEBUG_ASSERT(ctx.curr_cpu() == self.m_which_cpu);
}

auto Scheduler::set_state(State state, bool on) -> void {
    auto &word = STATES[usize(state)];
    auto expected = word.load(std::memory_order_relaxed);
    for (;;) {
        auto desired = expected;
        desired.set(m_which_cpu, on);
        if (word.compare_exchange_weak(expected, desired, std::memory_order_relaxed,
                                       std::memory_order_relaxed)) {
            return;
        }
    }
}

auto Scheduler::set_cpu_affinity(Thread *thread, CpuMask const &affinity, CpuAffinity::Kind kind)
    -> void {
    DEBUG_ASSERT(CpuAffinity::Kind::Soft == kind || CpuAffinity::Kind::Hard == kind);

    {
        Guard const guard{thread->get_pi_lock(), IrqSaveAndPreemptDisable};

        auto &so = thread->scheduler_state();
        switch (kind) {
            using enum CpuAffinity::Kind;
            case Hard:
                so.m_affinity.set_affinity_hard(affinity);
                break;
            case Soft:
                so.m_affinity.set_affinity_soft(affinity);
                break;
        }
        enforce_affinity(thread);
    }

    if (thread == Thread::Current::get() && is_misplaced(*thread, mm::CpuLocal::current_cpu())) {
        Thread::Current::reschedule();
    }
}

auto Scheduler::enforce_affinity(Thread *thread) -> void {
    if (!thread->is_state_runnable()) {
        return;
    }

    bool was_queued = false;
    auto running_on = INVALID_CPU_NUM;
    CpuMask pending;
    Impl::with_thread_rq(*thread, [thread, &was_queued, &running_on, &pending](Scheduler &from) {
        from.get_lock().assert_held();
        auto const here = from.m_which_cpu;
        auto &state = thread->scheduler_state();
        if (!is_misplaced(*thread, here)) {
            if (state.placement().state == Placement::State::Queued) {
                pending |=
                    Impl::schedule_of(from, state.discipline()).on_thread_affinity_changed(*thread);
            }
            return;
        }
        if (state.placement().state == Placement::State::Queued &&
            state.runqueue_state().is_active()) {
            wait_until_off_cpu(*thread);
            from.detach_thread(thread);
            was_queued = true;
        } else {
            running_on = here;
        }
    });

    if (was_queued) {
        finish_migration(thread, pending);
    } else if (running_on != INVALID_CPU_NUM) {
        pending.set(running_on);
    }
    Impl::reschedule_mask(pending);
}

auto Scheduler::kick_thread(Thread &thread) -> void {
    auto cpu = INVALID_CPU_NUM;
    Impl::with_thread_rq(thread, [&thread, &cpu](Scheduler &) {
        if (thread.is_state_running()) {
            cpu = thread.curr_cpu();
        }
    });
    if (cpu != INVALID_CPU_NUM && cpu != mm::CpuLocal::current_cpu()) {
        IpiService::send_event(cpu, IpiEvent::Interrupt);
    }
}

auto Scheduler::drain_migrations() -> void {
    DEBUG_ASSERT(arch::irqs_disabled() && m_which_cpu == mm::CpuLocal::current_cpu(),
                 "drain_migrations() must run on owning CPU with interrupts off");
    Thread::MigratingList migrating_threads;
    m_migrating_threads.swap(migrating_threads);

    CpuMask pending;
    while (!migrating_threads.empty()) {
        auto *const thread = &migrating_threads.front().value();
        migrating_threads.pop_front();
        finish_migration(thread, pending);
    }
    Impl::reschedule_mask(pending);
}

auto Scheduler::finish_migration(Thread *thread, CpuMask &pending) -> void {
    auto const first = select_cpu_for(*thread, UnparkOptions::None);
    Local::with_target_rq(thread, first, [thread, &pending](Scheduler &target) {
        target.get_lock().assert_held();
        DEBUG_ASSERT(thread->scheduler_state().placement().state == Placement::State::Migrating);
        target.attach_thread(thread, EnqueueOptions::None);
        Impl::schedule_of(target, thread->scheduler_state().discipline())
            .on_thread_migrated(*thread, target.m_which_cpu);
        if (target.check_unpark_preempt(*thread)) {
            pending.set(target.m_which_cpu);
        }
    });
}

FORCE_INLINE
auto Scheduler::put_prev_thread(Thread *prev, bool const is_blocking) -> void {
    DEBUG_ASSERT(prev == m_curr_thread);

    auto &ctx = prev->scheduler_state();
    if (prev == m_idle_thread) {
        set_state(State::Idling, false);
        if (!is_blocking) {
            prev->set_state_ready();
        }
        ctx.m_last_cpu = m_which_cpu;
        ctx.m_placement.mark_off_queue();
        return;
    }

    if (!is_blocking) {
        prev->set_state_ready();
    }

    ctx.m_last_cpu = m_which_cpu;

    Impl::schedule_of(*this, ctx.discipline()).put_prev_thread(*prev);

    if (ctx.m_placement.load().state != Placement::State::Migrating) {
        if (ctx.runqueue_state().is_active()) {
            ctx.m_placement.mark_queued(m_which_cpu);
        } else {
            ctx.m_placement.mark_off_queue();
        }
    }
}

FORCE_INLINE
auto Scheduler::arm_preemption_deadline(Thread const *const next) -> void {
    DEBUG_ASSERT(m_which_cpu == mm::CpuLocal::current_cpu());

    auto const is_idle = (next == m_idle_thread);
    auto const stop_after = next->scheduler_state().discipline();
    auto earliest = INFINITE_TIME;

    for (auto const discipline: DISCIPLINES_BY_RANK) {
        if (auto *const schedule = m_schedules[std::to_underlying(discipline)];
            schedule != nullptr) {
            if (auto const event = schedule->next_event(m_clock)) {
                auto const at = to_time_point(*event);
                if (at < earliest) {
                    earliest = at;
                }
            }
        }
        if (!is_idle && discipline == stop_after) {
            break;
        }
    }

    time::TimerQueue::get().set_preemption_deadline(earliest, to_time_point(m_clock));
}

FORCE_INLINE
auto Scheduler::account_enqueue(EnqueueOptions const options) -> void {
    m_num_runnable.store(num_runnable() + 1, std::memory_order_relaxed);
    // Save and Restore take a thread off and put it back under one hold of the lock, so the CPU
    // never held one fewer: a watch is told of neither half.
    if (!(options & EnqueueOptions::Restore)) {
        Local::log_count(*this);
    }
}

FORCE_INLINE
auto Scheduler::account_dequeue(DequeueOptions const options) -> void {
    auto const count = num_runnable();
    DEBUG_ASSERT(count > 0, "Dequeueing from empty runqueue on CPU[{}]", m_which_cpu);
    m_num_runnable.store(count - 1, std::memory_order_relaxed);
    if (!(options & DequeueOptions::Save)) {
        Local::log_count(*this);
    }
}

auto Scheduler::watch_count(sched_checker::CountLog &log) -> ustl::Option<CountWatch> {
    m_canary.verify<Self>();

    Guard guard{get_lock(), IrqSave};
    if (m_count_log != nullptr) {
        return ustl::NONE;
    }
    // Under the lock, so no change falls between the count the log begins with and its first entry.
    log = sched_checker::CountLog{num_runnable()};
    m_count_log = &log;
    return CountWatch{*this};
}

Scheduler::CountWatch::~CountWatch() {
    if (m_scheduler == nullptr) {
        return;
    }
    // Under the lock, so that once this returns no CPU is still writing the log.
    Guard guard{m_scheduler->get_lock(), IrqSave};
    m_scheduler->m_count_log = nullptr;
}

auto Scheduler::set_next_thread(Thread *next) -> void {
    auto &ctx = next->scheduler_state();
    if (next == m_idle_thread) {
        set_state(State::Idling, true);
        next->set_state_running();
        ctx.m_placement.mark_running(m_which_cpu);
        ctx.m_on_cpu.store(true, std::memory_order_relaxed);
        return;
    }

    next->set_state_running();
    ctx.m_placement.mark_running(m_which_cpu);
    ctx.m_on_cpu.store(true, std::memory_order_relaxed);

    Impl::schedule_of(*this, ctx.discipline()).set_next_thread(*next);
}

auto Scheduler::prepare_next_thread(Thread *curr, Mode const mode) -> Thread * {
    auto const is_blocking = mode == Mode::Block;
    auto *const next = pick_next_thread(curr, is_blocking);
    DEBUG_ASSERT(next == curr || !next->scheduler_state().on_cpu(), "picked a running thread");

    // When |curr| keeps the CPU outside a Yield or Block, avoid put_prev/set_next churn and only
    // refresh the timer horizon.
    if (next == curr && !is_blocking && mode != Mode::Yield) {
        SCHEDULE_KEPT.add(1);
    } else {
        put_prev_thread(curr, is_blocking);
        set_next_thread(next);
    }
    arm_preemption_deadline(next);
    return next;
}

auto Scheduler::pick_next_thread(Thread *curr, bool const is_blocking) -> Thread * {
    // A pending CPU power transition carried out by IdlePowerThread supersedes runnable threads
    // without consuming any discipline's directed-yield nomination.
    if (IdlePowerThread::Current::get().has_pending_transition()) [[unlikely]] {
        return m_idle_thread;
    }

    for (auto const discipline: DISCIPLINES_BY_RANK) {
        if (auto *const schedule = m_schedules[std::to_underlying(discipline)];
            schedule != nullptr) {
            if (auto *const next = schedule->pick_thread(*curr); next != nullptr) {
                return next;
            }
        }
    }

    if (!is_blocking && curr->scheduler_state().placement().state != Placement::State::Migrating) {
        return curr;
    }

    return m_idle_thread;
}

auto Scheduler::complete_context_switch() -> void {
    Self &self = current();

    auto *const prev_thread = std::exchange(self.m_prev_thread, nullptr);
    // Clear on_cpu before taking any lock so remote CPUs spinning in wait_until_off_cpu() make
    // forward progress without deadlock. The last touch of |prev_thread|: it may run elsewhere or
    // be freed from here on.
    prev_thread->scheduler_state().m_on_cpu.store(false, std::memory_order_release);

    if (!self.m_migrating_threads.empty()) [[unlikely]] {
        self.drain_migrations();
    }
}

auto Scheduler::switch_context(Thread *curr, Thread *next) -> void {
    m_prev_thread = curr;
    m_curr_thread = next;

    if (auto *const prev_aspace = curr->aspace(), *const next_aspace = next->aspace();
        prev_aspace != next_aspace) {
        mm::VmAspace::switch_aspace(prev_aspace, next_aspace);
    }

    get_lock().release();
    Thread::switch_thread(curr, next);

    Self::complete_context_switch();
}

auto Scheduler::update_runtime() -> void {
    update_clock();

    auto *const curr = m_curr_thread;
    if (curr == nullptr) [[unlikely]] {
        return;
    }

    auto const elapsed = charge_current();
    auto &ctx = curr->scheduler_state();
    ctx.m_exec_runtime += elapsed;

    if (curr != m_idle_thread) {
        if (Impl::schedule_of(*this, ctx.discipline()).update_thread(*curr, elapsed)) {
            request_reschedule();
        }
    }
}

/// Under the run queue lock, whether the charge came from this CPU or another: the asked CPU only
/// notes the request in its interrupt, and takes the lock afterwards.
auto Scheduler::request_reschedule() -> void {
    if (m_which_cpu == mm::CpuLocal::current_cpu()) {
        RescheduleRequest::raise();
    } else {
        Thread::Current::preemption_state().request_remote(CpuMask::of(m_which_cpu));
    }
}

auto Scheduler::reschedule_common(Thread *curr, Mode mode) -> void {
    DEBUG_ASSERT(arch::irqs_disabled(), "Enter {} with IRQ enabled", __func__);
    DEBUG_ASSERT(curr->preemption_state().preemption_disabled_count() != 0,
                 "Enter {}() with preempt enabled", __func__);
    DEBUG_ASSERT(m_which_cpu == mm::CpuLocal::current_cpu(), "Invoke {}() on mismatched CPU[{}]",
                 __func__, mm::CpuLocal::current_cpu());
    DEBUG_ASSERT(curr == m_curr_thread);

    Impl::assert_thread_in_scheduler(*this, curr);

    auto const is_blocking = mode == Mode::Block;
    DEBUG_ASSERT(is_blocking == !curr->is_state_running(),
                 "thread {} is {}blocking and came in as if not", curr->name(),
                 is_blocking ? "" : "not ");
    DEBUG_ASSERT(Transaction::active() == nullptr,
                 "thread {} switches inside a chain lock transaction", curr->name());

    Guard guard{get_lock(), sync::NoIrqSave};
    update_runtime();

    curr->preemption_state().flush_pending_remote();

    if (Mode::Yield == mode) {
        Impl::schedule_of(*this, curr->scheduler_state().discipline()).yield_thread(*curr);
    } else if (is_blocking) {
        auto _ = dequeue_thread(curr, DequeueOptions::Sleep);
    }

    // Detach an affinity-excluded running thread onto m_migrating_threads so
    // complete_context_switch() re-places it once off its stack.
    if (!is_blocking && curr != m_idle_thread && is_misplaced(*curr, m_which_cpu)) [[unlikely]] {
        detach_thread(curr);
        DEBUG_ASSERT(arch::irqs_disabled() && m_which_cpu == mm::CpuLocal::current_cpu());
        m_migrating_threads.push_back(*curr);
    }

    auto const next = prepare_next_thread(curr, mode);

    // Answered by this pick. Interrupts are off and the lock is held, so none was raised since.
    RescheduleRequest::clear();

    if (next == curr) [[unlikely]] {
        return;
    }

    curr->scheduler_state().record_context_switch(is_blocking);
    SCHEDULE_CONTEXT_SWITCHES.add(1);
    if (next == m_idle_thread) {
        SCHEDULE_IDLE_PAST.add(1);
    }
    if (mode == Mode::Preempt && curr != m_idle_thread) {
        SCHEDULE_PREEMPT_PAST.add(1);
    }

    guard.unguard();

    switch_context(curr, next);
}

auto Scheduler::enqueue_thread(Thread *thread, EnqueueOptions const options) -> void {
    m_canary.verify<Self>();
    DEBUG_ASSERT(Local::is_current_charged(*this));

    auto &so = thread->scheduler_state();
    DEBUG_ASSERT(!so.runqueue_state().is_active(), "Enqueueing thread {} again on CPU[{}]",
                 thread->name(), m_which_cpu);
    Impl::schedule_of(*this, so.discipline()).enqueue_thread(*thread, options);
    account_enqueue(options);
}

auto Scheduler::dequeue_thread(Thread *thread, DequeueOptions const options) -> bool {
    m_canary.verify<Self>();
    DEBUG_ASSERT(Local::is_current_charged(*this));

    auto &so = thread->scheduler_state();
    DEBUG_ASSERT(so.runqueue_state().is_active(),
                 "Dequeueing thread {} that is not active on CPU[{}]", thread->name(), m_which_cpu);
    if (!Impl::schedule_of(*this, so.discipline()).dequeue_thread(*thread, options)) {
        return false;
    }

    account_dequeue(options);
    return true;
}

auto Scheduler::attach_thread(Thread *thread, EnqueueOptions options) -> void {
    DEBUG_ASSERT(thread);

    m_canary.verify<Self>();

    auto &placement = thread->scheduler_state().m_placement;
    if (placement.load().state == Placement::State::Migrating) {
        options |= EnqueueOptions::Migrated;
    }

    enqueue_thread(thread, options);
    placement.mark_queued(m_which_cpu);
}

auto Scheduler::detach_thread(Thread *thread) -> void {
    DEBUG_ASSERT(thread->is_state_runnable());

    m_canary.verify<Self>();

    thread->scheduler_state().m_placement.mark_migrating();

    [[maybe_unused]]
    auto const removed = dequeue_thread(thread, DequeueOptions::None);
    DEBUG_ASSERT(removed, "a dequeue for a migration was delayed");
}

auto Scheduler::park_thread(Thread *curr) -> void {
    auto &self = current();
    self.m_canary.verify<Self>();

    DEBUG_ASSERT(self.m_which_cpu == mm::CpuLocal::current_cpu());
    DEBUG_ASSERT(curr == self.m_curr_thread);
    DEBUG_ASSERT(curr->is_state_parked() || curr->is_state_sleeping() ||
                 curr->is_state_suspended() || curr->is_state_dead());

    self.reschedule_common(curr, Mode::Block);
}

FORCE_INLINE
auto Scheduler::check_unpark_preempt(Thread &thread) -> bool {
    auto *const curr = m_curr_thread;
    auto const theirs = curr->scheduler_state().discipline();
    auto const ours = thread.scheduler_state().discipline();
    if (curr->is_idle_thread() || outranks(ours, theirs)) {
        return true;
    }
    if (outranks(theirs, ours)) {
        return false;
    }
    if constexpr (!SCHED_UNPARK_PREEMPT) {
        return true;
    }
    return Impl::schedule_of(*this, ours).unpark_preempt(*curr, thread);
}

auto Scheduler::check_profile_preempt(Thread &thread, EffectiveProfile const &old_ep) -> bool {
    auto *const curr = m_curr_thread;
    auto const curr_disci = curr->scheduler_state().discipline();
    auto const target_disci = thread.scheduler_state().discipline();

    if (old_ep.discipline != target_disci) {
        if (&thread == curr || curr->is_idle_thread() || outranks(target_disci, curr_disci)) {
            return true;
        }
        if (outranks(curr_disci, target_disci)) {
            return false;
        }
        return Impl::schedule_of(*this, target_disci).switched_to(*curr, thread);
    }

    if (curr->is_idle_thread() || outranks(target_disci, curr_disci)) {
        return true;
    }
    if (outranks(curr_disci, target_disci)) {
        return false;
    }
    return Impl::schedule_of(*this, target_disci).profile_changed(*curr, thread, old_ep);
}

auto Scheduler::deactivate() -> void {
    DEBUG_ASSERT(arch::irqs_disabled());
    auto &self = current();
    self.m_canary.verify<Self>();
    DEBUG_ASSERT(self.m_curr_thread == self.m_idle_thread,
                 "a CPU is taken offline by its idle thread");

    {
        Guard guard{self.get_lock(), sync::NoIrqSave};
        self.set_state(State::Active, false);
        for (auto *const schedule: self.m_schedules) {
            if (schedule != nullptr) {
                schedule->on_cpu_offline();
            }
        }
    }

    CpuMask moved_to;
    for (;;) {
        Thread *thread = nullptr;
        {
            Guard guard{self.get_lock(), sync::NoIrqSave};
            self.update_runtime();
            Local::for_each_waiting(self, [&thread](Thread &queued) {
                if (!queued.scheduler_state().cpu_affinity().hard_intersects(peek_active_mask())) {
                    return true;
                }
                thread = &queued;
                return false;
            });
            if (thread == nullptr) {
                break;
            }
            DEBUG_ASSERT(!thread->scheduler_state().on_cpu());
            self.detach_thread(thread);
        }
        finish_migration(thread, moved_to);
    }
    Impl::reschedule_mask(moved_to);
}

auto Scheduler::num_switches(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_CONTEXT_SWITCHES.get(cpu));
}

auto Scheduler::num_steal_looks(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEAL_LOOKS.get(cpu));
}

auto Scheduler::num_steals(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEALS.get(cpu));
}

auto Scheduler::steal_nanoseconds(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEAL_NS.get(cpu));
}

auto Scheduler::longest_steal_nanoseconds(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEAL_MAX_NS.get(cpu));
}

auto Scheduler::Impl::num_kept(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_KEPT.get(cpu));
}

auto Scheduler::Impl::num_profile_reschedules(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_PROFILE_RESCHEDULES.get(cpu));
}

auto Scheduler::thread_base_profile_changed(Thread &target) -> void {
    Local::reprofile_thread(target, sched::PiUpdate{.kind = sched::PiUpdate::Kind::BaseChanged});
}

auto Scheduler::upstream_thread_base_profile_changed(Thread const &upstream, Thread &target)
    -> void {
    DEBUG_ASSERT(&upstream != &target);
    Local::reprofile_thread(target, sched::PiUpdate{
                                        .kind = sched::PiUpdate::Kind::UpstreamChanged,
                                        .upstream = &upstream,
                                    });
}

auto Scheduler::pi_edge_joined(Thread &target, Thread const *const upstream,
                               SchedTime const hint_finish) -> void {
    if (upstream != nullptr) {
        DEBUG_ASSERT(upstream != &target);
        bool const target_is_sink = !target.waiter_state().is_queued_owned();
        // Charge the contending running thread on its own CPU before lending its remaining slice
        // to a remote CPU sink.
        if (target_is_sink && upstream == Thread::Current::get() &&
            sched::Discipline::of(upstream->scheduler_state().discipline())
                .charges_before_lending() &&
            upstream->scheduler_state().curr_cpu() != target.scheduler_state().curr_cpu()) {
            auto &here = Scheduler::current();
            Guard const guard{here.get_lock(), IrqSave};
            here.update_runtime();
        }
    }
    Local::reprofile_thread(target, sched::PiUpdate{
                                        .kind = sched::PiUpdate::Kind::Joined,
                                        .upstream = upstream,
                                        .hint_finish = hint_finish,
                                    });
}

auto Scheduler::pi_edge_split(Thread &target, Thread *const upstream) -> void {
    if (upstream != nullptr) {
        DEBUG_ASSERT(upstream != &target);
    }
    Local::reprofile_thread(target, sched::PiUpdate{
                                        .kind = sched::PiUpdate::Kind::Split,
                                        .split_upstream = upstream,
                                    });
}

auto Scheduler::reactivate() -> void {
    DEBUG_ASSERT(arch::irqs_disabled());
    auto &self = current();
    Guard guard{self.get_lock(), sync::NoIrqSave};
    self.set_state(State::Active, true);
    for (auto *const schedule: self.m_schedules) {
        if (schedule != nullptr) {
            schedule->on_cpu_online();
        }
    }
}

auto Scheduler::preempt(Thread *curr) -> void {
    auto &self = current();
    self.m_canary.verify<Self>();
    DEBUG_ASSERT(curr == self.m_curr_thread);

    if (curr != self.m_idle_thread) {
        auto _ = self.balance(BalanceMode::Periodic);
    }
    return self.reschedule_common(curr, Mode::Preempt);
}

auto Scheduler::reschedule(Thread *curr) -> void {
    auto &self = current();
    self.m_canary.verify<Self>();
    DEBUG_ASSERT(curr == self.m_curr_thread);

    return self.reschedule_common(curr, Mode::Regular);
}

auto Scheduler::yield_thread(Thread *curr) -> void {
    auto &self = current();
    self.m_canary.verify<Self>();

    DEBUG_ASSERT(curr == self.m_curr_thread);

    self.reschedule_common(curr, Mode::Yield);
}

auto Scheduler::yield_to_thread(Thread *curr, Thread *next) -> Status {
    auto &self = current();
    self.m_canary.verify<Self>();

    DEBUG_ASSERT(curr == self.m_curr_thread);

    auto &curr_so = curr->scheduler_state();
    auto &next_so = next->scheduler_state();

    Status yielded = Status::BadState;
    {
        Guard guard{self.get_lock(), sync::NoIrqSave};
        self.update_runtime();
        DEBUG_ASSERT(Local::is_current_charged(self));

        auto const at = next_so.placement();
        auto const queued_here = at.state == Placement::State::Queued &&
                                 at.cpu == self.m_which_cpu &&
                                 next_so.runqueue_state().is_active() && next->is_state_ready();
        if (queued_here && curr_so.discipline() == next_so.discipline()) {
            yielded = Impl::schedule_of(self, curr_so.discipline()).yield_to_thread(*curr, *next)
                          ? Status::Ok
                          : Status::NotSupported;
        }

        if (Status::Ok == yielded) {
            SCHEDULE_YIELD_PAST.add(1);
        }
    }

    if (Status::Ok == yielded) {
        self.reschedule_common(curr, Mode::Regular);
    }

    return yielded;
}

auto Scheduler::on_preemption_deadline() -> void {
    RescheduleRequest::raise();
}

auto Timeslice::evaluate() -> bool {
    return false;
}

namespace {
    constinit sched_domain::TopologyStorage TOPOLOGY{};

    auto build_all_domains() -> void {
        auto const &possible = Cpu::possible_mask();
        DEBUG_ASSERT(possible.any(), "the table is built before the possible CPUs are known");
        sched_domain::build_node_topology(
            TOPOLOGY, possible, [](CpuNum const cpu) { return mm::CpuNodeMap::node_of(cpu); });
        possible.for_each([](CpuNum const cpu) {
            Scheduler::of(cpu).set_topology(TOPOLOGY.sched_domain(cpu), TOPOLOGY.llc_domain(cpu));
        });
    }

    GKTL_INIT_HOOK(InitSchedDomains, build_all_domains, gktl::InitLevel::Threading);
} // namespace

} // namespace ours::task
