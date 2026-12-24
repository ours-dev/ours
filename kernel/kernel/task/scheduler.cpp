/// Placing a thread on a scheduler goes through two layers, both of which
/// require this scheduler's runqueue lock (`get_lock()`) to be held:
///
///     activate_thread / deactivate_thread  -- residency: which CPU owns it
///     enqueue_thread  / dequeue_thread     -- queueing:  where it sits there
///
/// [enqueue_thread / dequeue_thread]
///
/// The queueing layer. It updates the scheduling clock (unless SkipClock),
/// delegates the actual insertion/removal to the thread's own discipline via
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
/// This layer touches neither half of RunQueueState. TransientState belongs to
/// the residency layer below, and Disposition belongs to the discipline, which
/// calls `RunQueueState::on_enqueue()`/`on_dequeue()` itself.
///
/// Call this layer directly only to re-place a thread on the CPU it already
/// lives on, with no change of residency: Scheduler::Pi re-sorts a thread whose
/// effective profile changed by pairing `Save | SkipClock` with
/// `Restore | SkipClock` (see scheduler-pi.cpp).
///
/// [activate_thread / deactivate_thread]
///
/// The residency layer: the above, plus the TransientState machine that tracks
/// a thread while it is between runqueues.
///
///     deactivate_thread  marks the thread Migrating, then dequeues it. Once it
///                        returns, the thread is on no runqueue and this
///                        scheduler's lock may be dropped.
///     activate_thread    sees a thread that arrives still marked Migrating and
///                        adds EnqueueOptions::Migrated, so the discipline can
///                        distinguish a completed migration from a fresh
///                        wakeup; then enqueues it and marks it Queueing.
///
/// The two are designed to be used as a pair spanning two schedulers -- see
/// Scheduler::Migrator::move_queued_thread (scheduler-migrator.cpp), which
/// deactivates under the old CPU's lock, hands the thread across, and activates
/// under the new CPU's. Migrating is exactly that window. activate_thread is
/// also used alone, by do_unpark_thread, to admit a waking thread.
///
/// Migrating therefore means "runnable, in flight between runqueues", never
/// merely "off the runqueue" -- a blocking thread leaves via the plain
/// dequeue_thread path in reschedule_common and becomes None, not Migrating.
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
    /// Run the callback with the run queue of a scheduler that accepts |thread| locked, and return
    /// its CPU. Retry CPU selection if the target went inactive before the lock was taken.
    template <auto SelectCpu, typename F, typename... Args>
    auto with_target_scheduler(Thread *thread, F f, Args &&...args) -> CpuNum {
        while (true) {
            auto const target_cpu = SelectCpu(thread);
            auto &self = Scheduler::Current::get(target_cpu);

            Guard<SpinLock, IrqSave> guard{self.get_lock()};
            if (self.accepts(*thread)) {
                f(thread, &self, ustl::forward<Args>(args)...);
                return target_cpu;
            }
        }
    }

    GKTL_COUNTER(SCHEDULE_IDLE_PAST, "schedule.idle_past");
    GKTL_COUNTER(SCHEDULE_PREEMPT_PAST, "schedule.preempt_past");
    GKTL_COUNTER(SCHEDULE_YIELD_PAST, "schedule.yield_past");
    GKTL_COUNTER(SCHEDULE_STEAL_LOOKS, "schedule.steal_looks");
    GKTL_COUNTER(SCHEDULE_STEALS, "schedule.steals");
    GKTL_COUNTER(SCHEDULE_STEAL_NS, "schedule.steal_ns");
    GKTL_COUNTER_DEFINE(SCHEDULE_STEAL_MAX_NS, "schedule.steal_max_ns", Max);

    /// Adds the time from its construction to its destruction to the counters
    /// of the time steal_work_from() takes, on whichever way it leaves. The reading
    /// includes about one read of the steady clock.
    class StealTimer final {
      public:
        /// |cpu| is the CPU the time is counted for, which is not always the
        /// CPU that runs it.
        explicit StealTimer(CpuNum const cpu) : m_cpu(cpu), m_start(time::SteadyClock::now()) {}
        StealTimer(StealTimer const &) = delete;
        auto operator=(StealTimer const &) -> StealTimer & = delete;

        ~StealTimer() {
            auto const ns =
                static_cast<isize>(Nanoseconds(time::SteadyClock::now() - m_start).count());
            SCHEDULE_STEAL_NS.add(m_cpu, ns);
            SCHEDULE_STEAL_MAX_NS.max(m_cpu, ns);
        }

      private:
        CpuNum m_cpu;
        decltype(time::SteadyClock::now()) m_start;
    };

    using Transaction = kconcurrent::ChainLockTransaction;

    /// The chain lock transaction of a thread that reschedules, for as long as the reschedule
    /// lasts: every reschedule is made in one, a Guard's or an attempt's, since it carries the
    /// thread's PI lock. Until the switch is over the transaction and that lock are under this CPU's
    /// reserved token, so a walk that meets the lock backs off rather than spins; on the way out, on
    /// whatever CPU that is, they are under the thread's own token again and the transaction is the
    /// active one.
    class TransactionAcrossSwitch {
      public:
        explicit TransactionAcrossSwitch(Thread *const curr)
            : m_pi_lock(curr->get_pi_lock().lock())
            , m_saved(Transaction::save_and_use_reserved_token(Cpu::id())) {
            m_pi_lock.sync_token();
        }

        ~TransactionAcrossSwitch() {
            resume();
        }

        /// Makes the transaction the active one again, under its own token. A thread switched back
        /// to does this before it lets go of the lock it was handed, which its transaction counts.
        auto resume() -> void {
            Transaction::restore(m_saved);
            m_pi_lock.sync_token();
        }

        USTL_NO_MOVEABLE_AND_COPYABLE(TransactionAcrossSwitch);

      private:
        sync::ChainSpinLock &m_pi_lock;
        Transaction::SavedState const m_saved;
    };

    /// One try at the PI lock of the thread about to be switched to, under the reschedule's token.
    auto try_lock_incoming(sync::ChainSpinLock &lock) -> bool {
        return lock.try_acquire() == sync::ChainSpinLock::Result::Ok;
    }

} // namespace

auto Scheduler::trampoline_handoff() -> void {
    auto &self = Scheduler::Current::get();
    self.m_canary.verify<Self>();

    auto const current_thread = Thread::Current::get();
    // A first run has no transaction of its own, and the CPU's slot still names the one of the
    // thread that switched here. The switch hands over two locks, so this makes one that holds
    // them: that is what every other thread switched to resumes in.
    Transaction::restore({});
    {
        Transaction transaction;
        transaction.note_acquired();
        transaction.note_acquired();
        Transaction::finalize();
        auto &own = current_thread->get_pi_lock().lock();
        own.sync_token();

        // Release the two locks handed across the switch -- the previous thread's
        // PI lock (complete_context_switch()) and this thread's own, taken by
        // whoever unparked it -- *before* interrupts come back on. With interrupts
        // enabled first, an interrupt arriving in the gap whose handler takes this
        // thread's PI lock finds it already held by this CPU and dies on
        // `!is_held()`. The scheduler's tick did exactly that, on the first tick
        // of the boot.
        Self::complete_context_switch();
        own.release();
    }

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
            target_cpu = select_target_cpu(thread);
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
    context.m_curr_cpu.store(cpunum, std::memory_order_relaxed);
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

auto Scheduler::accepts(Thread &thread) const -> bool {
    return is_state_active() ||
           thread.scheduler_state().cpu_affinity().get_available_mask(peek_active_mask()).none();
}

/// The check that the CPU still takes threads and the insert are one hold of its run queue lock,
/// the lock deactivate() clears Active under: a wake either lands before, and deactivate() moves
/// the thread on, or sees the CPU inactive and chooses another.
auto Scheduler::place_woken(Thread *thread, UnparkOptions options) -> CpuNum {
    // A preference: the running CPU is taken only if it accepts the thread.
    if (!!(options & UnparkOptions::ThisCpu)) {
        auto &self = Current::get();
        Guard<SpinLock, IrqSave> guard{self.get_lock()};
        if (self.accepts(*thread)) {
            self.do_unpark_thread(thread, options);
            return Cpu::id();
        }
    }
    return with_target_scheduler<select_target_cpu>(
        thread, [options](Thread *const woken, Scheduler *const target) {
            // with_target_scheduler() calls this holding |target|'s lock, and
            // this function's caller holds the PI lock; the analysis follows
            // neither into a lambda.
            woken->get_pi_lock().assert_held();
            target->m_run_queue.m_rqlock.assert_held();
            target->do_unpark_thread(woken, options);
        });
}

/// Unpark don't really cause entry into reschedule routine. It just
/// add a task to the run-queue.
///
/// If the new task added to the run-queue preempts the current task,
/// then the Scheduler::unpark_preempt will call PreemptionState::add_pending()
/// to set preemption flags reschedule() gets called on the nearest possible
/// occasion.
auto Scheduler::unpark_thread(Thread *thread, UnparkOptions options) -> CpuNum {
    DEBUG_ASSERT(thread != Thread::Current::get());

    auto const target_cpu = place_woken(thread, options);
    reschedule_mask(CpuMask::of(target_cpu));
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

        to_resched.set(place_woken(thread, options));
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
    // performed. Every caller reaches this with a lock held that a switch
    // would trip over -- Thread::resume() holds the woken thread's PI lock,
    // which switch_context() is about to take for itself -- and the tick's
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

    // The thread may be sitting on a CPU its new affinity forbids, in which
    // case it has to be moved before it runs again. Checked after the install,
    // because it is the new affinity that decides.
    if (auto const cpu_thread_on = so.curr_cpu(); cpu_thread_on != INVALID_CPU_NUM) {
        if (so.m_affinity.get_available_mask(CpuMask::of(cpu_thread_on)).none()) {
            Scheduler::migrate_thread(thread);
        }
    }
}

auto Scheduler::migrate_thread(Thread *) -> void {}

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

        auto const target_cpu = with_target_scheduler<select_target_cpu>(
            to_migrate, [](Thread *thread, Scheduler *self) { self->finish_transition(thread); });

        to_resched.set(target_cpu);
    }

    reschedule_mask(to_resched);
}

auto Scheduler::finish_transition(Thread *thread) -> void {
    auto &rqs = thread->scheduler_state().runqueue_state();
    DEBUG_ASSERT(rqs.is_transient_state_migrating());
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
    ctx.m_curr_cpu.store(m_run_queue.m_which_cpu, std::memory_order_relaxed);

    ctx.schedule()->set_next_thread(m_run_queue, next);

    // The discipline says how long |next| may run, and that ends at this CPU's
    // preemption deadline, so it is set on every pick, the running thread picked
    // again included, and nothing ticks to see whether the time is up. The idle
    // thread has no slice: an idle CPU is woken by its timers alone.
    if (next == m_idle_thread) {
        m_run_queue.clear_preemption_deadline();
    } else {
        m_run_queue.set_preemption_deadline(ctx.schedule()->slice_left(m_run_queue, next));
    }
}

auto Scheduler::evaluate_next_thread(Thread *curr) -> Thread * {
    auto *const next = pick_and_lock_next_thread(curr);

    // The hand-over. It used to sit in a gktl::defer above the selection, so
    // that it ran on each of the six `return`s the selection has. Straight-line
    // code now: pick_next_thread() has one job and this has the other, and
    // neither reads a variable the other may not have written yet.
    put_prev_thread(curr);
    set_next_thread(next);
    return next;
}

/// The pick, and the PI lock of the thread it picked -- the lock that
/// switch_context() used to take, with this CPU's run queue lock held, as the
/// last thing before the switch.
///
/// That was the first half of a lock-order inversion. A reschedule held the run
/// queue lock and waited for the PI lock of the thread it was about to run;
/// every path that changes a thread holds the thread's PI lock and then takes
/// the run queue lock of the CPU the thread is on, to put the thread back in the
/// queue at its new weight (Scheduler::Pi::common(), and the unpark,
/// the affinity change and the thread's first enqueue before it). With the
/// thread to be run being the one changed, each CPU held what the other waited
/// for, with interrupts off on both: a hang that nothing could break. The test
/// OverrideStress.NoDeadlockWhileTheTargetsSwitch (kernel/tests/
/// override_stress.cpp) makes it happen within a few thousand changes.
///
/// The order that holds now is the one the PI paths have: a PI lock is never
/// waited for with a run queue lock held. The PI lock is tried first, which
/// takes it at no cost when nobody has it, as nearly always. When someone does,
/// the thread is taken out of the queue, the run queue lock is let go of, the
/// PI lock is waited for with nothing else held but |curr|'s own, and the run
/// queue lock is taken back. Whoever held the PI lock and waited for the run
/// queue lock gets it in between, and finishes.
///
/// The thread has to be out of the queue for that wait, for two reasons. Once
/// the run queue lock is dropped another CPU's idle thread may take a queued
/// thread to run it -- and exit it, and free it -- while this CPU spins on its
/// lock, and nothing a lock in the thread can guard against that. And a thread
/// that is out of the queue is one the PI paths know how to treat: they
/// recompute its weight and leave it to this function, which puts it back in
/// at that weight (Scheduler::Pi::common()).
///
/// What was picked before the wait may not be what the queue says now: a
/// weight changed meanwhile, a thread came in. So the pick is made again with
/// the lock back, and the lock taken is kept if the answer is the same thread,
/// and given up if it is not.
///
/// A directed yield's nomination is consumed by the pick, and a repeated pick
/// would not find it, so it is put back when the thread picked is the one it
/// named.
///
/// Returns holding the run queue lock, as it was entered, and the PI lock of
/// the thread returned, unless that is |curr|, whose PI lock the caller holds.
TA_NO_THREAD_SAFETY_ANALYSIS
auto Scheduler::pick_and_lock_next_thread(Thread *curr) -> Thread * {
    auto *const nominated = m_run_queue.m_next_thread;

    // The thread whose PI lock was taken in a round that waited, and is kept
    // if the next round picks it again.
    Thread *locked = nullptr;
    for (;;) {
        auto *const next = pick_next_thread(curr);
        if (next == locked) {
            return next;
        }
        if (locked != nullptr) {
            locked->get_pi_lock().lock().release();
            locked = nullptr;
        }
        if (next == curr) {
            return next;
        }

        auto &pi_lock = next->get_pi_lock().lock();
        if (try_lock_incoming(pi_lock)) {
            return next;
        }

        // The idle thread is never queued, and nobody changes it: what is
        // taken out is only what is in.
        auto &state = next->scheduler_state().runqueue_state();
        auto const was_queued = state.is_active();
        if (was_queued) {
            using enum DequeueOptions;
            [[maybe_unused]]
            auto const dequeued = dequeue_thread(next, Save | SkipClock);
            DEBUG_ASSERT(Status::Ok == dequeued);
        }

        get_lock().lock().release();
        while (!try_lock_incoming(pi_lock)) {
            arch::spin_hint();
        }
        get_lock().lock().acquire();

        if (was_queued) {
            using enum EnqueueOptions;
            [[maybe_unused]]
            auto const enqueued = enqueue_thread(next, Restore | SkipClock);
            DEBUG_ASSERT(Status::Ok == enqueued);
        }
        if (next == nominated) {
            m_run_queue.m_next_thread = next;
        }
        locked = next;
    }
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

    if (curr->is_state_running()) {
        // There are no other runnable threads and |curr| is not parked
        // (|curr| from timeslice expired or an yield). so give it a chance
        // to run again.
        return curr;
    }

    return m_idle_thread;
}

auto Scheduler::complete_context_switch() -> void {
    Self &self = Scheduler::Current::get();

    auto const prev_thread = std::exchange(self.m_run_queue.m_prev_thread, nullptr);
    // Under the reserved token the switch was made with, which the transaction active here, the
    // switched-to thread's, does not have.
    auto &lock = prev_thread->get_pi_lock().lock();
    lock.sync_token();
    lock.release();
}

auto Scheduler::switch_context(Thread *curr, Thread *next) -> void {
    m_run_queue.m_prev_thread = curr;
    m_run_queue.m_curr_thread = next;

    // Make sure that the same aspace doesn't be swaped out, which will
    // lead to flush TLB fully without global pages.
    //
    // Note here we assump that all user address spaces include a duplication
    // of kernel address space.
    mm::VmAspace::switch_aspace(curr->aspace(), next->aspace());

    // The incoming thread's PI lock is held already, taken by the outgoing
    // side in pick_and_lock_next_thread() -- not here, where this CPU's run
    // queue lock is held, and waiting for a PI lock with it held is the
    // inversion that function ends. It travels across the switch: the thread
    // that resumes on the other end finds its own lock held -- the state its
    // caller's guard (or trampoline_handoff(), for a first run) expects to
    // release -- while complete_context_switch() there drops ours. Without
    // it, a thread resumed by a switch released a lock nobody held and died on
    // assert_held().
    next->get_pi_lock().lock().assert_held();

    get_lock().lock().release();
    Thread::switch_thread(curr, next);
}

auto Scheduler::update_runtime() -> void {
    m_run_queue.m_clock_source.update_clock();
}

auto Scheduler::reschedule_common(Thread *curr, Mode mode) -> void {
    DEBUG_ASSERT(SpinLock::num_held() > 0, "Enter {} with spinlocks held", __func__);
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

    auto const is_mode_preempt = Mode::Preempt == mode;
    auto const is_involuntary = is_mode_preempt || curr->is_state_running();

    auto &so = curr->scheduler_state();
    auto &rqs = so.runqueue_state();

    rqs.set_transient_state_rescheduling();

    TransactionAcrossSwitch transaction{curr};

    //
    // IrqSave over interrupts the entry assertion has already seen off, so it
    // saves and later restores "off". The saver belongs to this frame, not to
    // the lock: unguard() below hands the lock to switch_context(), which
    // drops it before the switch, while the saver stays here until this thread
    // is switched back in and returns -- restoring "off" for the caller, whose
    // own guard then restores what it saved.
    Guard<SpinLock, IrqSave> guard{get_lock()};

    // When unparking a thread, in |Scheduler::enqueue_thread| the clock had been updated
    // and send to the clock driver a skip request. Therefore we firstly try to response the
    // possible request.
    m_run_queue.m_clock_source.accept_skip_next_clock_update();
    m_run_queue.m_clock_source.update_clock();
    m_run_queue.m_clock_source.note_clock_updated();

    curr->preemption_state().flush_pending_remote();

    if (Mode::Idle == mode) {
        if (!num_runnable()) {
            // |guard| release point.
            return;
        }
    } else if (!is_involuntary) {
        // The |curr| is sleeping. Off the runqueue entirely -- not `Migrating`,
        // which promises an imminent landing on another CPU's runqueue and
        // would make `activate_thread` mistake the eventual wakeup for a
        // completed migration (see this file's header comment).
        // TODO(SmallHuaZi): dequeue_thread may also return Status::Delayed, in
        // which case |curr| is still on the runqueue and neither None nor
        // Queueing describes it -- it falls through here and keeps the
        // Rescheduling state set above. RunQueueState::TransientState declares
        // a DequeueDelayed for exactly this, but has no setter or predicate for
        // it yet (see context.hpp).
        using enum DequeueOptions;
        if (Status::Ok == dequeue_thread(curr, SkipClock | Sleep)) {
            rqs.set_transient_state_none();
        }
    }

    // The set is |curr|'s lock; it opens for the one of the thread switched to.
    Transaction::restart();
    auto const next = evaluate_next_thread(curr);
    Transaction::finalize();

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
    switch_context(curr, next);

    // A parked thread can resume on a different CPU. Complete the switch
    // using the scheduler of that CPU. A thread running for the first
    // time reaches the same completion from trampoline_handoff().
    transaction.resume();
    Self::complete_context_switch();
}

auto Scheduler::enqueue_thread(Thread *thread, EnqueueOptions options) -> Status {
    m_canary.verify<Self>();

    if (!(options & EnqueueOptions::SkipClock)) {
        m_run_queue.m_clock_source.update_clock();
    }

    auto &so = thread->scheduler_state();
    auto const status = so.schedule()->enqueue_thread(m_run_queue, thread, options);
    if (Status::Ok != status) {
        return status;
    }

    // The thread is on this CPU's queue now, so this is the CPU that owns it.
    // |this| is not necessarily the running CPU -- do_unpark_thread() enqueues
    // into the target's queue from the waker -- which is exactly why the value
    // comes from m_run_queue and not from Cpu::id().
    so.m_curr_cpu.store(m_run_queue.m_which_cpu, std::memory_order_relaxed);

    if (!!(options & EnqueueOptions::Restore)) {
    }

    m_run_queue.m_num_queued_threads += 1;
    m_run_queue.m_total_weight += so.weight();
    return Status::Ok;
}

auto Scheduler::dequeue_thread(Thread *thread, DequeueOptions options) -> Status {
    m_canary.verify<Self>();

    if (!(options & DequeueOptions::SkipClock)) {
        m_run_queue.m_clock_source.update_clock();
    }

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

    auto &rqs = thread->scheduler_state().runqueue_state();
    if (rqs.is_transient_state_migrating()) {
        options |= EnqueueOptions::Migrated;
    }

    // No schedule refuses an enqueue: Fair::enqueue_thread() answers only Ok.
    [[maybe_unused]]
    auto const status = enqueue_thread(thread, options);
    DEBUG_ASSERT(Status::Ok == status);
    rqs.set_transient_state_queueing();
}

auto Scheduler::deactivate_thread(Thread *thread, DequeueOptions options) -> void {
    DEBUG_ASSERT(thread->is_state_sleeping() == false);

    m_canary.verify<Self>();

    auto &rqs = thread->scheduler_state().runqueue_state();
    rqs.set_transient_state_migrating();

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
/// one: place_woken() selects a CPU for the thread and then reaches into
/// that CPU's run queue from here. The queue is protected by its own lock,
/// held by the caller, which is what makes the remote insert safe; there used
/// to be a `which_cpu == Cpu::id()` assertion at the top instead, and it held only
/// because select_target_cpu() could never answer anything but CPU 0 -- the
/// first thread placed on a secondary killed the boot on it.
///
/// The insert happens on the waker's CPU, and the target CPU is told about it
/// afterwards through reschedule_mask(), never by running any of this on it.
auto Scheduler::do_unpark_thread(Thread *thread, UnparkOptions options) -> void {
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

    if constexpr (SCHED_UNPARK_PREEMPT) {
        unpark_preempt(thread, options);
    }

    thread->scheduler_state().schedule()->on_thread_unpark(m_run_queue, thread);
}

/// Asks whether the thread just inserted should preempt what the target CPU is
/// running. Like do_unpark_thread(), which is its only caller, this runs on the
/// waker's CPU and reads the *target* CPU's rq under that CPU's run queue
/// lock.
auto Scheduler::unpark_preempt(Thread *thread, UnparkOptions options) -> void {
    auto const current_thread = m_run_queue.m_curr_thread;
    auto const x_discipline = thread->scheduler_state().discipline();
    auto const y_discipline = current_thread->scheduler_state().discipline();

    auto &preemption_state = current_thread->preemption_state();
    if (x_discipline == y_discipline) {
        // To the same discipline, preemption depends on its internal implementation.
        // Fair answers Unimplemented today: a thread woken into the running
        // thread's own discipline never preempts it and waits for its tick
        // (docs/repairs/260917/kernel-task-sched.md, item 2). There is nothing
        // else in the answer to act on.
        auto _ = thread->scheduler_state().schedule()->unpark_preempt(m_run_queue, current_thread,
                                                                      thread, options);
    } else if (x_discipline > y_discipline) {
        // A later enumerator of Discipline outranks an earlier one: Deadline
        // outranks Normal. This used to compare the addresses of the two
        // disciplines' shared instances, whose order the linker decided.
        m_run_queue.mark_preempt_pending();
    }

    // The queue event has occurred. Therefore there is none of need to process
    // meaningless clock update.
    if (preemption_state.has_preempt_request()) {
        m_run_queue.m_clock_source.request_skip_next_clock_update();
    }
}

auto Scheduler::select_target_cpu(Thread *thread) -> CpuNum {
    DEBUG_ASSERT(thread);

    auto &se = thread->scheduler_state();

    // Only ask a discipline that is implemented. "No discipline" and "the
    // discipline has no preference" want the same answer, and the fallback below
    // already is that answer.
    auto target_cpu = INVALID_CPU_NUM;
    if (auto const schedule = se.schedule_if_any()) {
        target_cpu = schedule->select_target_cpu(thread, Cpu::online_mask());
    }
    if (target_cpu != INVALID_CPU_NUM) {
        return target_cpu;
    }

    // The following is a fallback strategy: pick the least loaded scheduler.
    //
    // Load is the run queue's depth, `num_queued_threads`, which enqueue and
    // dequeue keep up to date. It used to be `total_expected_runtime`, a field
    // of RunQueue that nothing in the tree ever writes -- so every comparison
    // was 0 > 0 and the answer was always the lowest-numbered candidate.
    // Nothing showed until the secondaries came up: with one CPU online the
    // degenerate answer is also the right one. With four, every thread the
    // kernel ever created still went to CPU 0 while three CPUs idled.
    //
    // Another CPU's counter is read without its run queue lock. That is
    // deliberate: the number is a hint that a migration or a re-selection may
    // invalidate a moment later anyway, and taking three remote run queue
    // locks to place one thread would cost more than the occasional
    // misplacement.
    auto const pick_least_loaded = [](CpuMask const &candidates) -> CpuNum {
        auto best_cpu = INVALID_CPU_NUM;
        auto best_load = usize{0};
        // The incumbent's load is carried, not re-read. Reading it again per
        // candidate doubles the remote loads, and each one pulls in a
        // scheduler cacheline that its owning CPU dirties on every enqueue and
        // dequeue -- so the redundant half is pure coherence traffic on the
        // wakeup path.
        candidates.for_each([&best_cpu, &best_load](CpuNum cpunum) {
            auto const load = Scheduler::Current::get(cpunum).num_runnable();
            if (best_cpu == INVALID_CPU_NUM || load < best_load) {
                best_cpu = cpunum;
                best_load = load;
            }
        });
        return best_cpu;
    };

    auto &affinity = se.cpu_affinity();

    // The Active mask is tried first, and not merely because an inactive
    // scheduler is one that has not declared itself ready for threads:
    // with_target_scheduler() retries until it locks one that accepts the thread.
    // Repeatedly choosing an inactive CPU could livelock it.
    target_cpu = pick_least_loaded(affinity.get_available_mask(peek_active_mask()));
    if (target_cpu != INVALID_CPU_NUM) {
        return target_cpu;
    }

    // Nothing is Active anywhere. On the boot path that is the ordinary state
    // and not an error: task::init() walks cpu_possible_mask() building every
    // CPU's idle thread, and Scheduler::Current::set_active(true) only runs
    // once that loop has finished, so the whole of early thread creation
    // happens against an empty Active mask. The intersection above came back
    // empty because the mask it intersected with was empty, not because the
    // thread is unrunnable somewhere.
    //
    // So widen to the online mask and prefer the CPU the thread starts from --
    // where it last ran, or, for one that has never run, the CPU creating it.
    // That is the answer `starting_cpu` was computed for before this fallback
    // was left half-written: with no better idea, leave a thread where it
    // already is. The unpark path can choose again when the thread becomes
    // runnable.
    auto const last_cpu = se.last_cpu();
    auto const starting_cpu = last_cpu == INVALID_CPU_NUM ? Cpu::id() : last_cpu;

    // Widening the candidates must not widen the affinity: `starting_cpu` is a
    // preference, never a licence to ignore a hard pin, so it is only taken
    // when the thread is actually permitted there.
    auto const permitted_mask = affinity.get_available_mask(Cpu::online_mask());
    if (permitted_mask.test(starting_cpu)) {
        return starting_cpu;
    }

    target_cpu = pick_least_loaded(permitted_mask);

    // Now a genuine error rather than a bring-up artifact: the thread's hard
    // affinity excludes every online CPU, so there is nowhere it may run.
    DEBUG_ASSERT(target_cpu != INVALID_CPU_NUM, "At least one CPU was assigned to us");
    return target_cpu;
}

/// The Active bit is the gate accepts() reads under the target's run queue
/// lock before a thread is placed there; clearing it under this CPU's lock
/// means a placement either landed before -- and the thread is in the queue
/// walked below -- or sees the CPU inactive and, if the thread has an Active
/// CPU to go to, goes there.
///
/// The lock is dropped around each move: with_target_scheduler() takes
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
            Guard<SpinLock, IrqSave> guard{self.get_lock()};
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
            self.deactivate_thread(thread, DequeueOptions::SkipClock);
        }
        moved_to.set(with_target_scheduler<select_target_cpu>(
            thread, [](Thread *const moved, Scheduler *const target) {
                // with_target_scheduler() calls this holding |target|'s
                // lock, which the analysis cannot follow into a lambda.
                target->m_run_queue.m_rqlock.assert_held();
                target->activate_thread(moved, EnqueueOptions::None);
                target->unpark_preempt(moved, UnparkOptions::None);
            }));
    }
    reschedule_mask(moved_to);
}

auto Scheduler::Current::num_steal_looks(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEAL_LOOKS.get(cpu));
}

auto Scheduler::Current::num_steals(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEALS.get(cpu));
}

auto Scheduler::Current::steal_nanoseconds(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEAL_NS.get(cpu));
}

auto Scheduler::Current::longest_steal_nanoseconds(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEAL_MAX_NS.get(cpu));
}

/// A pull for this CPU, from the tiers of its scheduling domains
/// (domains_of()), the nearest first: in each, the CPU with the most load among
/// those that hold as many threads as the policy asks for a tier of its kind
/// (StealPolicy; nothing at all when it has stealing off), and of its threads as
/// much as brings this CPU up to the mean (sched_domain::pull_amount()), or the
/// one thread that is waiting when the mean is not above the victim and this CPU
/// has nothing to run. The hold-one-lock-at-a-time shape is deactivate()'s: no
/// order of run queue locks is defined, and two CPUs stealing from each other
/// would deadlock on the first one that took both. Nothing in it depends on
/// which CPU runs it: no lock is held on entry, the counters are this CPU's
/// whoever bumps them, and the wake-up that the threads need is asked for at the
/// end.
///
/// The caller may be preempted, so the call holds preemption off from its first
/// step to its last: a caller switched out between the two steps would leave
/// the threads on no queue for as long as it waits to run again, a slice at
/// least. Interrupts are not held off (the idle thread, which calls it with
/// them off, has the shorter window of deactivate(); any other caller takes the
/// few interrupts that land between the two locks).
///
/// While the thread is Migrating it is in neither queue, and its m_curr_cpu
/// still names the victim. That is the window deactivate() has between its two
/// locks, and this one is as long. What can reach the thread meanwhile is not
/// kept out by it: set_cpu_affinity() installs a mask without any run queue
/// lock, so a mask that excludes this CPU, installed after the walk below
/// checked it, leaves the thread queued here; and the priority-inheritance walk
/// (Scheduler::Pi::common()) asks is_settled_on() under the victim's lock and
/// waits for the move to end. The hole in the affinity is open for deactivate()
/// too (item 25 of docs/repairs/261103/kernel-task-sched.md).
///
/// Two calls at once for one thief are not serialised: each takes the thief's
/// load as it was before either took anything, so together they can take up to
/// twice what the mean calls for (item 36 of the same document). Today the
/// thief's own idle thread is the only caller outside the tests; a balancer
/// serialises its calls for a thief, or the function does.
auto Scheduler::steal_work_from(CpuMask const &victims) -> usize {
    m_canary.verify<Self>();
    // A CPU that is not active takes nothing: it is going offline, or has not
    // started, and what it took would wait on a queue nobody serves.
    if (!StealPolicy::enabled() || !is_state_active()) {
        return 0;
    }
    // Declared before the timer, so it is released after the timer has read
    // the clock: a preemption it lets in is not part of the look. Cpu::id() is
    // also the CPU the caller is on from here to the end.
    AutoPreemptDisabler const no_preemption;
    auto const here = m_run_queue.m_which_cpu;
    SCHEDULE_STEAL_LOOKS.add(here, 1);
    StealTimer const timer{here};

    auto const here_load = load();
    // Nothing queued and nothing running: the idle thread is not in the weight.
    // Read once; a thread that arrives meanwhile makes the answer stale, and a
    // stale "idle" costs one thread taken that did not strictly fit.
    auto const here_is_idle = !(Weight{} < here_load);

    // The threads taken from one victim, between its queue and this one.
    std::array<Thread *, sched_domain::MAX_BATCH> batch{};

    // Detaches into |batch| the threads that may run here from |victim_cpu|'s
    // queue, as many as the victim's load above |average| and this CPU's below
    // it call for, and answers how many.
    auto const detach_from = [&](CpuNum const victim_cpu, usize const min_runnable,
                                 usize const tier_batch, Weight const &average) -> usize {
        auto &victim = Current::get(victim_cpu);
        Guard<SpinLock, IrqSave> guard{victim.get_lock()};
        // What chose the victim was read without its lock: another CPU may
        // have taken from it since, and two CPUs that read the same load must
        // not both take what only one's worth was above the mean. So the count
        // and the amount are asked again, of the load as it is now. The count
        // is what guarantees a thread waiting behind the one it runs, and so
        // that the amount may be none: a mean that is raised by load that
        // cannot move (a heavy thread elsewhere, pinned threads of a nearer
        // tier) does not send an idle CPU back to halt with that thread
        // waiting.
        if (!victim.is_state_active() || victim.num_runnable() < min_runnable) {
            return 0;
        }
        auto const amount = sched_domain::pull_amount(here_load, victim.load(), average);

        // Threads of the victim's queue, in the order the discipline's queue
        // walks (first in, first out for round-robin, by deadline for Fair). Only
        // a Ready one: Fair's delayed dequeue leaves a thread that is asleep,
        // parked, suspended or dead in its tree until its lag runs out, and that
        // is not a thread to run. Not the thread the victim has nominated to run
        // next (a directed yield), and not one pinned to the victim. Which of
        // them to take is the budget's: see sched_domain::PullBudget.
        auto max_batch = tier_batch;
        if (max_batch > batch.size()) {
            max_batch = batch.size();
        }
        sched_domain::PullBudget<Weight> budget{amount, max_batch, here_is_idle};
        usize count = 0;
        usize scanned = 0;
        victim.m_run_queue.for_each_thread([&](Thread &queued) {
            // The walk is cut at MAX_SCAN threads whatever they are: it is done
            // with the victim's lock held and interrupts off.
            scanned += 1;
            auto const more = scanned < sched_domain::MAX_SCAN;
            if (&queued == victim.m_run_queue.m_next_thread || !queued.is_state_ready()) {
                return more;
            }
            auto const may_run_here = queued.scheduler_state()
                                          .cpu_affinity()
                                          .get_available_mask(peek_active_mask())
                                          .test(here);
            if (!may_run_here) {
                return more;
            }
            if (budget.offer(queued.scheduler_state().weight())) {
                batch[count] = &queued;
                count += 1;
            }
            return more && !budget.done();
        });

        // Off the queue after the walk, not during it. The first dequeue reads
        // the victim's clock, which was last read when it last scheduled, up to
        // a slice ago: it charges the victim's running thread and records the
        // lag of the one that leaves against that reading. The rest follow it.
        auto options = DequeueOptions::None;
        for (usize i = 0; i < count; ++i) {
            victim.deactivate_thread(batch[i], options);
            options = DequeueOptions::SkipClock;
        }
        return count;
    };

    // Each tier in turn, nearest first, until one gives a thread. The mean is
    // over this CPU and every CPU of the tiers so far, so a CPU that a nearer
    // tier already looked at counts in the mean of the farther one. The loads
    // are hints, read without the CPUs' locks, as select_target_cpu() reads the
    // count. A tier lists every CPU that may ever exist, so it is cut to the
    // ones active now.
    auto total = here_load;
    usize cpus = 1;
    usize taken = 0;
    for (auto const &domain: domains_of(here).view()) {
        // The policy is read once for the tier: a setting changed meanwhile is
        // taken at the next look.
        auto const min_runnable = StealPolicy::min_runnable(domain.kind);
        auto const tier_batch = StealPolicy::max_batch(domain.kind);
        auto victim_cpu = INVALID_CPU_NUM;
        Weight busiest{};
        (domain.span & peek_active_mask() & victims).for_each([&](CpuNum const cpu) {
            auto const &other = Current::get(cpu);
            auto const load = other.load();
            total += load;
            cpus += 1;
            if (other.num_runnable() >= min_runnable && busiest < load) {
                busiest = load;
                victim_cpu = cpu;
            }
        });
        if (victim_cpu == INVALID_CPU_NUM) {
            continue;
        }
        taken = detach_from(victim_cpu, min_runnable, tier_batch, total / static_cast<i64>(cpus));
        if (taken != 0) {
            break;
        }
    }
    if (taken == 0) {
        return 0;
    }

    bool queued_here = false;
    {
        Guard<SpinLock, IrqSave> guard{get_lock()};
        // Checked under the lock that deactivate() takes to clear Active: if
        // this CPU went offline since the look began, the threads are not
        // queued here, where nothing would run them.
        if (is_state_active()) {
            auto options = EnqueueOptions::None;
            for (usize i = 0; i < taken; ++i) {
                activate_thread(batch[i], options);
                options = EnqueueOptions::SkipClock;
            }
            queued_here = true;
        }
    }

    if (!queued_here) {
        CpuMask moved_to;
        for (usize i = 0; i < taken; ++i) {
            moved_to.set(with_target_scheduler<select_target_cpu>(
                batch[i], [](Thread *const moved, Scheduler *const target) {
                    // with_target_scheduler() calls this holding |target|'s
                    // lock, which the analysis cannot follow into a lambda.
                    target->m_run_queue.m_rqlock.assert_held();
                    target->activate_thread(moved, EnqueueOptions::None);
                    target->unpark_preempt(moved, UnparkOptions::None);
                }));
        }
        reschedule_mask(moved_to);
        return 0;
    }
    SCHEDULE_STEALS.add(here, static_cast<isize>(taken));

    // A CPU that is halted looks at its queue when something wakes it, so a
    // thief that is not the caller's CPU is asked to reschedule, through the
    // caller's batching of requests as any wake-up is. Nothing is asked of the
    // caller's own CPU. If it was idle the caller is its idle loop, which acts
    // on the count; if it was running something, what it took waits its turn
    // behind it, as what any other CPU queued there would.
    if (here != Cpu::id()) {
        reschedule_mask(CpuMask::of(here));
    }
    return taken;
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

    auto &so = current->scheduler_state();
    {
        // The runqueue lock has to be dropped before reschedule_common(): that
        // routine takes get_lock() itself and hands it on to switch_context().
        // SpinLock is not reentrant, so holding it across the call spins this
        // CPU on its own lock forever. yield_to_thread() below has always
        // scoped its guard this way; this one did not, and the inverted
        // TA_REQUIRE(get_lock()) on reschedule_common() kept the analysis
        // from noticing.
        Guard<SpinLock, IrqSave> guard{self.get_lock()};

        self.m_run_queue.m_clock_source.update_clock();
        so.schedule()->yield_thread(self.m_run_queue, current);
        self.m_run_queue.m_clock_source.request_skip_next_clock_update();
    }

    self.reschedule_common(current, Mode::Regular);
}

auto Scheduler::Current::yield_to_thread(Thread *curr, Thread *thread) -> Status {
    auto &self = Scheduler::Current::get();
    self.m_canary.verify<Self>();

    DEBUG_ASSERT(curr == self.m_run_queue.m_curr_thread);

    // The caller runs, so it is queued nowhere, and its PI lock is held.
    if (thread == curr) {
        return Status::BadState;
    }

    auto &curr_so = curr->scheduler_state();
    auto &next_so = thread->scheduler_state();

    Status yielded;
    {
        Guard<SpinLock, IrqSave> guard{self.get_lock()};

        // Where |thread| is and whether it is queued hold still only under its
        // PI lock: without it, another CPU that wakes it writes them as we
        // read. The transaction's set is |curr|'s lock; it opens for that one,
        // as a reschedule opens it for the thread it switches to. Only tried,
        // since the order is the PI lock first and this CPU's is held already.
        yielded = Status::BadState;
        Transaction::restart();
        auto &pi_lock = thread->get_pi_lock().lock();
        if (try_lock_incoming(pi_lock)) {
            pi_lock.assert_held();
            auto const queued_here = next_so.is_settled_on(self.m_run_queue.m_which_cpu) &&
                                     next_so.runqueue_state().is_active() &&
                                     thread->is_state_ready();
            if (queued_here && curr_so.discipline() == next_so.discipline()) {
                yielded = curr_so.schedule()->yield_to_thread(self.m_run_queue, curr, thread);
            }
            pi_lock.release();
        }
        Transaction::finalize();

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
/// as it puts it back (put_prev_thread()).
auto Scheduler::Current::on_preemption_deadline() -> void {
    Thread::Current::preemption_state().add_pending();
}

auto Timeslice::evaluate() -> bool {
    return false;
}

} // namespace ours::task