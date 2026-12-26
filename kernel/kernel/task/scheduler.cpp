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
// runnable counters once the thread actually joins or leaves the discipline's active set. When
// `dequeue_thread()` returns false (delayed dequeue of an ineligible sleeper), the entity remains
// active in the discipline and counters stay unchanged.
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
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/balancer.hpp>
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
#include <heap/new.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ktl/rwonce.hpp>
#include <sched_domain/sched_domain.hpp>

using ours::sync::SpinLock;

namespace ours::task {
namespace {
    GKTL_COUNTER(SCHEDULE_IDLE_PAST, "schedule.idle_past");
    GKTL_COUNTER(SCHEDULE_PREEMPT_PAST, "schedule.preempt_past");
    GKTL_COUNTER(SCHEDULE_KEPT, "schedule.kept");
    GKTL_COUNTER(SCHEDULE_YIELD_PAST, "schedule.yield_past");
    using Transaction = kconcurrent::ChainLockTransaction;

} // namespace

auto Scheduler::wait_until_off_cpu(Thread &thread) -> void {
    while (thread.scheduler_state().on_cpu()) {
        arch::spin_hint();
    }
}

auto Scheduler::trampoline_handoff() -> void {
    auto &self = current();
    self.m_canary.verify<Self>();

    // Complete the switch before interrupts are enabled: the outgoing thread keeps on_cpu set
    // until complete_context_switch(), and an earlier interrupt could wake it and deadlock waiting.
    Self::complete_context_switch();

    // x86_switch_context() does not carry RFLAGS into a fresh stack frame, so enable IRQs here.
    arch::local_irq_enable();
}

auto Scheduler::select_cpu_for(Thread &thread, UnparkOptions const options) -> CpuNum {
    if (!!(options & UnparkOptions::ThisCpu)) {
        return mm::CpuLocal::current_cpu();
    }
    auto const prev_cpu = thread.is_state_initial() ? mm::CpuLocal::current_cpu()
                                                    : thread.scheduler_state().curr_cpu();
    return of(prev_cpu)
        .schedule_unlocked(thread.scheduler_state().discipline())
        .select_thread_cpu(thread, prev_cpu, options);
}

auto Scheduler::on_thread_init(Thread *thread, [[maybe_unused]] BaseProfile const &profile,
                               CpuNum target_cpu) -> void {
    auto &context = thread->scheduler_state();

    Guard<sync::ChainSpinLock, IrqSave> thread_guard{thread->get_pi_lock()};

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
    Guard<SpinLock, sync::NoIrqSave> rq_guard{self.get_lock()};
    self.schedule_of(context.discipline()).on_thread_init(*thread);
}

auto Scheduler::init_first_thread(Thread *thread, CpuNum cpunum) -> void {
    DEBUG_ASSERT(thread);

    auto &self = of(cpunum);
    self.m_canary.verify<Self>();

    auto &context = thread->scheduler_state();
    Guard<sync::ChainSpinLock, IrqSave> thread_guard{thread->get_pi_lock()};
    Guard<SpinLock, sync::NoIrqSave> rq_guard{self.get_lock()};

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
    auto &context = thread->scheduler_state();
    DEBUG_ASSERT(!context.on_cpu());
    DEBUG_ASSERT(context.placement().state == Placement::State::OffQueue);

    auto &self = of(context.curr_cpu());
    self.m_canary.verify<Self>();
    Guard<SpinLock, IrqSave> rq_guard{self.get_lock()};
    self.schedule_of(context.discipline()).on_thread_dead(*thread);
}

template <typename Option, typename F>
auto Scheduler::with_target_rq(Thread *thread, CpuNum const first, F f) -> CpuNum {
    for (auto cpu = first;; cpu = select_cpu_for(*thread, UnparkOptions::None)) {
        auto &self = of(cpu);
        self.m_canary.verify<Self>();

        RunQueueGuard<Option> guard{self};
        // Refused only while some active CPU can run the thread, which the retry then names.
        if (self.is_state_active() ||
            !thread->scheduler_state().cpu_affinity().hard_intersects(peek_active_mask())) {
            f(guard);
            return cpu;
        }
    }
}

auto Scheduler::place_woken_thread(Thread *thread, UnparkOptions const options, CpuMask &pending)
    -> CpuNum {
    wait_until_off_cpu(*thread);
    auto const first = select_cpu_for(*thread, options);
    return with_target_rq<sync::NoIrqSave>(thread, first, [thread, &pending](auto &guard) {
        auto &target = guard.scheduler();
        target.get_lock().assert_held();
        thread->get_pi_lock().assert_held();
        DEBUG_ASSERT(thread != target.m_curr_thread);
        using enum Thread::State;
        DEBUG_ASSERT(thread->state() & (Initial | Suspend | Parked | Sleeping));

        thread->set_state_ready();
        target.attach_thread(thread, EnqueueOptions::WakeUp);
        thread->scheduler_state().m_wake_cpu = target.m_which_cpu;

        auto const preempt = target.check_unpark_preempt(*thread);
        pending |= target.reschedule_targets(*thread, preempt, pending);
        pending |= target.schedule_of(thread->scheduler_state().discipline())
                       .on_thread_unpark(*target.m_curr_thread, *thread, preempt);
    });
}

auto Scheduler::unpark_thread(Thread *thread, UnparkOptions const options) -> CpuNum {
    DEBUG_ASSERT(thread != Thread::Current::get());
    CpuMask pending;
    auto const target_cpu = place_woken_thread(thread, options, pending);
    reschedule_mask(pending);
    return target_cpu;
}

auto Scheduler::unpark_thread(Thread::UnparkList threads, UnparkOptions const options) -> void {
    CpuMask pending;
    while (!threads.empty()) {
        auto *const thread = &threads.front().value();
        threads.pop_front();
        thread->m_canary.verify<Thread>();

        Guard<sync::ChainSpinLock, IrqSave> const thread_guard{thread->get_pi_lock()};
        place_woken_thread(thread, options, pending);
    }
    reschedule_mask(pending);
}

auto Scheduler::reschedule_mask(CpuMask const &mask) -> void {
    if (mask.none()) {
        return;
    }

    auto const cpu = mm::CpuLocal::current_cpu();
    auto const need_preempt = mask.test(cpu);

    auto *const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Thread>();

    auto &preemption_state = current_thread->preemption_state();
    if (preemption_state.eager_resched_disabled_count() == 0) {
        auto remote = mask;
        remote.set(cpu, false);
        if (remote.any()) {
            IpiService::send_resched(remote);
        }
    } else {
        preemption_state.add_pending(mask);
    }

    if (!need_preempt) {
        return;
    }

    // Defer local switch until the next preemption point because callers may hold PI locks or run
    // inside an interrupt handler.
    preemption_state.add_pending(cpu);
}

INIT_CODE
auto Scheduler::init(CpuNum cpunum) -> void {
    new (this) Self();

    // task::init() constructs every CPU's scheduler from the boot CPU, so store |cpunum| rather
    // than Cpu::id().
    m_which_cpu = cpunum;
    m_fair.init(cpunum);
}

auto Scheduler::assert_thread_in_scheduler(Thread *thread) -> void {
    [[maybe_unused]]
    auto &ctx = thread->scheduler_state();

    DEBUG_ASSERT(ctx.curr_cpu() == m_which_cpu);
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
        Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> const guard{
            thread->get_pi_lock()};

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

FORCE_INLINE
auto Scheduler::is_misplaced(Thread &thread, CpuNum const cpu) -> bool {
    auto const hard = thread.scheduler_state().cpu_affinity().hard_mask();
    if (hard.test(cpu)) [[likely]] {
        return false;
    }
    return (hard & peek_active_mask()).any();
}

auto Scheduler::enforce_affinity(Thread *thread) -> void {
    if (!thread->is_state_runnable()) {
        return;
    }

    bool was_queued = false;
    auto running_on = INVALID_CPU_NUM;
    CpuMask pending;
    with_thread_rq(*thread, [thread, &was_queued, &running_on, &pending](auto &guard) {
        auto &from = guard.scheduler();
        from.get_lock().assert_held();
        auto const here = from.m_which_cpu;
        auto &state = thread->scheduler_state();
        if (!is_misplaced(*thread, here)) {
            if (state.placement().state == Placement::State::Queued) {
                if (auto const idle = Balancer::idle_cpu_for(*thread, here, {})) {
                    pending.set(*idle);
                }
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
    reschedule_mask(pending);
}

auto Scheduler::kick_thread(Thread &thread) -> void {
    auto cpu = INVALID_CPU_NUM;
    with_thread_rq(thread, [&thread, &cpu](auto &) {
        if (thread.is_state_running()) {
            cpu = thread.curr_cpu();
        }
    });
    if (cpu != INVALID_CPU_NUM && cpu != mm::CpuLocal::current_cpu()) {
        IpiService::send_event(cpu, IpiEvent::Interrupt);
    }
}

auto Scheduler::drain_migrations() -> void {
    Thread::MigratingList migrating_threads;
    {
        Guard<SpinLock, sync::NoIrqSave> guard{m_migrating_threads_lock};
        m_migrating_threads.swap(migrating_threads);
    }

    CpuMask pending;
    while (!migrating_threads.empty()) {
        auto *const thread = &migrating_threads.front().value();
        migrating_threads.pop_front();
        finish_migration(thread, pending);
    }
    reschedule_mask(pending);
}

auto Scheduler::finish_migration(Thread *thread, CpuMask &pending) -> void {
    auto const first = select_cpu_for(*thread, UnparkOptions::None);
    with_target_rq(thread, first, [thread, &pending](auto &guard) {
        auto &target = guard.scheduler();
        target.get_lock().assert_held();
        DEBUG_ASSERT(thread->scheduler_state().placement().state == Placement::State::Migrating);
        target.attach_thread(thread, EnqueueOptions::None);
        target.schedule_of(thread->scheduler_state().discipline())
            .on_thread_migrated(*thread, target.m_which_cpu);
        auto const preempt = target.check_unpark_preempt(*thread);
        pending |= target.reschedule_targets(*thread, preempt, pending);
    });
}

FORCE_INLINE
auto Scheduler::put_prev_thread(Thread *prev, bool const is_blocking) -> void {
    DEBUG_ASSERT(prev == m_curr_thread);
    DEBUG_ASSERT(is_current_charged());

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

    schedule_of(ctx.discipline()).put_prev_thread(*prev);

    if (ctx.m_placement.load().state != Placement::State::Migrating) {
        if (ctx.runqueue_state().is_active()) {
            ctx.m_placement.mark_queued(m_which_cpu);
        } else {
            ctx.m_placement.mark_off_queue();
        }
    }
}

FORCE_INLINE
auto Scheduler::clear_preemption_deadline() -> void {
    DEBUG_ASSERT(m_which_cpu == mm::CpuLocal::current_cpu());
    time::TimerQueue::get().set_preemption_deadline(INFINITE_TIME, to_time_point(m_clock));
}

FORCE_INLINE
auto Scheduler::arm_preemption_deadline(Thread const *const next) -> void {
    DEBUG_ASSERT(m_which_cpu == mm::CpuLocal::current_cpu());

    auto const is_idle = (next == m_idle_thread);
    auto const stop_after = next->scheduler_state().discipline();
    ustl::Option<SchedTime> earliest;

    for (auto const discipline: DISCIPLINES_BY_RANK) {
        if (auto *const schedule = m_schedules[std::to_underlying(discipline)];
            schedule != nullptr) {
            if (auto const event = schedule->next_event(m_clock)) {
                if (!earliest || *event < *earliest) {
                    earliest = event;
                }
            }
        }
        if (!is_idle && discipline == stop_after) {
            break;
        }
    }

    if (earliest) {
        time::TimerQueue::get().set_preemption_deadline(to_time_point(*earliest),
                                                        to_time_point(m_clock));
    } else {
        clear_preemption_deadline();
    }
}

FORCE_INLINE
auto Scheduler::account_enqueue(Weight const weight) -> void {
    m_num_runnable.store(num_runnable() + 1, std::memory_order_relaxed);
    m_total_weight.store(load() + weight, std::memory_order_relaxed);
}

FORCE_INLINE
auto Scheduler::account_dequeue(Weight const weight) -> void {
    auto const count = num_runnable();
    DEBUG_ASSERT(count > 0, "Dequeueing from empty runqueue on CPU[{}]", m_which_cpu);
    m_num_runnable.store(count - 1, std::memory_order_relaxed);
    m_total_weight.store(load() - weight, std::memory_order_relaxed);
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

    schedule_of(ctx.discipline()).set_next_thread(*next);
}

auto Scheduler::prepare_next_thread(Thread *curr, Mode const mode) -> Thread * {
    auto const is_blocking = mode == Mode::Block;
    auto *const next = pick_next_thread(curr, is_blocking);
    DEBUG_ASSERT(next == curr || !next->scheduler_state().on_cpu(), "picked a running thread");

    // When |curr| keeps the CPU outside a Yield or Block, avoid put_prev/set_next churn and only
    // refresh the timer horizon.
    if (next == curr && !is_blocking && mode != Mode::Yield) {
        SCHEDULE_KEPT.add(1);
        arm_preemption_deadline(curr);
        return next;
    }
    put_prev_thread(curr, is_blocking);
    set_next_thread(next);
    arm_preemption_deadline(next);
    return next;
}

auto Scheduler::pick_next_thread(Thread *curr, bool const is_blocking) -> Thread * {
    DEBUG_ASSERT(is_current_charged());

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
    // forward progress without deadlock.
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

    get_lock().lock().release();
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
        if (schedule_of(ctx.discipline()).update_thread(*curr, elapsed)) {
            // Pass m_which_cpu explicitly because a remote CPU may charge this queue under
            // RunQueueGuard.
            curr->preemption_state().add_pending(m_which_cpu);
        }
    }
}

auto Scheduler::reschedule_common(Thread *curr, Mode mode) -> void {
    DEBUG_ASSERT(arch::irqs_disabled(), "Enter {} with IRQ enabled", __func__);
    DEBUG_ASSERT(curr->preemption_state().preemption_disabled_count() != 0,
                 "Enter {}() with preempt enabled", __func__);
    DEBUG_ASSERT(m_which_cpu == mm::CpuLocal::current_cpu(), "Invoke {}() on mismatched CPU[{}]",
                 __func__, mm::CpuLocal::current_cpu());
    DEBUG_ASSERT(curr == m_curr_thread);

    assert_thread_in_scheduler(curr);

    auto const is_blocking = mode == Mode::Block;
    DEBUG_ASSERT(is_blocking == !curr->is_state_running(),
                 "thread {} is {}blocking and came in as if not", curr->name(),
                 is_blocking ? "" : "not ");
    DEBUG_ASSERT(Transaction::active() == nullptr,
                 "thread {} switches inside a chain lock transaction", curr->name());

    RunQueueGuard<sync::NoIrqSave> guard{*this};

    curr->preemption_state().flush_pending_remote();

    if (Mode::Yield == mode) {
        DEBUG_ASSERT(is_current_charged());
        schedule_of(curr->scheduler_state().discipline()).yield_thread(*curr);
    } else if (is_blocking) {
        auto _ = dequeue_thread(curr, DequeueOptions::Sleep);
    }

    // Detach an affinity-excluded running thread onto m_migrating_threads so complete_context_switch()
    // re-places it once off its stack.
    if (!is_blocking && curr != m_idle_thread && is_misplaced(*curr, m_which_cpu)) [[unlikely]] {
        detach_thread(curr);
        Guard<SpinLock, sync::NoIrqSave> const list_guard{m_migrating_threads_lock};
        m_migrating_threads.push_back(*curr);
    }

    auto const next = prepare_next_thread(curr, mode);

    auto _ = curr->preemption_state().take_pending_local();

    if (next == curr) [[unlikely]] {
        return;
    }

    curr->scheduler_state().record_context_switch(is_blocking);
    m_num_switches += 1;

    guard.unguard();

    switch_context(curr, next);
}

auto Scheduler::enqueue_thread(Thread *thread, EnqueueOptions const options) -> void {
    m_canary.verify<Self>();
    DEBUG_ASSERT(is_current_charged());

    auto &so = thread->scheduler_state();
    DEBUG_ASSERT(!so.runqueue_state().is_active(), "Enqueueing thread {} again on CPU[{}]",
                 thread->name(), m_which_cpu);
    schedule_of(so.discipline()).enqueue_thread(*thread, options);
    account_enqueue(so.weight());
}

auto Scheduler::dequeue_thread(Thread *thread, DequeueOptions const options) -> bool {
    m_canary.verify<Self>();
    DEBUG_ASSERT(is_current_charged());

    auto &so = thread->scheduler_state();
    DEBUG_ASSERT(so.runqueue_state().is_active(),
                 "Dequeueing thread {} that is not active on CPU[{}]", thread->name(), m_which_cpu);
    if (!schedule_of(so.discipline()).dequeue_thread(*thread, options)) {
        return false;
    }

    account_dequeue(so.weight());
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
    DEBUG_ASSERT(!thread->is_state_sleeping());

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
    DEBUG_ASSERT(curr->state() & (Thread::State::Special | Thread::State::Dead));

    self.reschedule_common(curr, Mode::Block);
}

auto Scheduler::reschedule_targets(Thread &thread, bool const preempt, CpuMask const &pending)
    -> CpuMask {
    auto const here = m_which_cpu;
    auto *const curr = m_curr_thread;

    CpuMask targets;
    if (preempt) {
        targets.set(here);
    }
    auto &waiter = preempt && !curr->is_idle_thread() ? *curr : thread;
    if (auto const idle = Balancer::idle_cpu_for(waiter, here, pending)) {
        targets.set(*idle);
    }
    return targets;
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
    return schedule_of(ours).unpark_preempt(*curr, thread);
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
        return schedule_of(target_disci).switched_to(*curr, thread);
    }

    if (curr->is_idle_thread() || outranks(target_disci, curr_disci)) {
        return true;
    }
    if (outranks(curr_disci, target_disci)) {
        return false;
    }
    return schedule_of(target_disci).profile_changed(*curr, thread, old_ep);
}

auto Scheduler::deactivate() -> void {
    DEBUG_ASSERT(arch::irqs_disabled());
    auto &self = current();
    self.m_canary.verify<Self>();
    DEBUG_ASSERT(self.m_curr_thread == self.m_idle_thread,
                 "a CPU is taken offline by its idle thread");

    {
        Guard<SpinLock, sync::NoIrqSave> guard{self.get_lock()};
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
            RunQueueGuard<sync::NoIrqSave> guard{self};
            self.for_each_waiting([&thread](Thread &queued) {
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
    reschedule_mask(moved_to);
}

auto Scheduler::pull_queued(CpuNum const source, PullBudgetFor const &budget_for)
    -> ustl::Option<usize> {
    m_canary.verify<Self>();
    AutoPreemptDisabler const no_preemption;
    auto const here = m_which_cpu;

    std::array<Thread *, MAX_BATCH> batch{};
    usize count = 0;
    {
        auto &victim = of(source);
        RunQueueGuard guard{victim};
        if (!victim.is_state_active()) {
            return ustl::none();
        }
        auto budget = budget_for(victim.num_runnable(), victim.load());
        if (!budget) {
            return ustl::none();
        }

        usize scanned = 0;
        victim.for_each_waiting([&](Thread &queued) {
            scanned += 1;
            auto const more = scanned < MAX_SCAN;
            if (!queued.is_state_ready() || queued.scheduler_state().on_cpu()) {
                return more;
            }
            auto const may_run_here = queued.scheduler_state()
                                          .cpu_affinity()
                                          .get_available_mask(peek_active_mask())
                                          .test(here);
            if (!may_run_here) {
                return more;
            }
            if (budget->offer(queued.scheduler_state().weight())) {
                batch[count] = &queued;
                count += 1;
            }
            return more && count < batch.size() && !budget->done();
        });

        for (usize i = 0; i < count; ++i) {
            victim.detach_thread(batch[i]);
        }
    }
    if (count == 0) {
        return ustl::none();
    }

    bool queued_here = false;
    {
        RunQueueGuard guard{*this};
        if (is_state_active()) {
            for (usize i = 0; i < count; ++i) {
                attach_thread(batch[i], EnqueueOptions::None);
                schedule_of(batch[i]->scheduler_state().discipline())
                    .on_thread_migrated(*batch[i], m_which_cpu);
            }
            queued_here = true;
        }
    }

    if (!queued_here) {
        CpuMask moved_to;
        for (usize i = 0; i < count; ++i) {
            finish_migration(batch[i], moved_to);
        }
        reschedule_mask(moved_to);
        return usize{0};
    }

    if (here != mm::CpuLocal::current_cpu()) {
        reschedule_mask(CpuMask::of(here));
    }
    return count;
}

auto Scheduler::num_kept(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_KEPT.get(cpu));
}

auto Scheduler::reactivate() -> void {
    DEBUG_ASSERT(arch::irqs_disabled());
    auto &self = current();
    Guard<SpinLock, sync::NoIrqSave> guard{self.get_lock()};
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
        Balancer::Current::get().balance_if_due();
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
        RunQueueGuard<sync::NoIrqSave> guard{self};
        DEBUG_ASSERT(self.is_current_charged());

        auto const at = next_so.placement();
        auto const queued_here = at.state == Placement::State::Queued &&
                                 at.cpu == self.m_which_cpu &&
                                 next_so.runqueue_state().is_active() && next->is_state_ready();
        if (queued_here && curr_so.discipline() == next_so.discipline()) {
            yielded = self.schedule_of(curr_so.discipline()).yield_to_thread(*curr, *next)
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
    Thread::Current::preemption_state().add_pending();
}

auto Timeslice::evaluate() -> bool {
    return false;
}

} // namespace ours::task
