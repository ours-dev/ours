#include <ours/cpu.hpp>
#include <ours/dpc.hpp>
#include <ours/ipi_event.hpp>
#include <ours/ipi_service.hpp>
#include <ours/koid.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/vmm.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer.hpp>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/auto_interrupt_enabler.hpp>
#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>
#include <gktl/defer.hpp>
#include <gktl/init_hook.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ktl/rwonce.hpp>
#include <logz4/log.hpp>

namespace {
GKTL_COUNTER(THREAD_SPAWN_COUNT, "thread.spawn");
GKTL_COUNTER(THREAD_JOIN_COUNT, "thread.join");
GKTL_COUNTER(THREAD_RESUME_COUNT, "thread.resume");
// Threads that stopped for a suspend(), not the requests: one may be taken back, or overtaken by a
// kill, before its thread meets it.
GKTL_COUNTER(THREAD_SUSPEND_COUNT, "thread.suspend");
GKTL_COUNTER(THREAD_DESTROY_COUNT, "thread.destroy");
} // namespace

namespace ours::task {
using sync::SpinLock;

using mm::ObjectCache;

static ObjectCache<Thread> THREAD_CACHE;

INIT_CODE
static auto init_thread_cache() -> void {
    if (Status::Ok != THREAD_CACHE.init("ThreadCache", mm::MemCache::Options::Folio)) {
        panic("Failed to create the object cache for Thread");
    }
    log::trace("ThreadCache has been created");
}
GKTL_INIT_HOOK(ThreadCacheInit, init_thread_cache, gktl::InitLevel::Heap);

/// Related with global thread list
lockdep::Lock<sync::SpinLock> Thread::SPAWNED_THREADS_LOCK{
    lockdep::lock_class<struct SpawnedThreadsLock, lockdep::ValidationOptions::Leaf>()};
decltype(Thread::SPAWNED_THREADS) Thread::SPAWNED_THREADS;

auto to_string(Thread::State state) -> char const * {
    switch (state) {
        case Thread::State::Running:
            return "Running";
        case Thread::State::Ready:
            return "Ready";
        case Thread::State::Dead:
            return "Dead";
        case Thread::State::Suspended:
            return "Suspended";
        case Thread::State::Dying:
            return "Dying";
        case Thread::State::Initial:
            return "Initial";
        case Thread::State::Parked:
            return "Parked";
    }
    return "?";
}

Thread::Thread(KoId tid, char const *name, BaseProfile const &profile)
    // Initializer order follows the member declaration order in thread.hpp.
    : m_arch_thread()
    , m_name(name)
    , m_aspace()
    , m_user_callbacks(nullptr)
    , m_stack()
    , m_tid(tid)
    , m_flags()
    , m_state(State::Initial)
    , m_signals()
    , m_scheduler_state(profile)
    , m_preemption_state()
    , m_task_state()
    , m_waiter_state()
    , m_alloc_state()
    , m_owned_wait_queues()
    , m_spawned_hook()
    , m_migrating_hook()
    , m_unpark_hook() {
    THREAD_SPAWN_COUNT.add(1);
}

Thread::~Thread() {
    THREAD_DESTROY_COUNT.add(1);
}

auto Thread::create_first(KoId tid, char const *name, BaseProfile const &profile, Self *self)
    -> void {
    DEBUG_ASSERT(self);

    new (self) Self(tid, name, profile);

    // Adopts the stack this code is already running on rather than allocating
    // one. Everything spawn_etc() does past this point -- the task state, the
    // arch context, the scheduler hook -- describes a thread that has yet to
    // start, and none of it applies to one that is already mid-execution.
    self->m_stack.init_first();

    // Preemption stays off for the whole of the boot thread's life: the scheduler never learns of
    // it, and until task::init() there is none to preempt into. What is asked for meanwhile is this
    // CPU's request, which the idle thread takes as it turns its own preemption on.
    self->set_state_running();
    self->m_preemption_state.disable_preemption();

    // IrqSave, as every holder of this lock must: see its declaration.
    Guard<SpinLock, lockdep::IrqSave> guard{SPAWNED_THREADS_LOCK};
    SPAWNED_THREADS.push_back(*self);
}

auto Thread::spawn_etc(KoId tid, char const *name, StartRoutine entry, void *arg,
                       BaseProfile const &profile, TrampolineRoutine trampoline_routine, Self *self,
                       CpuNum target_cpu) -> Status {
    DEBUG_ASSERT(self);

    new (self) Self(tid, name, profile);

    auto const status = self->m_stack.init();
    if (Status::Ok != status) {
        return status;
    }
    self->m_task_state.init(entry, arg);

    // Every thread spawned here is a kernel thread at birth, so it runs on
    // the kernel address space, until attach_user_thread() names another.
    //
    // Naming it explicitly, rather than leaving m_aspace null and letting the
    // context switch fall back, is the point: null then means exactly one
    // thing -- "nobody has attached an address space yet" -- which is a bug
    // rather than a shorthand for the kernel's. spawn_etc() can do this
    // because it already requires the VMM (m_stack.init() above allocates
    // through it); task::init_early()'s create_first() cannot, and attaches
    // later.
    self->m_aspace = mm::VmAspace::kernel_aspace();

    if (!trampoline_routine) {
        trampoline_routine = Thread::trampoline;
    }
    self->m_arch_thread.init(VirtAddr{reinterpret_cast<usize>(trampoline_routine)});

    {
        // Interrupts off, or a tick preempting this section leaves the lock
        // held by a thread parked in this CPU's run queue -- and exit() on
        // this CPU then spins on it with interrupts off, for good. See the
        // lock's declaration.
        Guard<SpinLock, lockdep::IrqSave> guard{SPAWNED_THREADS_LOCK};
        SPAWNED_THREADS.push_back(*self);
    }

    // DRANGER!
    // Don't move it. It's inside implementation may be associated with a thread waking event.
    Scheduler::on_thread_init(self, profile, target_cpu);
    return Status::Ok;
}

auto Thread::spawn(char const *name, StartRoutine entry, void *arg, BaseProfile const &profile)
    -> Self * {
    // FIXME(SmallHuaZi)
    auto const tid = KoIdGenerator::generate();
    if (KOID_INVALID == tid) {
        return 0;
    }

    // spawn_etc placement-news into this, so take raw storage.
    auto self = THREAD_CACHE.allocate(mm::ALLOC_KERNEL);
    if (!self) {
        return 0;
    }

    auto const status = Self::spawn_etc(tid, name, entry, arg, profile, 0, self);
    if (Status::Ok != status) {
        THREAD_CACHE.put(self);
        return 0;
    }

    return self;
}

auto Thread::spawn(char const *name, StartRoutine entry, void *arg, usize priority) -> Self * {
    return Self::spawn(name, entry, arg, BaseProfile(static_cast<i32>(priority)));
}

auto Thread::switch_thread(Self *curr, Self *next) -> void {
    Thread::Current::set(next);
    ArchThread::switch_thread(curr, next);
}

auto Thread::resume() -> Status {
    m_canary.verify<Self>();

    Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> guard{get_pi_lock()};
    switch (state()) {
        case State::Initial:
            // A suspend asked for before the start stays pending: the thread meets it ahead of its
            // entry.
            Scheduler::unpark_thread(this, UnparkOptions::Initial);
            break;
        case State::Suspended:
            clear_signal(ThreadSignals::Suspend);
            Scheduler::unpark_thread(this);
            break;
        case State::Ready:
        case State::Running:
        case State::Parked:
            clear_signal(ThreadSignals::Suspend);
            break;
        case State::Dying:
        case State::Dead:
            return Status::Ok;
    }

    THREAD_RESUME_COUNT.add(1);
    return Status::Ok;
}

auto Thread::suspend_or_kill(SuspendOrKillOp op) -> Status {
    m_canary.verify<Self>();

    // A thread parked on a queue is woken through the queue's lock, which an
    // older walk along the inheritance chain may hold while it waits for this
    // thread's PI lock. try_suspend_or_kill() holds that lock, so it does not
    // wait for the queue: it lets the lock go and says so, and the transaction
    // tries again, under the same token, from what the thread is doing by then.
    using Transaction = kconcurrent::ChainLockTransaction;
    auto const result = Transaction::until_done(lockdep::IrqSaveAndPreemptDisable{},
                                                [&]() -> Transaction::Result<SuspendOrKillResult> {
                                                    auto const attempt = try_suspend_or_kill(op);
                                                    if (attempt == SuspendOrKillResult::Retry) {
                                                        return Transaction::Action::Backoff;
                                                    }
                                                    return attempt;
                                                });
    if (result == SuspendOrKillResult::NeverStarted) {
        // Outside the transaction: telling the joiner takes its PI lock, and nothing orders it
        // inside this thread's.
        let_go_after_exit();
    }
    return Status::Ok;
}

/// One go at suspend_or_kill(), run in its transaction. Retry has done nothing
/// to the thread beyond setting the signal, which is the same on every go.
auto Thread::try_suspend_or_kill(SuspendOrKillOp op) -> SuspendOrKillResult {
    auto const is_to_kill = SuspendOrKillOp::Kill == op;

    // The caller's transaction has interrupts and preemption off for as long as the PI lock is
    // held, as for any spin lock that interrupt context takes: a sleep's timeout takes the
    // sleeper's.
    sync::ChainGuard const thread_guard{get_pi_lock().lock()};
    get_pi_lock().assert_held();
    if (is_state_leaving()) {
        return SuspendOrKillResult::Done;
    }

    // Before any branch below wakes the thread: it must see the signal on its next run
    // (process_pending_work()).
    raise_signal(is_to_kill ? ThreadSignals::Kill : ThreadSignals::Suspend);

    // What a waiter this wakes reads from its wait: the same two answers the
    // wait's own preamble gives for a signal already pending when it parks
    // (check_kill_or_suspend_signal()), so every caller handles them
    // already.
    auto const wakeup_status = is_to_kill ? Status::InternalIrqKilled : Status::InternalIrqRetry;

    switch (state()) {
        case State::Ready:
        case State::Running: {
            // On this CPU, a Running thread is the caller itself -- a thread
            // killing itself -- and it meets the signal on its own way back
            // to ring 3. On another CPU, nothing guarantees it enters the
            // kernel soon: a loop in ring 3 makes no system call, and takes an
            // interrupt only if one happens to be due there. So interrupt it.
            // IpiEvent::Interrupt has an empty handler; what it buys is the
            // interrupt's tail, which runs process_pending_work() before
            // returning to ring 3. If the IPI finds the thread in the kernel
            // instead, the check on its way out of the kernel acts on it; if
            // it finds interrupts off on that path, it stays pending until
            // SYSRET or IRETQ turns them on, and is taken in ring 3.
            //
            // A preemption takes no lock of the thread's, so it may be switched
            // out, or moved, at any time: where it runs is the scheduler's to
            // say. A Ready thread is asked about too, as it may be Running by
            // now.
            Scheduler::kick_thread(*this);
            break;
        }
        case State::Suspended: {
            // |thread_guard| stays armed: unpark_thread() requires the PI lock
            // and does not release it.
            if (is_to_kill) {
                Scheduler::unpark_thread(this);
            }
            break;
        }
        case State::Parked: {
            // Not interruptible: the wait ends by itself and nowhere else, and
            // the thread meets the signal when it does.
            if (!m_waiter_state.is_interruptible()) {
                break;
            }
            if (m_waiter_state.is_asleep()) {
                m_waiter_state.unsleep(this, wakeup_status);
                break;
            }

            // In no queue: a queue-driven wake has claimed it.
            // Event::signal() dequeues under the queue lock -- which clears
            // the waiter's queue -- and takes this PI lock only afterwards, to
            // unpark it: it is waiting for us, or about to. Leave the wake to it:
            // the signal is set already, and the thread meets it once it
            // runs. WaitQueueBase::handle_timeout() returns on a null queue for
            // the same reason.
            auto const wq = m_waiter_state.wait_queue();
            if (wq != nullptr && !wq->try_unpark_thread(this, wakeup_status)) {
                return SuspendOrKillResult::Retry;
            }
            break;
        }
        case State::Initial: {
            // Only resume() starts a thread: whoever made it may not be done with it.
            if (!is_to_kill) {
                break;
            }
            // Its callbacks would have to be told, and they may block.
            DEBUG_ASSERT(!is_user_thread(), "user thread |{}| is killed before its start", name());
            set_state_dead();
            if (!!(m_flags & Flags::Detached)) {
                erase_from_global_list();
            }
            return SuspendOrKillResult::NeverStarted;
        }
        case State::Dying:
        case State::Dead:
            break;
    }

    return SuspendOrKillResult::Done;
}

/// The joiner side of option B in .agents/tasks/thread-join/DESIGN.md; the
/// contract is on the declaration. The claim (Flags::Joined) stands in for
/// holding this thread's lock across the wait, and TaskState::exited() for
/// asking "is it Dead yet?", so no step holds two threads' PI locks:
///
///  - the claim and its give-back take only this thread's PI lock;
///  - the wait takes only the caller's, inside Event::wait_etc(), which makes
///    "is it signalled?" and the enqueue one step under the event's queue
///    lock, so a signal can neither be missed nor come before the enqueue
///    and be lost;
///  - the reap takes this thread's PI lock (destroy()) and the list lock,
///    one after the other.
auto Thread::join(i32 *retcode, time::Deadline deadline) -> Status {
    m_canary.verify<Self>();
    // A thread joining itself would wait for its own exit.
    DEBUG_ASSERT(this != Thread::Current::get(), "thread |{}| joins itself", name());

    // The claim. Once it is set, only this caller frees the thread: exit()
    // leaves a joinable thread for its reaper, a second join() and a
    // detach() are refused. That is what makes it safe to touch the thread
    // again after the wait -- whether to reap it or to give the claim back.
    {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{get_pi_lock()};
        if (!!(m_flags & (Flags::Detached | Flags::Joined))) {
            return Status::BadState;
        }
        m_flags |= Flags::Joined;
    }

    // Not interruptible: a join ends at its deadline or at the exit, not at
    // a signal to the joiner. Ok means the thread is off its stack; with the
    // event latched, a join after the exit returns Ok at once, however late
    // its deadline.
    auto const status = m_task_state.exited().wait(deadline, Interruptible::No);
    if (Status::Ok != status) {
        // TimeOut: give the claim back and leave the thread as it was. It
        // may have exited since the wait gave up; then it stays Dead and
        // joinable, and the next join() or detach() reaps it.
        Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{get_pi_lock()};
        m_flags &= ~Flags::Joined;
        return status;
    }

    // Written under the PI lock by exit(), published by the event's lock.
    if (retcode != nullptr) {
        *retcode = m_task_state.retcode();
    }

    // A joinable thread stays on the global list until its reaper takes it
    // off, and destroy() does not.
    erase_from_global_list();
    destroy();

    THREAD_JOIN_COUNT.add(1);
    return Status::Ok;
}

auto Thread::detach() -> Status {
    m_canary.verify<Self>();

    {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{get_pi_lock()};

        // A join() has the claim, and with it the duty to free the thread.
        // Waking the joiner with BadState instead would mean signalling an
        // event the thread, once detached, may free with itself, or racing a
        // timed-out joiner that is handing its claim back. So the detach is
        // refused (the user's call, 2026-10-04).
        if (!!(m_flags & Flags::Joined)) {
            return Status::BadState;
        }

        if (state() != State::Dead) {
            m_flags |= Flags::Detached;
            return Status::Ok;
        }
    }

    // Dead and not detached, so nobody else will free it: reap it here. Not
    // under the PI lock, as the old body did -- join() takes that lock itself,
    // and waits.
    // join() may still wait, briefly: a thread is Dead before it is off its
    // stack, and exited() is signalled only after.
    return join(nullptr, time::Deadline::infinite());
}

auto Thread::set_cpu_affinity_hard(CpuMask const &affinity_mask) -> void {
    m_canary.verify<Self>();
    Scheduler::set_cpu_affinity(this, affinity_mask, CpuAffinity::Kind::Hard);
}

auto Thread::set_cpu_affinity_soft(CpuMask const &affinity_mask) -> void {
    m_canary.verify<Self>();
    Scheduler::set_cpu_affinity(this, affinity_mask, CpuAffinity::Kind::Soft);
}

auto Thread::override_base_profile(BaseProfile const &profile) -> void {
    m_canary.verify<Self>();
    return OwnedWaitQueue::override_thread_base_profile(this, profile);
}

auto Thread::attach_user_thread(UserThreadCallbacks &callbacks, mm::VmAspace &aspace) -> void {
    m_canary.verify<Self>();

    Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{get_pi_lock()};
    DEBUG_ASSERT(state() == State::Initial && !is_user_thread());
    m_user_callbacks = &callbacks;
    m_aspace = &aspace;
    m_flags |= Flags::Detached;
}

auto Thread::destroy() -> void {
    m_canary.verify<Self>();

    // Read before the destructor runs: they are members of what it tears down.
    auto nofree = false;
    {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{get_pi_lock()};
        DEBUG_ASSERT(state() == State::Dead, "thread {} is freed in state {}", name(),
                     to_string(state()));
        DEBUG_ASSERT(m_owned_wait_queues.empty(), "thread {} is freed while it owns a wait queue",
                     name());
        nofree = !!(m_flags & Flags::NoFree);
    }
    auto *const callbacks = m_user_callbacks;

    Scheduler::on_thread_dead(this);

    DEBUG_ASSERT(!m_scheduler_state.on_cpu(), "thread {} is freed on its own stack", name());
    this->~Self();
    if (!nofree) {
        THREAD_CACHE.deallocate(this);
    }
    if (callbacks != nullptr) {
        callbacks->on_destroy();
    }
}

auto Thread::let_go_after_exit() -> void {
    DEBUG_ASSERT(is_state_dead() && !m_scheduler_state.on_cpu());

    auto flags = Flags::None;
    {
        Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{get_pi_lock()};
        flags = m_flags;
    }
    if (!(flags & Flags::Detached)) {
        // The last touch: its joiner may free it as soon as it reads this.
        m_task_state.exited().signal(Status::Ok);
        return;
    }
    if (!(flags & Flags::NoFree)) {
        [[maybe_unused]]
        auto const status = DpcRunner::enqueue(m_reap_dpc, DpcRunner::Level::Normal);
        DEBUG_ASSERT(Status::Ok == status);
    }
}

auto Thread::reap(Dpc *const dpc) -> void {
    auto *const thread = dpc->arg<Self>();
    // The Dpc goes with the thread.
    DpcRunner::release(*dpc);
    thread->destroy();
}

auto Thread::trampoline() -> void {
    Scheduler::trampoline_handoff();

    auto const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Self>();

    // What was asked of the thread before it first ran, it meets before its entry runs. Again
    // after each stop, which another may follow.
    while (true) {
        auto const pending = current_thread->check_kill_or_suspend_signal();
        if (pending == Status::Ok) {
            break;
        }
        if (pending == Status::InternalIrqKilled) {
            Thread::Current::exit(0);
        }
        Thread::Current::do_suspend();
    }

    auto const retcode = current_thread->m_task_state.invoke();

    Thread::Current::exit(retcode);
}

FORCE_INLINE
auto Thread::erase_from_global_list() -> void {
    // exit() calls this with interrupts already off, where saving and
    // restoring them is a no-op; the option is for the rule, not for this
    // caller -- see the lock's declaration.
    Guard<SpinLock, lockdep::IrqSave> guard{SPAWNED_THREADS_LOCK};
    return erase_from_global_list_locked();
}

FORCE_INLINE
auto Thread::erase_from_global_list_locked() -> void {
    m_canary.verify<Self>();
    auto _ = SPAWNED_THREADS.erase(SPAWNED_THREADS.iterator_to(*this));
}

auto Thread::Current::preempt() -> void {
    auto *const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Thread>();
    auto &preemption_state = current_thread->preemption_state();

    // Again while it is due: the pick answers the request, but completing the switch back to this
    // thread may have raised the next one.
    arch::AutoInterruptDisabler const no_interrupts;
    do {
        preemption_state.disable_preemption();
        Scheduler::preempt(current_thread);
        preemption_state.enable_preemption_delay_resched();
    } while (preemption_state.should_preempt());
}

auto Thread::Current::reschedule() -> void {
    auto *const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Thread>();

    // Check preemptibility before disabling interrupts and preemption; non-preemptible callers
    // record the request to be paid when preemption is re-enabled.
    auto &preemption_state = current_thread->preemption_state();
    if (!preemption_state.is_preemption_enabled() || arch::irqs_disabled()) {
        RescheduleRequest::raise();
        return;
    }

    arch::AutoInterruptDisabler const no_interrupts;
    preemption_state.disable_preemption();
    Scheduler::reschedule(current_thread);
    preemption_state.enable_preemption();
}

auto Thread::Current::yield() -> void {
    auto *const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Thread>();
    auto &preemption_state = current_thread->preemption_state();

    arch::AutoInterruptDisabler const no_interrupts;
    preemption_state.disable_preemption();
    Scheduler::yield_thread(current_thread);
    preemption_state.enable_preemption();
}

auto Thread::Current::yield_to(Self *next) -> Status {
    auto *const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Thread>();
    auto &preemption_state = current_thread->preemption_state();

    // A rejected directed yield picks nothing, and its charge may have ended this thread's slice:
    // enable_preemption() answers that.
    arch::AutoInterruptDisabler const no_interrupts;
    preemption_state.disable_preemption();
    auto const status = Scheduler::yield_to_thread(current_thread, next);
    preemption_state.enable_preemption();
    return status;
}

auto Thread::Current::migrate_to(CpuNum dest) -> void {
    Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(dest));
}

INIT_CODE
auto Thread::Current::become_idle() -> void {
    auto *const boot_thread = Thread::Current::get();
    boot_thread->m_canary.verify<Self>();
    auto &idler = IdlePowerThread::Current::get().thread();
    DEBUG_ASSERT(boot_thread != &idler && idler.is_idle_thread());

    // Off until the idle thread turns them on: an interrupt in between would find Thread::Current
    // and the stack not yet of one thread.
    arch::local_irq_disable();
    {
        Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> const guard{
            boot_thread->get_pi_lock()};
        DEBUG_ASSERT(boot_thread->m_owned_wait_queues.empty());
        boot_thread->set_state_dead();
        boot_thread->erase_from_global_list();
    }

    // Past the scheduler, for which this CPU has run its idle thread since task::init(). The boot
    // thread has static storage and no joiner, so nothing is left to let go of.
    Thread::switch_thread(boot_thread, &idler);
    unreachable();
}

auto Thread::Current::sleep_etc(time::Deadline const &deadline, Interruptible interruptible,
                                TimePoint<> now) -> Status {
    using namespace time;

    if (deadline.when() < now) {
        return Status::Ok;
    }

    auto const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Self>();
    DEBUG_ASSERT(current_thread->is_state_running(), "Impossible thread state");

    Timer timer;
    Status woken_status;
    {
        // Off from before the PI lock goes until the switch: the timeout's handler, on this CPU,
        // would wait in unpark_thread() for a switch that cannot happen until it returns.
        arch::AutoInterruptDisabler const no_interrupts;
        AutoPreemptDisabler const no_preemption;
        {
            Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> const guard{
                current_thread->get_pi_lock()};
            DEBUG_ASSERT(current_thread->state() == Thread::State::Running);

            if (Interruptible::Yes == interruptible &&
                current_thread->signals() != ThreadSignals::None) {
                /// Throw up to the caller who make decision
                if (current_thread->check_kill_signal()) {
                    return Status::InternalIrqKilled;
                }
                return Status::InternalIrqRetry;
            }

            // The timeout wakes the thread under its PI lock, exactly as
            // WaitQueueBase::handle_timeout() does: unsleep() requires the lock, and
            // trylock_or_cancel() stops trying as soon as cancel() has marked the
            // timer, when there is nothing left to time out. Interrupts are off
            // already: timer handlers run from the tick.
            timer.activate(deadline, [current_thread](Timer *timer) {
                using Transaction = kconcurrent::ChainLockTransaction;
                using sync::ChainGuard;

                auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
                    ChainGuard pi_guard{current_thread->get_pi_lock().lock(), ChainGuard::DEFER};
                    if (timer->trylock_or_cancel(pi_guard)) {
                        return Transaction::Done{};
                    }
                    Transaction::finalize();
                    // Winning the lock does not mean the thread still sleeps: a suspend or a kill
                    // may have woken it, and the timer stays armed until it runs and cancels it.
                    // Unsleeping it again would put a Ready or Running thread on a run queue.
                    if (current_thread->m_waiter_state.is_asleep()) {
                        current_thread->m_waiter_state.unsleep(current_thread, Status::Ok);
                    }
                    return Transaction::Done{};
                };
                Transaction::until_done(ours::sync::NoIrqSave{}, attempt);
                return Timer::HandlerResult::Handled;
            });

            current_thread->set_state_parked();
            current_thread->m_waiter_state.prepare_sleep(current_thread, interruptible,
                                                         Status::ShouldWait);
        }

        Scheduler::park_thread(current_thread);
        woken_status = current_thread->m_waiter_state.status();
    }
    DEBUG_ASSERT(current_thread->state() == State::Running, "Woken ahead");
    timer.cancel();
    return woken_status;
}

auto Thread::Current::sleep_for(Duration delta, Interruptible interruptible) -> Status {
    auto const now = time::SteadyClock::now();
    auto const deadline = time::Deadline::at(now + delta);
    return Thread::Current::sleep_etc(deadline, interruptible, now);
}

auto Thread::Current::sleep_until(time::Deadline const &deadline, Interruptible interruptible)
    -> Status {
    auto const now = time::SteadyClock::now();
    return Thread::Current::sleep_etc(deadline, interruptible, now);
}

auto Thread::Current::do_suspend() -> void {
    auto const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Self>();

    if (auto *const callbacks = current_thread->user_callbacks(); callbacks != nullptr) {
        callbacks->on_suspend();
    }

    auto need_exit = false;
    {
        // Off from before the PI lock goes until the switch, as park_thread() requires, and back
        // on by the end of this block, which exit() below asserts.
        arch::AutoInterruptDisabler const no_interrupts;
        AutoPreemptDisabler const no_preemption;

        auto parks = false;
        {
            Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> const guard{
                current_thread->get_pi_lock()};

            if (current_thread->check_kill_signal()) {
                need_exit = true;
            } else if (!!(current_thread->signals() & ThreadSignals::Suspend)) {
                current_thread->clear_signal(ThreadSignals::Suspend);
                current_thread->set_state_suspended();
                THREAD_SUSPEND_COUNT.add(1);
                parks = true;
            }
        }

        if (parks) {
            Scheduler::park_thread(current_thread);

            Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> const guard{
                current_thread->get_pi_lock()};
            need_exit = current_thread->check_kill_signal();
        }
    }

    if (need_exit) {
        Thread::Current::exit(0);
    }

    if (auto *const callbacks = current_thread->user_callbacks(); callbacks != nullptr) {
        callbacks->on_resume();
    }
}

auto Thread::Current::process_pending_work() -> void {
    auto const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Self>();

    // Called on the last stretch back to ring 3 -- the exception tail, the
    // path to SYSRET, and a thread's first entry -- with interrupts off, so
    // that nothing on this CPU can raise a signal between this check and the
    // return. A signal raised on another CPU in that window is not missed
    // either: suspend_or_kill() follows it with an interrupt IPI to this CPU,
    // which stays pending while interrupts are off and is taken the moment
    // the return to ring 3 turns them on -- and that interrupt's tail comes
    // back here.
    // Each branch below turns them on for what it does and, if it comes back
    // at all, off again.
    DEBUG_ASSERT(arch::irqs_disabled(), "{}() entered with interrupts on", __func__);

    while (true) {
        // A charge can end this thread's slice with preemption on and nothing after it that would
        // look (Scheduler::request_reschedule()). The CPU may have armed no timer to notice later.
        if (current_thread->preemption_state().should_preempt()) {
            Thread::Current::preempt();
        }

        auto const signals = current_thread->signals();
        if (signals == ThreadSignals::None) {
            return;
        }

        // Kill first, and for good: a thread that is both suspended and
        // killed has nothing to resume into. Exiting needs interrupts on --
        // a user thread's on_exit() may block -- and does not come back.
        if (!!(signals & ThreadSignals::Kill)) {
            arch::local_irq_enable();
            Thread::Current::exit(0);
        }

        if (!!(signals & ThreadSignals::Suspend)) {
            {
                arch::AutoInterruptEnabler const irqs_on;
                Thread::Current::do_suspend();
            }
            continue;
        }

        // After Kill and Suspend: a killed thread has no stack worth
        // sampling, and a suspended one is sampled once resumed, when the
        // session may have stopped -- the sampler then refuses the record.
        // Cleared before the walk, under the lock every writer of the bits
        // holds, so a request the walk itself takes a tick for is not lost.
        if (!!(signals & ThreadSignals::SampleStack)) {
            auto request = sampler::StackSampleRequest{};
            {
                Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> guard{
                    current_thread->get_pi_lock()};
                current_thread->clear_signal(ThreadSignals::SampleStack);
                request = current_thread->m_stack_sample;
            }
            // Reading user memory can fault, so the walk runs with
            // interrupts on; the sampler turns them off again around its
            // check that the session runs and its write.
            arch::AutoInterruptEnabler const irqs_on;
            request.record();
            continue;
        }

        // A bit neither branch handles would never be cleared, and the loop
        // would spin on it for ever -- with interrupts off, so silently.
        panic("thread {} has signals {:#x} nobody handles", current_thread->name(),
              static_cast<u32>(signals));
    }
}

auto Thread::Current::request_stack_sample(sampler::StackSampleRequest const request) -> void {
    auto const current_thread = Thread::Current::get();
    current_thread->m_stack_sample = request;

    // Under the PI lock, as every writer of the signal bits is: another CPU
    // may be raising Kill or Suspend on this thread at the same moment. This
    // CPU cannot hold it already -- the tick interrupted user space -- and
    // every holder keeps interrupts off, so the interrupt never meets it here.
    Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> guard{
        current_thread->get_pi_lock()};
    current_thread->raise_signal(ThreadSignals::SampleStack);
}

auto Thread::Current::on_user_exception(ExceptionContext const &context) -> ExceptionOutcome {
    auto const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Self>();
    DEBUG_ASSERT(!arch::irqs_disabled(), "{}() entered with interrupts off", __func__);

    // Only a user thread executes in ring 3; an exception from there on a
    // kernel thread would mean the frame lied about where it came from.
    auto *const callbacks = current_thread->user_callbacks();
    ASSERT(callbacks != nullptr, "a user exception on kernel thread {}", current_thread->name());
    return callbacks->on_user_exception(context);
}

/// #1 A kill itself.
///    A send a kill signal to itself and when go back to userspace it will
///    process the signal.
///
/// #2 A kill B.
///    A send a kill signal to B and then B wait either an interrupt or
///    a trap to process the pending kill signal.

auto Thread::Current::kill() -> void {
    auto const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Self>();

    // The idle thread is the one thread that must never die: it is what a
    // CPU runs when nothing else can. The message always said so; the
    // condition said the opposite, which demanded the idle thread and
    // refused every other one.
    DEBUG_ASSERT(!current_thread->is_idle_thread(), "Try to kill the idle thread");
    auto _ = current_thread->kill();
}

auto Thread::Current::exit(i32 retcode) -> void {
    auto const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Self>();

    // The dying thread still has work that may block: a user thread's
    // on_exit() below. So it has to arrive here able to
    // block -- interrupts on, preemption on -- which is what every caller
    // promises: the trampoline after the thread's entry returns, and the two
    // signal paths, which turn interrupts back on before calling.
    //
    // Not asserted: that no spin lock is held. SpinLock::num_held_cpu() exists,
    // but whether that per-CPU count balances across a switch has not been
    // checked.
    DEBUG_ASSERT(!arch::irqs_disabled(), "{}() entered with interrupts off", __func__);
    DEBUG_ASSERT(Thread::Current::preemption_state().is_preemption_enabled(),
                 "{}() entered with preemption off", __func__);

    log::trace("Thread |{}| is preparing exiting", current_thread->name());

    if (auto *const callbacks = current_thread->user_callbacks(); callbacks != nullptr) {
        callbacks->on_exit();
    }

    arch::AutoInterruptDisabler irq_guard;
    AutoPreemptDisabler preempt_guard;

    // From here on nothing parks the thread or switches away from it, either of which would write
    // another state over Dying. Dying first, so that no queue is given to it after the last it owns
    // is taken back.
    {
        Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> const guard{
            current_thread->get_pi_lock()};
        current_thread->set_state_dying();
    }
    OwnedWaitQueue::disown_all_queues(current_thread);

    {
        // Ends with this block: no lock goes into the scheduler. The disablers above keep
        // interrupts and preemption off from here to the switch.
        Guard<sync::ChainSpinLock, lockdep::IrqSaveAndPreemptDisable> guard{
            current_thread->get_pi_lock()};
        DEBUG_ASSERT(current_thread->m_owned_wait_queues.empty());
        current_thread->set_state_dead();
        current_thread->m_task_state.set_retcode(retcode);
        // A joinable thread stays on the list until it is joined.
        if (!!(current_thread->m_flags & Flags::Detached)) {
            current_thread->erase_from_global_list();
        }
    }

    // Who waits for this thread, or frees it, is told by the switch away from it
    // (let_go_after_exit()): until then it runs on its stack, Dead or not.
    //
    // Nothing wakes a Dead thread, so nobody waits for this one to be off its CPU with a lock
    // held: what follows may take any lock it needs.
    //
    // Not through Thread::Current::reschedule(), which would only note a request here and return:
    // preemption is off.
    Scheduler::park_thread(current_thread);
    panic("Thread |{}| fell through exit()", current_thread->name());
}

auto Thread::Current::set_name(const char *name) -> void {
    auto const current_thread = Thread::Current::get();
    current_thread->m_canary.verify<Self>();

    // set() refuses only a null name, which it records as empty; a long one
    // is cut short.
    auto _ = current_thread->m_name.set(name);
}

template <typename F>
auto Thread::Current::fault(VirtAddr va, F &&f) -> Status {
    if (mm::is_kernel_address(va)) {
        return Status::NotFound;
    }

    auto const self = Thread::Current::get();
    self->m_canary.verify<Self>();

    return f(self->m_aspace);
}

/// A fault on a page that has to be waited for -- one a page source has not
/// supplied -- can end its wait before the page comes: a suspend ends it with
/// InternalIrqRetry, so the thread can stop, and a kill with
/// InternalIrqKilled. For a fault taken in ring 3 neither is the fault
/// failing. It answers Ok: the handler returns, the thread stops or dies on
/// its way back to ring 3 (process_pending_work() in the exception's
/// tail), and a thread that is resumed runs the faulting instruction again,
/// which faults again. Answered as they are, either would be a fatal page
/// fault, and a suspend would end the process.
///
/// A fault taken in ring 0 -- a copy to or from user memory -- waits without
/// letting a suspend end it (VmAspace::page_fault_internal() passes whether
/// the fault is ring 3's), so it never sees InternalIrqRetry; answered Ok it
/// would send the copy straight back into a wait that ends at once while the
/// signal is pending. A kill may end it, and is answered as it is: the copy
/// fails, and the thread dies at the end of its system call.
auto Thread::Current::page_fault(VirtAddr va, mm::VmFault::Cause reason) -> Status {
    auto const status = Thread::Current::fault(
        va, [va, reason](mm::VmAspace *aspace) { return aspace->page_fault(va, reason); });

    if (!(reason & mm::VmFault::Cause::User)) {
        DEBUG_ASSERT(Status::InternalIrqRetry != status,
                     "a fault taken in ring 0 had its wait ended by a suspend");
        return status;
    }
    if (Status::InternalIrqRetry == status || Status::InternalIrqKilled == status) {
        return Status::Ok;
    }
    return status;
}

auto Thread::Current::soft_fault(VirtAddr va, mm::VmFault::Cause reason) -> Status {
    return Thread::Current::fault(
        va, [va, reason](mm::VmAspace *aspace) { return aspace->soft_fault(va, reason); });
}
} // namespace ours::task
