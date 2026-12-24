/// Placing a thread on a scheduler goes through two layers, both of which
/// require this scheduler's runqueue lock (`get_lock()`) to be held:
///
///     activate_thread / deactivate_thread  -- residency: which CPU owns it
///     enqueue_thread  / dequeue_thread     -- queueing:  where it sits there
///
/// [enqueue_thread / dequeue_thread]
///
/// The queueing layer. It reads no clock, which RunQueueGuard did on taking the
/// lock. It delegates the actual insertion/removal to the thread's own discipline via
/// its `enqueue_thread`/`dequeue_thread`, and -- only once the
/// discipline reports Status::Ok -- maintains this scheduler's aggregate
/// accounting, `m_run_queue.m_num_queued_threads` and `m_run_queue.m_total_weight`.
///
/// The discipline's Status is returned verbatim, and any non-Ok result means
/// nothing was accounted for. In particular Status::Delayed (see
/// Fair::try_to_delay_dequeue, gated on SCHED_DELAY_DEQUEUE) reports that an
/// ineligible sleeper was deliberately left in place: it is still queued, and
/// the counters intentionally stay put.
///
/// This layer touches neither Placement nor RunQueueState. Placement belongs to
/// the residency layer below and to put_prev_thread()/set_next_thread(), and
/// RunQueueState to the discipline, which calls
/// `RunQueueState::on_enqueue()`/`on_dequeue()` itself.
///
/// Call this layer directly only to re-place a thread on the CPU it already
/// lives on, with no change of residency: Scheduler::Pi re-sorts a thread whose
/// effective profile changed by pairing `Save` with `Restore` (see
/// scheduler-pi.cpp).
///
/// [activate_thread / deactivate_thread]
///
/// The residency layer: the above, plus the thread's Placement, which says which
/// CPU it is at and whether it is between runqueues.
///
///     deactivate_thread  marks the thread Migrating, then dequeues it. Once it
///                        returns, the thread is on no runqueue and this
///                        scheduler's lock may be dropped.
///     activate_thread    sees a thread that arrives still marked Migrating and
///                        adds EnqueueOptions::Migrated, so the discipline can
///                        distinguish a completed migration from a fresh
///                        wakeup; then enqueues it and marks it Queued here.
///
/// The two are designed to be used as a pair spanning two schedulers -- see
/// Scheduler::Migrator::move_queued_thread (scheduler-migrator.cpp), which
/// deactivates under the old CPU's lock, hands the thread across, and activates
/// under the new CPU's. Migrating is exactly that window. activate_thread is
/// also used alone, by do_unpark_thread, to admit a waking thread.
///
/// Migrating therefore means "runnable, in flight between runqueues", never
/// merely "off the runqueue" -- a blocking thread leaves via the plain
/// dequeue_thread path in reschedule_common and becomes OffQueue, not Migrating.
/// Marking a sleeper Migrating would both promise observers an arrival that
/// never comes, and make the later activate_thread tag a plain wakeup with
/// EnqueueOptions::Migrated. deactivate_thread asserts this distinction with
/// `DEBUG_ASSERT(thread->is_state_sleeping() == false)`.
///
/// Both return void, and assert in a debug build that the Status underneath
/// them is Ok. No schedule refuses an enqueue. A dequeue is delayed
/// (Status::Delayed) only for a sleeper, with DequeueOptions::Sleep, and
/// deactivate_thread's callers never pass it: a delayed one would leave a
/// thread marked Migrating while it is in fact still queued.

#include <ours/cpu.hpp>
#include <ours/ipi_service.hpp>
#include <ours/lockdep.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/balancer.hpp>
#include <ours/task/idle_thread.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_domains.hpp>
#include <ours/task/scheduler_features.hpp>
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
    /// The schedule of the discipline that occupies Discipline::Normal, chosen
    /// at build time the way NormalRunQueue is. A discipline keeps nothing of
    /// its own, everything per CPU is in the RunQueue it is handed, so there is
    /// one object of it.
#if SCHED_NORMAL_DISCIPLINE_FAIR
    // Fair is defined in fair.cpp, and the reference is made there.
    auto normal_schedule() -> ustl::Ref<Schedule> {
        return fair_schedule();
    }
#else
    constinit RoundRobin NORMAL_SCHEDULE;

    auto normal_schedule() -> ustl::Ref<Schedule> {
        return ustl::Ref<Schedule>{NORMAL_SCHEDULE};
    }
#endif
} // namespace

auto find_schedule(Discipline const discipline) -> ustl::Ref<Schedule> {
    switch (discipline) {
        case Discipline::Normal:
            return normal_schedule();
        case Discipline::Deadline:
        case Discipline::Count:
            break;
    }
    return {};
}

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
    auto &self = Scheduler::Current::get();
    self.m_canary.verify<Self>();

    // The switch to this thread is completed *before* interrupts come back on: the thread before
    // it keeps its on_cpu until then, and an interrupt taken first could wake that thread and wait
    // for it for ever.
    Self::complete_context_switch();

    // And then on, here, explicitly -- nothing else will do it. A thread that
    // is switched back *in* returns through reschedule_common() into its
    // caller, whose Guard<..., IrqSave> restores the interrupt state that
    // thread saved. A thread running for the first time returns into nothing:
    // it starts here, with no Guard of its own on its stack, and
    // x86_switch_context() does not carry RFLAGS across. So it arrives with
    // interrupts off, and without this line it would stay that way for life
    // -- every later park saves that 0 and restores it. Measured: every
    // kernel thread (DPC workers, kshell, laborer, the sample threads) started
    // with IF=0, and a sample thread printed 71080 times on cpu2 with
    // interrupts off throughout, so that CPU took no tick and no IPI.
    arch::local_irq_enable();
}

auto Scheduler::on_thread_init(Thread *thread, BaseProfile const &profile, CpuNum target_cpu)
    -> void {
    auto &context = thread->scheduler_state();

    {
        Guard<sync::ChainSpinLock, IrqSave> thread_guard{thread->get_pi_lock()};

        // Affinity first, CPU second, in both arms. select_target_cpu()
        // filters its candidates through CpuAffinity::get_available_mask(),
        // so the affinity has to be installed before it runs -- when these
        // two steps were the other way round the selection intersected
        // against an affinity that did not exist yet.
        //
        // The lock spans both steps for the same reason they are ordered: the
        // affinity that decides the answer must not change while the answer is
        // being computed. Nothing inside takes a further lock (the
        // discipline's select_target_cpu is a pure query over per-CPU
        // runtimes), so this introduces no ordering against get_lock().
        if (INVALID_CPU_NUM == target_cpu) {
            // Shared, not copied: a thread that may run "wherever is online"
            // has to keep following the online mask as the secondaries come
            // up. A copy would freeze it at the CPUs online when the thread
            // was created, which on the boot path is the boot CPU alone.
            context.m_affinity.set_affinity_hard_shared(Cpu::online_mask_live());
            target_cpu = Balancer::select_target_cpu(thread);
        } else {
            // A caller-pinned thread. The pin is recorded as the affinity and
            // not merely honoured here, so that everything downstream -- the
            // re-selection do_unpark_thread() performs, a future migration --
            // reaches the same conclusion from the thread's own state instead
            // of from a decision only this function saw.
            //
            // Selection is skipped rather than being fed a one-CPU affinity
            // and trusted to agree, because it cannot: both of its candidate
            // sets are subsets of the online mask, and task::init() pins each
            // idler to its CPU while walking cpu_possible_mask(), before any
            // secondary CPU is online. Intersecting {cpunum} with an online
            // mask that does not yet contain it is empty, and empty is the
            // one answer select_target_cpu() must not give.
            // Copied rather than shared: a one-CPU mask has nothing to
            // follow, and the copy is what makes a mask built right here at
            // the call site safe to install.
            context.m_affinity.set_affinity_hard(CpuMask::of(target_cpu));
        }

        auto &self = Scheduler::Current::get(target_cpu);
        self.m_canary.verify<Self>();

        thread->scheduler_state().schedule()->on_thread_init(self.m_run_queue, thread);
    }
}

auto Scheduler::init_first_thread(Thread *thread, CpuNum cpunum) -> void {
    DEBUG_ASSERT(thread);

    auto &self = Scheduler::Current::get(cpunum);
    self.m_canary.verify<Self>();

    auto &context = thread->scheduler_state();
    Guard<sync::ChainSpinLock, IrqSave> thread_guard{thread->get_pi_lock()};

    // The thread is where it is and stays there: hard-pinned to |cpunum| the
    // way on_thread_init() pins an idler, and recorded as having last run
    // there so that every later "where was it" question answers this CPU.
    context.m_affinity.set_affinity_hard(CpuMask::of(cpunum));
    context.m_placement.mark_running(cpunum);
    context.m_on_cpu.store(true, std::memory_order_relaxed);
    context.m_last_cpu = cpunum;

    // The discipline is told of it exactly as on_thread_init() would tell it; a
    // thread that is already running is still a thread the discipline must know.
    context.schedule()->on_thread_init(self.m_run_queue, thread);

    // Now the part no other path provides. The switch that would normally
    // install a current thread has not happened and never will for this one:
    // it is the thread the CPU booted on, or was handed by task::init(). So it
    // is installed directly, with its slice clock started now, and named as
    // the idler this scheduler falls back to when it runs out of work -- the
    // seat evaluate_next_thread() and put_prev_thread()/set_next_thread()
    // consult through m_idle_thread, which nothing else ever wrote.
    self.m_run_queue.m_curr_thread = thread;
    self.m_run_queue.m_curr_started_time = self.m_run_queue.m_clock_source.update_clock();
    if (thread->is_idle_thread()) {
        self.m_idle_thread = thread;
    }
}

auto Scheduler::on_thread_dead(Thread *thread) -> void {
    [[maybe_unused]]
    auto &ctx = thread->scheduler_state();
    // ctx.schedule()->on_thread_dead(m_run_queue, thread);
}

template <typename F>
auto Scheduler::with_target_rq(Thread *thread, CpuNum const first, F f) -> CpuNum {
    for (auto cpu = first;; cpu = Balancer::select_target_cpu(thread)) {
        auto &self = Current::get(cpu);
        self.m_canary.verify<Self>();

        RunQueueGuard guard{self};
        // Refused only while some active CPU may run the thread, which the next selection then
        // names, so this ends.
        if (self.is_state_active() || thread->scheduler_state()
                                          .cpu_affinity()
                                          .get_available_mask(peek_active_mask())
                                          .none()) {
            f(guard);
            return cpu;
        }
    }
}

/// Unpark don't really cause entry into reschedule routine. It just
/// add a task to the run-queue.
///
/// If the CPU is to pick again for the new task (preempt_if_needed()), it is
/// asked to, and does so on the nearest possible occasion.
auto Scheduler::unpark_thread(Thread *thread, UnparkOptions options) -> CpuNum {
    DEBUG_ASSERT(thread != Thread::Current::get());

    wait_until_off_cpu(*thread);
    auto const first =
        !!(options & UnparkOptions::ThisCpu) ? Cpu::id() : Balancer::select_target_cpu(thread);
    CpuMask to_tell;
    auto const target_cpu =
        with_target_rq(thread, first, [thread, options, &to_tell](RunQueueGuard &guard) {
            auto &target = guard.scheduler();
            target.m_run_queue.m_rqlock.assert_held();
            // Held by the caller, which the analysis cannot follow into a lambda.
            thread->get_pi_lock().assert_held();
            to_tell = target.do_unpark_thread(thread, options, {});
        });

    reschedule_mask(to_tell);
    return target_cpu;
}

auto Scheduler::unpark_thread(Thread::UnparkList threads, UnparkOptions options) -> void {
    CpuMask to_resched;
    while (!threads.empty()) {
        auto *const thread = &threads.front().value();
        threads.pop_front();

        // <Thread>, not <Self>: inside Scheduler, Self is Scheduler, and a
        // canary seeded with magic<Thread>() never equals magic<Scheduler>().
        // Three call sites in this file verified a Thread with Scheduler's
        // magic (here, reschedule_mask() and the scheduler's tick), so the first
        // unpark of the boot died in the check rather than in anything real.
        thread->m_canary.verify<Thread>();
        // IrqSave only: the reschedule this may call for is collected in
        // |to_resched| and requested after the loop, once no PI lock is held.
        Guard<sync::ChainSpinLock, IrqSave> thread_guard{thread->get_pi_lock()};

        wait_until_off_cpu(*thread);
        auto const first =
            !!(options & UnparkOptions::ThisCpu) ? Cpu::id() : Balancer::select_target_cpu(thread);
        with_target_rq(thread, first, [thread, options, &to_resched](RunQueueGuard &guard) {
            auto &target = guard.scheduler();
            target.m_run_queue.m_rqlock.assert_held();
            thread->get_pi_lock().assert_held();
            // Those already to be told are passed over, so that each thread wakes another CPU.
            to_resched |= target.do_unpark_thread(thread, options, to_resched);
        });
    }

    reschedule_mask(to_resched);
}

auto Scheduler::reschedule(CpuNum cpu) -> void {
    if (cpu == Cpu::id()) {
    }
}

auto Scheduler::reschedule_mask(CpuMask const &mask) -> void {
    auto const cpu = Cpu::id();
    auto const need_preempt = mask.test(cpu);

    auto const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Thread>();

    auto &preemption_state = current_thread->preemption_state();
    if (preemption_state.eager_resched_disabled_count() == 0) {
        // The eager reschedule is enabled, so let's trigger the remote scheduler
        // to handle them.
        IpiService::send_resched(mask);
    } else {
        // Disabled, delay it until reaching the nearest preemption occasion.
        preemption_state.add_pending(mask);
    }

    if (!need_preempt) {
        return;
    }

    // The local CPU's preemption is only ever *requested* here, never
    // performed. Every caller reaches this with a lock held that must not be
    // held across a switch -- Thread::resume() holds the woken thread's PI
    // lock -- and the tick's
    // timer callbacks reach it from interrupt context, where a switch would
    // leave the interrupt half-handled. The request is paid at the next
    // preemption point: enable_preemption() flushes it, and the idle loop
    // re-evaluates the run queue on its own.
    preemption_state.add_pending();
}

/// |cpunum| is handed in rather than read from Cpu::id(), for the same reason
/// IdleThread::init() takes one: task::init() walks cpu_possible_mask() and
/// builds every CPU's scheduler from the boot CPU, long before the secondaries
/// exist. Asking the running CPU there answered 0 for all of them.
///
/// which_cpu is not bookkeeping. It is the bit set_state() flips, so every
/// AP's Scheduler::Current::set_active(true) was setting CPU 0's bit in the
/// Active mask and leaving its own clear -- select_target_cpu() consults that
/// mask first, so no AP could ever be handed a thread. And it is what
/// reschedule_common() checks itself against, which is where the boot
/// eventually stopped: "Invoke reschedule_common() on mismatched CPU[1]".
INIT_CODE
auto Scheduler::init(CpuNum cpunum) -> void {
    new (this) Self();

    m_run_queue.m_which_cpu = cpunum;
}

auto Scheduler::assert_thread_in_scheduler(Thread *thread) -> void {
    [[maybe_unused]]
    auto &ctx = thread->scheduler_state();

    DEBUG_ASSERT(ctx.curr_cpu() == m_run_queue.m_which_cpu);
}

auto Scheduler::set_state(State state, bool on) -> void {
    // A read-modify-write on a word shared by every CPU, so it has to be a
    // CAS loop and not load/set/store: two CPUs going idle together would
    // otherwise each store a mask missing the other's bit. std::atomic of a
    // BitSet has no fetch_or, hence the loop rather than one call.
    // Relaxed is enough: the mask is a hint for IPI targeting, and no other
    // data is published through it.
    auto &word = STATES[usize(state)];
    auto expected = word.load(std::memory_order_relaxed);
    for (;;) {
        auto desired = expected;
        desired.set(m_run_queue.m_which_cpu, on);
        if (word.compare_exchange_weak(expected, desired, std::memory_order_relaxed,
                                       std::memory_order_relaxed)) {
            return;
        }
    }
}

// Takes the mask by reference and copies it, and hands nothing back.
//
// It used to take `CpuMask const *`, swap that pointer into the affinity and
// return the displaced one. Both halves of that had to go with the pointer's
// ownership: storing the caller's address is what let three callers install a
// temporary, and returning the old pointer would now hand back the address of
// a mask living inside the thread, for the caller to hold after the thread has
// moved on. No caller ever read the return value.
//
// Sharing a long-lived mask is deliberately not offered here. The only masks
// that qualify are the kernel's own, and the only code that installs them is
// on_thread_init(), which reaches the affinity directly.
auto Scheduler::set_cpu_affinity(Thread *thread, CpuMask const &affinity, CpuAffinity::Kind kind)
    -> void {
    DEBUG_ASSERT(CpuAffinity::Kind::Soft == kind || CpuAffinity::Kind::Hard == kind);

    {
        // Holds off a wake and a block of |thread|, so that whether it is on a run queue does not
        // change under migrate_thread().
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
        migrate_thread(thread);
    }

    // The caller is running here and the request above sends this CPU no interrupt. Cpu::id() may
    // be stale by the time it is used, and then the reschedule finds nothing to move.
    if (thread == Thread::Current::get() && is_misplaced(*thread, Cpu::id())) {
        Thread::Current::reschedule();
    }
}

auto Scheduler::is_misplaced(Thread &thread, CpuNum const cpu) -> bool {
    auto &affinity = thread.scheduler_state().cpu_affinity();
    return affinity.get_available_mask(CpuMask::of(cpu)).none() &&
           !affinity.get_available_mask(peek_active_mask()).none();
}

auto Scheduler::migrate_thread(Thread *thread) -> void {
    // Only a runnable thread is somewhere. Asked once: a preemption moves it between Ready and
    // Running at any time, and two questions could miss both.
    if (!thread->is_state_runnable()) {
        return;
    }

    bool was_queued = false;
    auto running_on = INVALID_CPU_NUM;
    CpuMask to_tell;
    with_thread_rq(*thread, [thread, &was_queued, &running_on, &to_tell](RunQueueGuard &guard) {
        auto &from = guard.scheduler();
        from.m_run_queue.m_rqlock.assert_held();
        auto const here = from.m_run_queue.m_which_cpu;
        auto &state = thread->scheduler_state();
        if (!is_misplaced(*thread, here)) {
            // Waiting here under a mask that may now let an idle CPU have it.
            if (state.placement().state == Placement::State::Queued) {
                if (auto const idle = Balancer::idle_cpu_for(*thread, here, {})) {
                    to_tell.set(*idle);
                }
            }
            return;
        }
        if (state.placement().state == Placement::State::Queued &&
            state.runqueue_state().is_active()) {
            // It may have just been preempted here, with this CPU still on its stack.
            wait_until_off_cpu(*thread);
            from.deactivate_thread(thread, DequeueOptions::None);
            was_queued = true;
        } else {
            // It runs there, and leaves at a reschedule of that CPU.
            running_on = here;
        }
    });

    if (was_queued) {
        with_target_rq(thread, Balancer::select_target_cpu(thread),
                       [thread, &to_tell](RunQueueGuard &guard) {
                           auto &target = guard.scheduler();
                           target.m_run_queue.m_rqlock.assert_held();
                           to_tell = target.finish_transition(thread, {});
                       });
    } else if (running_on != INVALID_CPU_NUM) {
        to_tell.set(running_on);
    }
    reschedule_mask(to_tell);
}

auto Scheduler::interrupt_if_running(Thread &thread) -> void {
    auto cpu = INVALID_CPU_NUM;
    with_thread_rq(thread, [&thread, &cpu](RunQueueGuard &) {
        if (thread.is_state_running()) {
            cpu = thread.curr_cpu();
        }
    });
    if (cpu != INVALID_CPU_NUM && cpu != Cpu::id()) {
        IpiService::send_event(cpu, IpiEvent::Interrupt);
    }
}

auto Scheduler::process_migrating_threads(SchedTime now) -> void {
    Thread::MigratingList migrating_threads;
    {
        Guard<SpinLock, IrqSave> guard{m_run_queue.m_migrating_threads_lock};
        m_run_queue.m_migrating_threads.swap(migrating_threads);
    }

    CpuMask to_resched;
    while (!migrating_threads.empty()) {
        auto const to_migrate = &migrating_threads.front().value();
        migrating_threads.pop_front();

        with_target_rq(to_migrate, Balancer::select_target_cpu(to_migrate),
                       [to_migrate, &to_resched](RunQueueGuard &guard) {
                           auto &target = guard.scheduler();
                           target.m_run_queue.m_rqlock.assert_held();
                           to_resched |= target.finish_transition(to_migrate, to_resched);
                       });
    }

    reschedule_mask(to_resched);
}

auto Scheduler::finish_transition(Thread *thread, CpuMask const &told) -> CpuMask {
    m_run_queue.m_rqlock.assert_held();
    DEBUG_ASSERT(thread->scheduler_state().placement().state == Placement::State::Migrating);

    activate_thread(thread, EnqueueOptions::None);
    return cpus_to_tell(*thread, told);
}

FORCE_INLINE
auto Scheduler::put_prev_thread(Thread *prev) -> void {
    DEBUG_ASSERT(prev == m_run_queue.m_curr_thread);

    if (prev == m_idle_thread) {
        set_state(State::Idling, false);
    }
    if (prev->is_state_running()) {
        prev->set_state_ready();
    }

    auto &ctx = prev->scheduler_state();

    // It ran here, so this is where it last ran. Nothing wrote m_last_cpu
    // except init_first_thread(), which only ever runs for a CPU's idler and
    // the boot thread -- so for every ordinary thread select_target_cpu()'s
    // "prefer where it last ran" was reading a field frozen at construction.
    ctx.m_last_cpu = m_run_queue.m_which_cpu;

    ctx.schedule()->put_prev_thread(m_run_queue, prev);

    // One that is leaving stays Migrating. The discipline says whether the rest are in its queue,
    // which a thread whose dequeue was delayed still is, asleep or not.
    if (ctx.m_placement.load().state != Placement::State::Migrating) {
        if (ctx.runqueue_state().is_active()) {
            ctx.m_placement.mark_queued(m_run_queue.m_which_cpu);
        } else {
            ctx.m_placement.mark_off_queue();
        }
    }
}

/// No precondition on m_run_queue.m_curr_thread here. This used to assert that it
/// was null, describing a hand-over protocol -- put_prev_thread() clears it,
/// set_next_thread() finds it empty -- that nothing implements: curr_thread
/// has exactly one writer, switch_context(), which runs *after* this, and
/// put_prev_thread() leaves it alone. The assertion was unreachable only
/// while curr_thread was never seeded at all (see init_first_thread()); with
/// a real current thread it failed on the boot's first switch. The current
/// thread is written at the switch, not at the pick.
FORCE_INLINE
auto Scheduler::set_slice_deadline(Thread *thread) -> void {
    // The discipline says how long |thread| may run, and that ends at this CPU's preemption
    // deadline, so it is set on every pick, the running thread kept included, and nothing ticks to
    // see whether the time is up. The idle thread has no slice: an idle CPU is woken by its timers
    // alone.
    if (thread == m_idle_thread) {
        m_run_queue.clear_preemption_deadline();
    } else {
        m_run_queue.set_preemption_deadline(
            thread->scheduler_state().schedule()->slice_left(m_run_queue, thread));
    }
}

auto Scheduler::set_next_thread(Thread *next) -> void {
    if (next == m_idle_thread) {
        set_state(State::Idling, true);
    }
    next->set_state_running();

    auto &ctx = next->scheduler_state();

    // The running thread belongs to this CPU. It is not enough to record this
    // at enqueue: a discipline takes the thread it is about to run *off* its
    // queue (RoundRobin::set_next_thread does), so "running here" is a state
    // enqueue_thread() never sees.
    ctx.m_placement.mark_running(m_run_queue.m_which_cpu);
    // Under this run queue lock, so whoever takes it sees where the thread is and that it is on a
    // stack together.
    ctx.m_on_cpu.store(true, std::memory_order_relaxed);

    ctx.schedule()->set_next_thread(m_run_queue, next);

    set_slice_deadline(next);
}

auto Scheduler::evaluate_next_thread(Thread *curr, Mode const mode) -> Thread * {
    auto *const next = pick_next_thread(curr);
    // A thread that is on a stack is in no queue but the one of the CPU it is on, and this CPU is
    // past the switches it made, so a pick finds none.
    DEBUG_ASSERT(next == curr || !next->scheduler_state().on_cpu(), "picked a running thread");

    // The running thread picked again stays where it is: in no queue, Running and on_cpu, and only
    // its slice is asked for again. A yield is not: set_next_thread() is where a discipline
    // forgets that the thread yielded. One that blocks is not either, as it left the queue above.
    if (next == curr && curr->is_state_running() && mode != Mode::Yield) {
        SCHEDULE_KEPT.add(1);
        set_slice_deadline(curr);
        return next;
    }
    put_prev_thread(curr);
    set_next_thread(next);
    return next;
}

auto Scheduler::pick_next_thread(Thread *curr) -> Thread * {
    // A power transition this CPU's idle thread has to carry out wins over
    // everything, runnable threads included: the idle thread is what takes
    // the CPU offline, and it would otherwise run only once nothing else
    // wanted to, which on a busy CPU is never. Checked first and without
    // consuming a nomination, which is left for after the transition.
    if (IdleThread::Current::get(m_run_queue.m_which_cpu).has_pending_transition()) {
        return m_idle_thread;
    }

    // A thread nominated by a directed yield wins outright. Taken and cleared
    // in one step: the slot carries the nomination across two critical
    // sections (Current::yield_to_thread records it and drops the lock;
    // reschedule_common takes the lock again and reads it), so leaving a stale
    // one behind would hand the same thread over twice.
    if (auto *const nominated = std::exchange(m_run_queue.m_next_thread, nullptr); nominated) {
        return nominated;
    }

    auto &curr_state = curr->scheduler_state();
    if (curr_state.discipline() == Discipline::Normal) {
        auto const schedule = curr_state.schedule();
        if (schedule->num_queued(m_run_queue) == m_run_queue.m_num_queued_threads) {
            if (auto *const next = schedule->evaluate_next_thread(m_run_queue, curr); next) {
                return next;
            }
        }
    }

    // Every discipline in turn, in the order of Discipline. One that is not
    // implemented -- Deadline has none today -- has an empty schedule and is
    // skipped: calling it would trap, which a CPU that ran out of work reached
    // once as a jump through a null pointer into the zero page, with no fault
    // and no message.
    constexpr auto NUM_DISCIPLINE = std::to_underlying(Discipline::Count);
    for (auto index = usize{0}; index < NUM_DISCIPLINE; ++index) {
        auto const discipline = static_cast<Discipline>(index);
        auto const schedule = find_schedule(discipline);
        if (!schedule) {
            continue;
        }
        if (auto *const next = schedule->evaluate_next_thread(m_run_queue, curr); next) {
            return next;
        }
    }

    if (curr->is_state_running() &&
        curr->scheduler_state().placement().state != Placement::State::Migrating) {
        // There are no other runnable threads and |curr| is not parked
        // (|curr| from timeslice expired or an yield). so give it a chance
        // to run again. Not one that is leaving this CPU.
        return curr;
    }

    return m_idle_thread;
}

auto Scheduler::complete_context_switch() -> void {
    Self &self = Scheduler::Current::get();

    auto *const prev_thread = std::exchange(self.m_run_queue.m_prev_thread, nullptr);

    // First, and before anything that takes a lock: a CPU may be waiting for this with locks held.
    // From here on |prev_thread| may run on another CPU, or be freed, unless it is in the list
    // below, where only this CPU moves it.
    prev_thread->scheduler_state().m_on_cpu.store(false, std::memory_order_release);

    // What reschedule_common() took off this CPU is off its stack now and may be queued where
    // another CPU can run it. Only this CPU adds to the list, with interrupts off, so it is read
    // without the lock.
    if (!self.m_run_queue.m_migrating_threads.empty()) [[unlikely]] {
        self.process_migrating_threads(self.m_run_queue.clock());
    }
}

auto Scheduler::switch_context(Thread *curr, Thread *next, bool const holds_pi_lock) -> void {
    m_run_queue.m_prev_thread = curr;
    m_run_queue.m_curr_thread = next;

    // Make sure that the same aspace doesn't be swaped out, which will
    // lead to flush TLB fully without global pages.
    //
    // Note here we assump that all user address spaces include a duplication
    // of kernel address space.
    mm::VmAspace::switch_aspace(curr->aspace(), next->aspace());

    get_lock().lock().release();
    // A blocking thread's PI lock goes before the switch: whoever takes it from here finds the
    // thread blocked, and waits for on_cpu before doing anything that needs its stack.
    if (holds_pi_lock) {
        curr->get_pi_lock().lock().release();
    }
    // A thread that blocks does so inside its caller's chain lock transaction, which is the CPU's
    // while it runs and goes with it. It holds no lock by now, so no walk can wait for this switch.
    auto *const transaction = Transaction::set_aside();
    Thread::switch_thread(curr, next);

    // A parked thread can resume on a different CPU. Complete the switch
    // using the scheduler of that CPU. A thread running for the first
    // time reaches the same completion from trampoline_handoff().
    Self::complete_context_switch();
    // After the completion, which may take locks of its own: a CPU has one transaction at a time.
    Transaction::put_back(transaction);
    if (holds_pi_lock) {
        Transaction::restart();
        curr->get_pi_lock().lock().acquire_first_in_chain();
        Transaction::finalize();
    }
}

auto Scheduler::update_runtime() -> void {
    m_run_queue.m_clock_source.update_clock();

    // Null on a CPU that has not come up (init_first_thread()), which with_target_rq() may lock.
    if (auto *const curr = m_run_queue.m_curr_thread; curr != nullptr) {
        if (auto const schedule = curr->scheduler_state().schedule_if_any(); schedule) {
            schedule->update_thread(m_run_queue, curr);
        }
    }
}

auto Scheduler::reschedule_common(Thread *curr, Mode mode) -> void {
    DEBUG_ASSERT(arch::irqs_disabled(), "Enter {} with IRQ enabled", __func__);
    DEBUG_ASSERT(curr->preemption_state().preemption_disabled_count() != 0,
                 "Enter {}() with preempt enabled", __func__);
    DEBUG_ASSERT(m_run_queue.m_which_cpu == Cpu::id(), "Invoke {}() on mismatched CPU[{}]",
                 __func__, Cpu::id());
    DEBUG_ASSERT(curr == m_run_queue.m_curr_thread);

    assert_thread_in_scheduler(curr);

    if constexpr (SCHED_HPTICK) {
        if (has_feature(Feature::HpTick)) {
        }
    }

    // Read once: a thread that blocks says so before it calls, under its PI lock, which it keeps.
    // A running one holds no lock of its own.
    auto const is_blocking = !curr->is_state_running();
    auto const is_involuntary = !is_blocking;
    DEBUG_ASSERT(!is_blocking || curr->get_pi_lock().lock().is_held(),
                 "thread {} blocks without its PI lock", curr->name());

    // IrqSave over interrupts the entry assertion has already seen off, so it
    // saves and later restores "off". The saver belongs to this frame, not to
    // the lock: unguard() below hands the lock to switch_context(), which
    // drops it before the switch, while the saver stays here until this thread
    // is switched back in and returns -- restoring "off" for the caller, whose
    // own guard then restores what it saved.
    RunQueueGuard guard{*this};

    curr->preemption_state().flush_pending_remote();

    if (Mode::Yield == mode) {
        curr->scheduler_state().schedule()->yield_thread(m_run_queue, curr);
    }

    if (Mode::Idle == mode) {
        if (!num_runnable()) {
            // |guard| release point.
            return;
        }
    } else if (!is_involuntary) {
        // The |curr| is sleeping. It leaves the queue here, and its placement says so once it has
        // left the CPU (put_prev_thread()): not Migrating, which promises an imminent landing on
        // another CPU's runqueue and would make `activate_thread` mistake the eventual wakeup for
        // a completed migration (see this file's header comment).
        // A delayed dequeue leaves it in the queue, which put_prev_thread() reads from the
        // discipline, so the Status says nothing needed here.
        auto _ = dequeue_thread(curr, DequeueOptions::Sleep);
    }

    // A running thread whose hard affinity no longer includes this CPU leaves it now, and is queued
    // on another only once it is off its stack (complete_context_switch()). Listed rather than
    // told by its Migrating state afterwards: a thread that stays is in this queue from the unlock
    // on, where another CPU may take it and make it Migrating itself.
    if (curr != m_idle_thread && curr->is_state_running() &&
        is_misplaced(*curr, m_run_queue.m_which_cpu)) {
        deactivate_thread(curr, DequeueOptions::None);
        Guard<SpinLock, IrqSave> const list_guard{m_run_queue.m_migrating_threads_lock};
        m_run_queue.m_migrating_threads.push_back(*curr);
    }

    auto const next = evaluate_next_thread(curr, mode);

    // This reschedule is what a request for one on this CPU asked for, so it
    // is consumed here, whichever thread was chosen. Left set, it outlived
    // the switch: a thread that woke another here and then blocked was
    // switched back in still carrying it, and its next preemption point
    // rescheduled again to pick it again, once for every switch of a
    // hand-off. Interrupts are off, so none can be asked for between here
    // and the switch.
    // Whether there was one does not matter: either way none is owed now.
    auto _ = curr->preemption_state().take_pending_local();

    if (next == curr) [[unlikely]] {
        // |guard| release point.
        return;
    }

    curr->scheduler_state().metric().inc_context_switch_count(is_involuntary);
    m_num_switches += 1;

    // Note `m_spinlock` (namely lock of runqueue) will be droped in Self::switch_context.
    // For preventing duplicated to drop the lock, we should tell the |guard| that the lock
    // has been released.
    guard.unguard();

    // Everything be ok. Let's proceed the final context switch
    switch_context(curr, next, is_blocking);
}

auto Scheduler::enqueue_thread(Thread *thread, EnqueueOptions options) -> Status {
    m_canary.verify<Self>();

    auto &so = thread->scheduler_state();
    auto const status = so.schedule()->enqueue_thread(m_run_queue, thread, options);
    if (Status::Ok != status) {
        return status;
    }

    if (!!(options & EnqueueOptions::Restore)) {
    }

    m_run_queue.m_num_queued_threads += 1;
    m_run_queue.m_total_weight += so.weight();
    return Status::Ok;
}

auto Scheduler::dequeue_thread(Thread *thread, DequeueOptions options) -> Status {
    m_canary.verify<Self>();

    if (!!(options & DequeueOptions::Save)) {
    }

    auto &so = thread->scheduler_state();
    DEBUG_ASSERT(so.runqueue_state().is_active(),
                 "Dequeueing thread {} that is not active on CPU[{}]", thread->name(),
                 m_run_queue.m_which_cpu);
    auto const status = so.schedule()->dequeue_thread(m_run_queue, thread, options);
    if (Status::Ok != status) {
        return status;
    }

    // A nomination names a thread queued here, so it goes with the thread. A
    // dequeue with Save is put back before anything is picked.
    if (thread == m_run_queue.m_next_thread && !(options & DequeueOptions::Save)) {
        m_run_queue.m_next_thread = nullptr;
    }

    DEBUG_ASSERT(m_run_queue.m_num_queued_threads > 0,
                 "Dequeueing thread {} from empty runqueue on CPU[{}]", thread->name(),
                 m_run_queue.m_which_cpu);
    m_run_queue.m_num_queued_threads -= 1;
    m_run_queue.m_total_weight -= so.weight();
    return Status::Ok;
}

auto Scheduler::activate_thread(Thread *thread, EnqueueOptions options) -> void {
    DEBUG_ASSERT(thread);

    m_canary.verify<Self>();

    auto &placement = thread->scheduler_state().m_placement;
    if (placement.load().state == Placement::State::Migrating) {
        options |= EnqueueOptions::Migrated;
    }

    // No schedule refuses an enqueue: Fair::enqueue_thread() answers only Ok.
    [[maybe_unused]]
    auto const status = enqueue_thread(thread, options);
    DEBUG_ASSERT(Status::Ok == status);
    // |this| is not necessarily the running CPU -- do_unpark_thread() enqueues into the target's
    // queue from the waker -- which is why the CPU comes from m_run_queue and not from Cpu::id().
    placement.mark_queued(m_run_queue.m_which_cpu);
}

auto Scheduler::deactivate_thread(Thread *thread, DequeueOptions options) -> void {
    DEBUG_ASSERT(thread->is_state_sleeping() == false);

    m_canary.verify<Self>();

    thread->scheduler_state().m_placement.mark_migrating();

    // Without DequeueOptions::Sleep no schedule delays a dequeue (Fair delays
    // only a sleeper's, try_to_delay_dequeue()), so the thread is off the
    // queue when this returns, as Migrating promises.
    [[maybe_unused]]
    auto const status = dequeue_thread(thread, options);
    DEBUG_ASSERT(Status::Ok == status, "a dequeue for a migration was delayed");
}

auto Scheduler::Current::park_thread(Thread *curr) -> void {
    auto &self = Scheduler::Current::get();
    self.m_canary.verify<Self>();

    DEBUG_ASSERT(self.m_run_queue.m_which_cpu == Cpu::id());
    DEBUG_ASSERT(curr == self.m_run_queue.m_curr_thread);
    DEBUG_ASSERT(curr->state() & (Thread::State::Parked | Thread::State::Sleeping));

    self.reschedule_common(curr, Mode::Regular);
}

/// `this` is the *target* CPU's scheduler, which is usually not the running
/// one: unpark_thread() selects a CPU for the thread and then reaches into
/// that CPU's run queue from here. The queue is protected by its own lock,
/// held by the caller, which is what makes the remote insert safe; there used to be a
/// `which_cpu == Cpu::id()` assertion at the top instead, and it held only
/// because select_target_cpu() could never answer anything but CPU 0 -- the
/// first thread placed on a secondary killed the boot on it.
///
/// The insert happens on the waker's CPU, under the target's run queue lock
/// (with_target_rq()), and the target CPU is told about it afterwards through
/// reschedule_mask(), never by running any of this on it.
auto Scheduler::do_unpark_thread(Thread *thread, UnparkOptions options, CpuMask const &told)
    -> CpuMask {
    DEBUG_ASSERT(thread != m_run_queue.m_curr_thread);

    // Every state a thread can be woken out of, not only the two a wait queue
    // produces. Thread::resume() unparks from Initial (a thread that has never
    // run -- this is how start_kernel()'s "laborer" and every other spawned
    // thread first reach a run queue) and from Suspend; the wait queues unpark
    // from Parked and Sleeping. The assertion used to name only the latter
    // pair, so the first resume() of the boot tripped it, and a resume() from
    // Suspend would have too.
    //
    // Being woken is what moves a thread to Ready, whichever non-running
    // state it came from.
    using enum Thread::State;
    DEBUG_ASSERT(thread->state() & (Initial | Suspend | Parked | Sleeping));

    m_canary.verify<Self>();

    auto const enqueue_control = EnqueueOptions::WakeUp;

    thread->set_state_ready();
    activate_thread(thread, enqueue_control);

    auto const to_tell = cpus_to_tell(*thread, told);

    thread->scheduler_state().schedule()->on_thread_unpark(m_run_queue, thread);
    return to_tell;
}

auto Scheduler::cpus_to_tell(Thread &thread, CpuMask const &told) -> CpuMask {
    auto const here = m_run_queue.m_which_cpu;
    auto *const curr = m_run_queue.m_curr_thread;
    auto const preempt = preempt_if_needed(thread);

    CpuMask to_tell;
    if (preempt) {
        to_tell.set(here);
    }
    auto &waiter = preempt && !curr->is_idle_thread() ? *curr : thread;
    if (auto const idle = Balancer::idle_cpu_for(waiter, here, told)) {
        to_tell.set(*idle);
    }
    return to_tell;
}

/// The one place a change to a queue turns into a request to pick again. It runs on whichever CPU
/// made the change and reads the *target* CPU's running thread under that CPU's run queue lock.
///
/// An idle CPU always picks again. So does one whose running thread is of a lower discipline, a
/// later enumerator of Discipline outranking an earlier one, and one of a higher discipline never
/// does.
///
/// Within a discipline the answer is the discipline's (evaluate_preempt()), told whether the thread
/// came or what weight it had: it is not worked out here from the weights, as what a weight means to
/// the order of the queue, and what a reschedule does to the running thread, are its to say. With
/// SCHED_UNPARK_PREEMPT off a thread that came is not asked about.
auto Scheduler::preempt_if_needed(Thread &thread, ustl::Option<Weight> const old_weight) -> bool {
    auto *const curr = m_run_queue.m_curr_thread;
    auto const theirs = curr->scheduler_state().discipline();
    auto const ours = thread.scheduler_state().discipline();
    if (curr->is_idle_thread() || ours > theirs) {
        return true;
    }
    if (ours < theirs) {
        return false;
    }
    if constexpr (!SCHED_UNPARK_PREEMPT) {
        if (!old_weight) {
            return true;
        }
    }
    return thread.scheduler_state().schedule()->evaluate_preempt(m_run_queue, curr, &thread,
                                                                 old_weight);
}

/// The Active bit is the gate with_target_rq() reads under the target's run queue
/// lock before a thread is placed there; clearing it under this CPU's lock
/// means a placement either landed before -- and the thread is in the queue
/// walked below -- or sees the CPU inactive and, if the thread has an Active
/// CPU to go to, goes there.
///
/// The lock is dropped around each move: with_target_rq() takes
/// the target's run queue lock, and holding two run queue locks at once is
/// what two CPUs moving threads at each other would deadlock on. The thread
/// is Migrating in between, as for Migrator::move_queued_thread().
auto Scheduler::Current::deactivate() -> void {
    DEBUG_ASSERT(arch::irqs_disabled());
    auto &self = get();
    self.m_canary.verify<Self>();
    DEBUG_ASSERT(self.m_run_queue.m_curr_thread == self.m_idle_thread,
                 "a CPU is taken offline by its idle thread");

    {
        Guard<SpinLock, IrqSave> guard{self.get_lock()};
        self.set_state(State::Active, false);
    }

    // A thread may move when its affinity names an active CPU; one that may
    // run only here is not touched, and stays queued. Found in the queue
    // itself, from the head, afresh each time round: the lock is let go for
    // each move, and the queue may change meanwhile (a kill takes a thread
    // out), so no position in it is kept across rounds. Nothing joins it --
    // Active is clear -- so every round moves one thread, and the loop ends
    // once none left may go.
    //
    // Every CPU a thread went to is told, as a wakeup tells the CPU it
    // places a thread on: one that is idle sleeps until something wakes it,
    // and with no tick that could be its next timer, a second away.
    CpuMask moved_to;
    for (;;) {
        Thread *thread = nullptr;
        {
            RunQueueGuard guard{self};
            self.m_run_queue.for_each_thread([&thread](Thread &queued) {
                auto const elsewhere =
                    queued.scheduler_state().cpu_affinity().get_available_mask(peek_active_mask());
                if (elsewhere.none()) {
                    return true;
                }
                thread = &queued;
                return false;
            });
            if (thread == nullptr) {
                break;
            }
            // Queued on the CPU that is running this, which is past every switch it made.
            DEBUG_ASSERT(!thread->scheduler_state().on_cpu());
            self.deactivate_thread(thread, DequeueOptions::None);
        }
        with_target_rq(thread, Balancer::select_target_cpu(thread),
                       [thread, &moved_to](RunQueueGuard &guard) {
                           auto &target = guard.scheduler();
                           target.m_run_queue.m_rqlock.assert_held();
                           target.activate_thread(thread, EnqueueOptions::None);
                           moved_to |= target.cpus_to_tell(*thread, moved_to);
                       });
    }
    reschedule_mask(moved_to);
}

// One lock at a time, as deactivate() moves: no order of two run queue locks is defined, and two
// CPUs pulling from each other would deadlock on the first that took both. Between the two, a thread
// is Migrating and in neither queue; set_cpu_affinity() and Pi::common() wait that out
// (with_thread_rq()), so a mask that excludes this CPU, installed after the walk checked it, moves
// the thread again once it is queued here.
auto Scheduler::pull_queued(CpuNum const source, PullBudgetFor const &budget_for)
    -> ustl::Option<usize> {
    m_canary.verify<Self>();
    // A caller switched out between the two steps would leave the threads on no queue for as long
    // as it waits to run again. Interrupts are not held off.
    AutoPreemptDisabler const no_preemption;
    auto const here = m_run_queue.m_which_cpu;

    // The threads taken from the source, between its queue and this one.
    std::array<Thread *, sched_domain::MAX_BATCH> batch{};
    usize count = 0;
    {
        auto &victim = Current::get(source);
        RunQueueGuard guard{victim};
        if (!victim.is_state_active()) {
            return ustl::none();
        }
        auto budget = budget_for(victim.num_runnable(), victim.load());
        if (!budget) {
            return ustl::none();
        }

        // In the order the discipline's queue walks (first in, first out for round-robin, by
        // deadline for Fair). Only a Ready one: Fair's delayed dequeue leaves a thread that is not
        // runnable in its tree until its lag runs out.
        usize scanned = 0;
        victim.m_run_queue.for_each_thread([&](Thread &queued) {
            // The walk is cut at MAX_SCAN threads whatever they are: it is done with the source's
            // lock held and interrupts off.
            scanned += 1;
            auto const more = scanned < sched_domain::MAX_SCAN;
            // One the source is still switching away from is left to it, as is the one it has
            // named to run next (a directed yield).
            if (&queued == victim.m_run_queue.m_next_thread || !queued.is_state_ready() ||
                queued.scheduler_state().on_cpu()) {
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

        // Off the queue after the walk, not during it.
        for (usize i = 0; i < count; ++i) {
            victim.deactivate_thread(batch[i], DequeueOptions::None);
        }
    }
    if (count == 0) {
        return ustl::none();
    }

    bool queued_here = false;
    {
        RunQueueGuard guard{*this};
        // Checked under the lock that deactivate() takes to clear Active: a thread queued on a CPU
        // that went offline would not run.
        if (is_state_active()) {
            for (usize i = 0; i < count; ++i) {
                activate_thread(batch[i], EnqueueOptions::None);
            }
            queued_here = true;
        }
    }

    if (!queued_here) {
        CpuMask moved_to;
        for (usize i = 0; i < count; ++i) {
            auto *const moved = batch[i];
            with_target_rq(moved, Balancer::select_target_cpu(moved),
                           [moved, &moved_to](RunQueueGuard &guard) {
                               auto &target = guard.scheduler();
                               target.m_run_queue.m_rqlock.assert_held();
                               target.activate_thread(moved, EnqueueOptions::None);
                               moved_to |= target.cpus_to_tell(*moved, moved_to);
                           });
        }
        reschedule_mask(moved_to);
        return usize{0};
    }

    // A CPU that is halted looks at its queue when something wakes it. Nothing is asked of the
    // caller's own: if it was idle the caller is its idle loop, which acts on the count.
    if (here != Cpu::id()) {
        reschedule_mask(CpuMask::of(here));
    }
    return count;
}

auto Scheduler::Current::num_kept(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_KEPT.get(cpu));
}

auto Scheduler::Current::reactivate() -> void {
    DEBUG_ASSERT(arch::irqs_disabled());
    auto &self = get();
    Guard<SpinLock, IrqSave> guard{self.get_lock()};
    self.set_state(State::Active, true);
}

auto Scheduler::Current::preempt(Thread *curr) -> void {
    auto &self = Scheduler::Current::get();
    self.m_canary.verify<Self>();
    DEBUG_ASSERT(curr == self.m_run_queue.m_curr_thread);

    // Before the pick, so that it chooses among what was taken.
    if (curr != self.m_idle_thread) {
        Balancer::Current::get().balance_if_due();
    }
    return self.reschedule_common(curr, Mode::Preempt);
}

auto Scheduler::Current::reschedule(Thread *curr) -> void {
    auto &self = Scheduler::Current::get();
    self.m_canary.verify<Self>();
    DEBUG_ASSERT(curr == self.m_run_queue.m_curr_thread);

    // No preemptibility check here any more: the caller's guard has already
    // disabled interrupts and preemption by the time this runs, so the check
    // could only ever fail. Thread::Current::reschedule() makes it first.
    return self.reschedule_common(curr, Mode::Regular);
}

auto Scheduler::Current::idle(Thread *curr) -> void {
    auto &self = Scheduler::Current::get();
    self.m_canary.verify<Self>();
    DEBUG_ASSERT(curr == self.m_run_queue.m_curr_thread);

    return self.reschedule_common(curr, Mode::Idle);
}

auto Scheduler::Current::yield_thread(Thread *current) -> void {
    auto &self = Scheduler::Current::get();
    self.m_canary.verify<Self>();

    DEBUG_ASSERT(current == self.m_run_queue.m_curr_thread);

    // One taking of the lock, so the yield and the pick it leads to see one charge.
    self.reschedule_common(current, Mode::Yield);
}

auto Scheduler::Current::yield_to_thread(Thread *curr, Thread *thread) -> Status {
    auto &self = Scheduler::Current::get();
    self.m_canary.verify<Self>();

    DEBUG_ASSERT(curr == self.m_run_queue.m_curr_thread);

    auto &curr_so = curr->scheduler_state();
    auto &next_so = thread->scheduler_state();

    Status yielded = Status::BadState;
    {
        Guard<SpinLock, IrqSave> guard{self.get_lock()};

        // A thread read as queued here stays so while this lock is held: every way off this queue
        // takes it, and Placement is one value, so no move under way can be read half done. The
        // caller reads as Running and is refused with the rest.
        auto const at = next_so.placement();
        auto const queued_here = at.state == Placement::State::Queued &&
                                 at.cpu == self.m_run_queue.m_which_cpu &&
                                 next_so.runqueue_state().is_active() && thread->is_state_ready();
        if (queued_here && curr_so.discipline() == next_so.discipline()) {
            yielded = curr_so.schedule()->yield_to_thread(self.m_run_queue, curr, thread);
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

/// Nothing to charge here: the reschedule this asks for charges the thread
/// as it takes the lock (RunQueueGuard).
auto Scheduler::Current::on_preemption_deadline() -> void {
    Thread::Current::preemption_state().add_pending();
}

auto Timeslice::evaluate() -> bool {
    return false;
}

} // namespace ours::task