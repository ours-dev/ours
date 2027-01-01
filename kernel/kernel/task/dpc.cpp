#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/dpc.hpp>
#include <ours/lockdep.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <new>
#include <utility>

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
} // namespace

class DpcQueue::Canceller final: public ustl::collections::intrusive::ListBaseHook<> {
  public:
    sync::Event done;
};

auto DpcQueue::prepare(char const *const name) -> Status {
    if (m_spare != nullptr) {
        return Status::Ok;
    }
    m_spare = task::Thread::spawn(
        name, [](void *const arg) -> i32 { return static_cast<Self *>(arg)->run(); }, this,
        task::DEFAULT_PRIORITY);
    return m_spare != nullptr ? Status::Ok : Status::NoResource;
}

auto DpcQueue::start(CpuNum const cpu) -> void {
    DEBUG_ASSERT(m_thread == nullptr, "Dpc queue started while it has a worker");
    DEBUG_ASSERT(m_spare != nullptr, "Dpc queue started without a thread to start");
    {
        Guard<sync::SpinLock, IrqSave> guard{m_lock};
        m_worker = Worker::Serving;
    }
    m_thread = std::exchange(m_spare, nullptr);
    m_thread->set_cpu_affinity_hard(CpuMask::of(cpu));
    auto _ = m_thread->resume();
}

/// Interrupts stay off for the whole critical section, as in every other queue in the tree
/// (TimerQueue takes its own lock this way): with a plain Guard the tick could land inside the
/// section and switch the holder away, and a spin lock is not released by a context switch, so the
/// next thread on this CPU to reach the queue (a switch off an exiting thread, which queues the Dpc
/// that frees it) would find the lock held by a thread no longer running.
auto DpcQueue::enqueue(Dpc &dpc) -> void {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    DEBUG_ASSERT(Dpc::State::Idle == dpc.state(), "Dpc is already queued or running");

    dpc.m_queue.store(this, std::memory_order_release);
    dpc.m_state.store(Dpc::State::Queued, std::memory_order_relaxed);
    m_list.push_back(dpc);
    m_event.signal();
}

template <typename Operation>
auto DpcQueue::with_queue_of(Dpc &dpc, Operation &&operation) -> Status {
    for (;;) {
        auto *const queue = dpc.m_queue.load(std::memory_order_acquire);
        if (queue == nullptr) {
            return Status::NotFound;
        }
        Guard<sync::SpinLock, IrqSave> guard{queue->m_lock};
        // take_over() may have moved it between the read and the lock.
        if (dpc.m_queue.load(std::memory_order_relaxed) == queue) {
            return operation(*queue);
        }
    }
}

auto DpcQueue::cancel(Dpc &dpc, Canceller *const canceller) -> Status {
    return with_queue_of(dpc, [&dpc, canceller](Self &queue) -> Status {
        queue.m_lock.assert_held();
        switch (dpc.state()) {
            case Dpc::State::Idle:
                return Status::NotFound;
            case Dpc::State::Queued:
                queue.m_list.erase(dpc);
                dpc.m_state.store(Dpc::State::Idle, std::memory_order_release);
                return Status::Ok;
            case Dpc::State::Running:
                if (canceller != nullptr) {
                    DEBUG_ASSERT(queue.m_thread != task::Thread::Current::get(),
                                 "a Dpc waits for its own callback");
                    queue.m_cancellers.push_back(*canceller);
                }
                return Status::BadState;
        }
        unreachable();
    });
}

auto DpcQueue::release(Dpc &dpc) -> void {
    [[maybe_unused]]
    auto const status = with_queue_of(dpc, [&](Self &queue) -> Status {
        queue.m_lock.assert_held();
        DEBUG_ASSERT(queue.m_running == &dpc, "a Dpc released by another than its callback");
        queue.finish_running();
        return Status::Ok;
    });
    DEBUG_ASSERT(Status::Ok == status);
}

auto DpcQueue::finish_running() -> void {
    std::exchange(m_running, nullptr)->m_state.store(Dpc::State::Idle, std::memory_order_release);
    while (!m_cancellers.empty()) {
        auto &canceller = m_cancellers.front().value();
        m_cancellers.pop_front();
        // The last touch: its owner may go as soon as it reads this.
        canceller.done.signal();
    }
}

/// The request is made and the worker woken in one critical section, the one the worker reads it
/// and pops a Dpc in (next()), so no Dpc is lost and none runs twice.
auto DpcQueue::ask_to_stop() -> void {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};
    DEBUG_ASSERT(m_worker == Worker::Serving, "Dpc worker asked to stop twice");
    m_worker = Worker::Stopping;
    m_event.signal();
}

auto DpcQueue::join(time::Deadline const deadline) -> Status {
    auto const status = m_thread->join(nullptr, deadline);
    if (status == Status::Ok) {
        m_thread = nullptr;
    }
    return status;
}

auto DpcQueue::keep_serving(CpuNum const cpu) -> void {
    if (m_thread != nullptr) {
        {
            Guard<sync::SpinLock, IrqSave> guard{m_lock};
            if (m_worker == Worker::Stopping) {
                m_worker = Worker::Serving;
                return;
            }
        }
        [[maybe_unused]]
        auto const status = join(time::Deadline::infinite());
        DEBUG_ASSERT(Status::Ok == status);
    }
    start(cpu);
}

/// |from|'s lock, then this queue's. Nothing else holds two queue locks at
/// once, so the order cannot meet its reverse.
auto DpcQueue::take_over(DpcQueue &from) -> void {
    ScopedGuard guard{IRQ_SAVE, from.m_lock, m_lock};
    from.m_lock.assert_held();
    m_lock.assert_held();
    DEBUG_ASSERT(from.m_running == nullptr, "Dpcs taken over from a queue still served");
    auto moved = false;
    while (!from.m_list.empty()) {
        auto &dpc = from.m_list.front().value();
        from.m_list.pop_front();
        dpc.m_queue.store(this, std::memory_order_release);
        m_list.push_back(dpc);
        moved = true;
    }
    if (moved) {
        m_event.signal();
    }
}

auto DpcQueue::next() -> Dpc * {
    while (true) {
        [[maybe_unused]]
        auto const status = m_event.wait();
        DEBUG_ASSERT(Status::Ok == status);

        Guard<sync::SpinLock, IrqSave> guard{m_lock};

        // Read where a Dpc is popped, under the lock enqueue() and ask_to_stop() take: a Dpc
        // already popped runs, once, on this worker; one still in the list stays for the next
        // worker, whether queued before the request or after. The event is left signalled, so the
        // next worker looks at the list at once.
        if (m_worker == Worker::Stopping) {
            m_worker = Worker::Left;
            return nullptr;
        }

        auto front = m_list.front();
        if (front.is_none()) {
            m_event.unsignal();
            continue;
        }
        m_running = &front.value();
        m_list.pop_front();
        m_running->m_state.store(Dpc::State::Running, std::memory_order_relaxed);
        return m_running;
    }
}

auto DpcQueue::run() -> i32 {
    while (auto *const dpc = next()) {
        dpc->m_func(dpc);

        // By m_running, not |dpc|: the callback may have released the Dpc and freed it.
        Guard<sync::SpinLock, IrqSave> guard{m_lock};
        if (m_running != nullptr) {
            finish_running();
        }
    }
    return 0;
}

/// Constructs |cpu|'s runner before anything touches it. CpuLocal hands out zero-filled storage,
/// and a zeroed queue is not an empty one: its intrusive list header is {null, null} rather than
/// self-pointing, so the first Dpc ever queued would fault in List::insert(). Every other per-CPU
/// object is built the same way (Scheduler::init(), IdlePowerThread::init(), IpiService::init()).
auto DpcRunner::init(CpuNum cpu) -> void {
    new (&Current::get(cpu)) Self();
}

auto DpcRunner::prepare_workers(CpuNum const cpu) -> Status {
    auto &runner = Current::get(cpu);
    for (auto i = usize(0); i < static_cast<usize>(Level::Count); ++i) {
        char buffer[24];
        auto const name = ktl::format_name(buffer, "Dpc/{}/{}", cpu, LEVEL_NAMES[i]);
        if (auto const status = runner.m_queues[i].prepare(name); status != Status::Ok) {
            return status;
        }
    }
    return Status::Ok;
}

auto DpcRunner::start_workers(CpuNum const cpu) -> void {
    for (auto &queue: Current::get(cpu).m_queues) {
        queue.start(cpu);
    }
}

/// All asked before any is waited for, so that the time each takes to reach the end of its Dpc is
/// not added up.
auto DpcRunner::stop_workers(CpuNum const cpu, time::Deadline const deadline) -> Status {
    auto &queues = Current::get(cpu).m_queues;
    if (!queues[0].has_worker()) {
        return Status::BadState;
    }
    if (auto const status = prepare_workers(cpu); status != Status::Ok) {
        return status;
    }
    for (auto &queue: queues) {
        queue.ask_to_stop();
    }
    for (auto &stopping: queues) {
        if (auto const status = stopping.join(deadline); status != Status::Ok) {
            for (auto &queue: queues) {
                queue.keep_serving(cpu);
            }
            return status;
        }
    }
    return Status::Ok;
}

/// With interrupts off, so this CPU's queues are the ones moved into.
auto DpcRunner::take_over_from(CpuNum const cpu) -> void {
    arch::AutoInterruptDisabler const no_interrupts;
    DEBUG_ASSERT(Cpu::id() != cpu, "CPU[{}] taking over its own Dpcs", cpu);
    auto &from = Current::get(cpu);
    auto &to = Current::get();
    for (usize i = 0; i < static_cast<usize>(Level::Count); ++i) {
        to.m_queues[i].take_over(from.m_queues[i]);
    }
}

auto DpcRunner::enqueue(Dpc &dpc, Level level) -> Status {
    Current::get().m_queues[static_cast<usize>(level)].enqueue(dpc);
    return Status::Ok;
}

auto DpcRunner::cancel(Dpc &dpc) -> Status {
    return DpcQueue::cancel(dpc, nullptr);
}

auto DpcRunner::cancel_sync(Dpc &dpc) -> Status {
    DpcQueue::Canceller canceller;
    auto const status = DpcQueue::cancel(dpc, &canceller);
    if (status != Status::BadState) {
        return status;
    }
    // Not interruptible and without a deadline, so it has no other answer than Ok.
    auto _ = canceller.done.wait();
    return Status::NotFound;
}

auto DpcRunner::release(Dpc &dpc) -> void {
    DpcQueue::release(dpc);
}

namespace {
    INIT_CODE
    auto start_first_workers(CpuNum const cpu) -> void {
        if (auto const status = DpcRunner::prepare_workers(cpu); status != Status::Ok) {
            panic("no Dpc workers for CPU[{}]: {}", cpu, to_string(status));
        }
        DpcRunner::start_workers(cpu);
    }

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
        start_first_workers(Cpu::id());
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
        secondaries.for_each(&start_first_workers);
    }
    GKTL_INIT_HOOK(DpcSecondaryWorkers, start_secondary_dpc_workers, gktl::InitLevel::Platform);
} // namespace

} // namespace ours
