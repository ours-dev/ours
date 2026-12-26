#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/dpc.hpp>
#include <ours/lockdep.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <new>

#include <arch/auto_interrupt_disabler.hpp>
#include <gktl/init_hook.hpp>
#include <ktl/name.hpp>
#include <ustl/option.hpp>

namespace ours {
namespace {
    constexpr char const *LEVEL_NAMES[static_cast<usize>(DpcPriority::Count)] = {
        "Low",
        "Normal",
        "High",
    };

    /// How often a worker on its way out is looked at again.
    constexpr auto EXIT_POLL = Microseconds(100);

    /// Waits until |thread|, which has nothing left to do but exit, is Dead.
    ///
    /// Returns:
    ///   - Ok: it is Dead.
    ///   - TimeOut: |deadline| passed first.
    auto wait_until_dead(task::Thread &thread, time::Deadline const deadline) -> Status {
        while (true) {
            {
                Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{thread.get_pi_lock()};
                if (thread.is_state_dead()) {
                    return Status::Ok;
                }
            }
            if (time::SteadyClock::now() >= deadline.when()) {
                return Status::TimeOut;
            }
            // Asleep, not spinning: the thread may be waiting for this CPU. The
            // sleep is not interruptible, so it has no other answer than Ok.
            auto _ = task::Thread::Current::sleep_for(EXIT_POLL, task::Interruptible::No);
        }
    }
} // namespace

auto DpcRunner::Queue::start(char const *name, CpuNum cpu) -> Status {
    DEBUG_ASSERT(m_thread == nullptr, "Dpc queue started while it has a worker");
    {
        Guard<sync::SpinLock, IrqSave> guard{m_lock};
        m_stopping = false;
    }
    m_stopped.unsignal();

    // A captureless lambda converts to a plain function pointer: the queue travels as the thread's
    // argument, not bound into the entry point.
    m_thread = task::Thread::spawn(
        name, [](void *arg) -> i32 { return static_cast<Queue *>(arg)->do_work(); }, this,
        task::DEFAULT_PRIORITY);
    if (!m_thread) {
        return Status::NoResource;
    }

    m_thread->set_cpu_affinity_hard(CpuMask::of(cpu));
    // detach() fails only for a thread that is Dead or that a join() has claimed, and one just
    // spawned is neither; resume() answers only Ok.
    [[maybe_unused]]
    auto const detached = m_thread->detach();
    DEBUG_ASSERT(Status::Ok == detached);
    auto _ = m_thread->resume();
    return Status::Ok;
}

/// Interrupts stay off for the whole critical section, as in every other queue in the tree
/// (TimerQueue takes its own lock this way): with a plain Guard the tick could land inside the
/// section and switch the holder away, and a spin lock is not released by a context switch, so the
/// next thread on this CPU to reach the queue (Thread::Current::exit() queueing its teardown Dpc)
/// would find the lock held by a thread no longer running.
auto DpcRunner::Queue::enqueue(Dpc &dpc, CpuNum cpu, Level level) -> void {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    DEBUG_ASSERT(Dpc::State::Idle == DpcRunner::state_of(dpc), "Dpc is already queued or running");

    DpcRunner::mark_queued(dpc, cpu, level);
    m_list.push_back(dpc);
    m_event.signal();
}

auto DpcRunner::Queue::cancel(Dpc &dpc) -> Status {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    auto const state = DpcRunner::state_of(dpc);
    if (Dpc::State::Running == state) {
        return Status::BadState;
    }
    if (Dpc::State::Idle == state) {
        return Status::NotFound;
    }

    m_list.erase(dpc);
    DpcRunner::mark_idle(dpc);
    return Status::Ok;
}

/// The flag is set and the worker woken in one critical section, the one the worker reads the flag
/// and pops a Dpc in (see do_work()), so no Dpc is lost and none runs twice.
auto DpcRunner::Queue::stop(time::Deadline const deadline) -> Status {
    {
        Guard<sync::SpinLock, IrqSave> guard{m_lock};
        if (m_thread == nullptr) {
            return Status::BadState;
        }
        m_stopping = true;
        m_event.signal();
    }
    if (auto const status = m_stopped.wait(deadline); status != Status::Ok) {
        return status;
    }
    // The signal comes from a worker that has still to exit, and one preempted
    // on the way is queued on its CPU. Thread::Current::exit() turns preemption
    // off before it sets Dead, so a Dead worker is never queued again.
    if (auto const status = wait_until_dead(*m_thread, deadline); status != Status::Ok) {
        return status;
    }
    m_thread = nullptr;
    return Status::Ok;
}

/// |from|'s lock, then this queue's. Nothing else holds two queue locks at
/// once, so the order cannot meet its reverse.
auto DpcRunner::Queue::take_over(Queue &from, CpuNum const cpu, Level const level) -> void {
    ScopedGuard guard{IRQ_SAVE, from.m_lock, m_lock};
    from.m_lock.assert_held();
    m_lock.assert_held();
    auto moved = false;
    while (!from.m_list.empty()) {
        auto &dpc = from.m_list.front().value();
        from.m_list.pop_front();
        DpcRunner::mark_queued(dpc, cpu, level);
        m_list.push_back(dpc);
        moved = true;
    }
    if (moved) {
        m_event.signal();
    }
}

auto DpcRunner::Queue::do_work() -> i32 {
    while (true) {
        [[maybe_unused]]
        auto const status = m_event.wait();
        DEBUG_ASSERT(Status::Ok == status);

        Dpc *next = nullptr;
        {
            Guard<sync::SpinLock, IrqSave> guard{m_lock};

            // Read where a Dpc is popped, under the same lock as enqueue() and stop(): a Dpc
            // already popped runs, once, on this worker; one still in the list stays for the next
            // worker, whether queued before stop() or after. The event is left signalled, so the
            // next worker looks at the list at once.
            if (m_stopping) {
                break;
            }

            auto front = m_list.front();
            if (front.is_none()) {
                m_event.unsignal();
                continue;
            }

            next = &front.value();
            m_list.pop_front();

            // The queue is done with this Dpc here, under the lock, not after the callback returns:
            // a Dpc may be destroyed by its own callback (the one on this path lives on the exiting
            // thread's kernel stack, which the callback frees, Thread::Current::exit()), so nothing
            // below touches |next| except the invoke() itself. No copy is needed, since nothing
            // reads the Dpc after the call. State::Running is therefore not observable, and
            // cancel() of an already-popped Dpc reports NotFound, not BadState.
            DpcRunner::mark_idle(*next);
        }

        next->invoke();
    }

    // The last touch of this queue: stop() may start another worker as soon
    // as it sees this.
    m_stopped.signal();
    return 0;
}

/// Constructs |cpu|'s runner before anything touches it. CpuLocal hands out zero-filled storage,
/// and a zeroed Queue is not an empty one: its intrusive list header is {null, null} rather than
/// self-pointing, so the first Dpc ever queued would fault in List::insert(). Every other per-CPU
/// object is built the same way (Scheduler::init(), IdlePowerThread::init(), IpiService::init()).
auto DpcRunner::init(CpuNum cpu) -> void {
    new (&Current::get(cpu)) Self();
}

auto DpcRunner::start_workers(CpuNum cpu) -> void {
    auto &runner = Current::get(cpu);

    for (auto i = usize(0); i < static_cast<usize>(Level::Count); ++i) {
        char buffer[24];
        auto const name = ktl::format_name(buffer, "Dpc/{}/{}", cpu, LEVEL_NAMES[i]);

        [[maybe_unused]]
        auto const status = runner.m_dpc_queues[i].start(name, cpu);
        DEBUG_ASSERT(Status::Ok == status, "Failed to start Dpc worker[{}] on cpu {}",
                     LEVEL_NAMES[i], cpu);
    }
}

/// Normal first: a worker that exits queues the Dpc that frees it on its CPU's
/// Normal queue, so with that queue's worker gone, no other is freed while its
/// stop() still reads it. The rest follow one after another: one still in a long
/// callback holds up those after it, and the first failure is kept.
auto DpcRunner::stop_workers(CpuNum const cpu, time::Deadline const deadline) -> Status {
    auto &runner = Current::get(cpu);
    auto &normal = runner.m_dpc_queues[static_cast<usize>(Level::Normal)];
    auto status = normal.stop(deadline);
    // Still there, it would free the others as they exit.
    if (status == Status::TimeOut) {
        return status;
    }
    for (auto &queue: runner.m_dpc_queues) {
        if (&queue == &normal) {
            continue;
        }
        if (auto const stopped = queue.stop(deadline);
            stopped != Status::Ok && status == Status::Ok) {
            status = stopped;
        }
    }
    return status;
}

/// With interrupts off, so this CPU's queues are the ones moved into.
auto DpcRunner::take_over_from(CpuNum const cpu) -> void {
    arch::AutoInterruptDisabler const no_interrupts;
    auto const self = Cpu::id();
    DEBUG_ASSERT(self != cpu, "CPU[{}] taking over its own Dpcs", cpu);
    auto &from = Current::get(cpu);
    auto &to = Current::get();
    for (usize i = 0; i < static_cast<usize>(Level::Count); ++i) {
        to.m_dpc_queues[i].take_over(from.m_dpc_queues[i], self, static_cast<Level>(i));
    }
}

auto DpcRunner::enqueue(Dpc &dpc, Level level) -> Status {
    auto const cpu = mm::CpuLocal::current_cpu();
    auto &runner = Current::get();
    runner.m_dpc_queues[static_cast<usize>(level)].enqueue(dpc, cpu, level);
    return Status::Ok;
}

auto DpcRunner::cancel(Dpc &dpc) -> Status {
    auto &runner = Current::get(Self::owner_cpu_of(dpc));
    auto &queue = runner.m_dpc_queues[static_cast<usize>(Self::owner_level_of(dpc))];
    return queue.cancel(dpc);
}

namespace {
    /// Every possible CPU's runner, and the boot CPU's workers. Threading is the first level at
    /// which either can run: the workers are threads, and task::init() builds the schedulers and
    /// each CPU's idler. A hook rather than a call from main.cpp, so the dependency lives next to
    /// the code that has it. The storage is built for every possible CPU, because a Dpc can be
    /// enqueued on a CPU long before that CPU has anything to drain it, and enqueueing onto zeroed
    /// storage faults.
    INIT_CODE
    auto init_dpc_runners() -> void {
        cpu_possible_mask().for_each([](CpuNum cpu) { DpcRunner::init(cpu); });

        // Only the boot CPU's workers: it is the only CPU online at this level; the rest follow at
        // Platform, below.
        DpcRunner::start_workers(Cpu::id());
    }
    GKTL_INIT_HOOK(DpcRunnerInit, init_dpc_runners, gktl::InitLevel::Threading);

    /// The secondaries' workers, once x86_bring_aps() has started them: a worker is pinned to its
    /// CPU with set_cpu_affinity_hard(), and resume() places a thread through select_target_cpu(),
    /// whose candidate sets are subsets of the online mask, so a worker pinned to a CPU not yet
    /// online has nowhere to be put.
    INIT_CODE
    auto start_secondary_dpc_workers() -> void {
        auto secondaries = Cpu::online_mask();
        secondaries.set(Cpu::id(), false);
        secondaries.for_each([](CpuNum cpu) { DpcRunner::start_workers(cpu); });
    }
    GKTL_INIT_HOOK(DpcSecondaryWorkers, start_secondary_dpc_workers, gktl::InitLevel::Platform);
} // namespace

} // namespace ours
