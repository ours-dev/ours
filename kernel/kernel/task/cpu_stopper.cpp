#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/status.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/cpu_stopper.hpp>
#include <ours/task/thread.hpp>

#include <heap/new.hpp>

namespace ours {
namespace {
    /// Level 0 is exact for a direct call site.
    auto caller_pc() -> usize {
        return reinterpret_cast<usize>(__builtin_return_address(0));
    }
} // namespace

using Current = mm::CpuLocal::Current<CpuStopper>;

lockdep::Lock<sync::Mutex> CpuStopper::STOP_CPUS_MUTEX{lockdep::lock_class<struct StopCpusMutex>()};

auto CpuStopper::stop_cpu(CpuNum cpu, Fn fn) -> Status {
    Done done{.retval = 0, .num_todo = 1, .completion{}};
    Work work{.fn = ustl::move(fn), .caller = caller_pc(), .done = &done, .queue_hook = {}};

    if (!queue_work_cpu(cpu, work)) {
        return Status::NotFound;
    }

    task::Thread::Current::reschedule();
    // Not interruptible and with no deadline, wait() answers what signal() was
    // given, and the stopper gives only Ok.
    [[maybe_unused]]
    auto const waited = done.completion.wait();
    DEBUG_ASSERT(Status::Ok == waited);
    return Status::Ok;
}

auto CpuStopper::stop_cpus(CpuMask const &cpus, Fn fn) -> Status {
    Done done{.retval = 0, .num_todo = static_cast<u32>(cpus.count()), .completion{}};

    {
        Guard guard{STOP_CPUS_MUTEX};
        if (!queue_work_cpus(cpus, fn, &done)) {
            return Status::NotFound;
        }
        // Not interruptible and with no deadline, wait() answers what signal() was
        // given, and the stopper gives only Ok.
        [[maybe_unused]]
        auto const waited = done.completion.wait();
        DEBUG_ASSERT(Status::Ok == waited);
    }

    return Status::Ok;
}

auto CpuStopper::stop_cpu_nowait(CpuNum cpu, Fn fn, Work *work) -> bool {
    if (!work) {
        // Not tracked for release: the work is intrusive-listed until its worker runs it, and a
        // nowait caller has no handle to free it through.
        work = new (mm::ALLOC_KERNEL) Work();
    }
    // Filled in whether or not the caller supplied |work|.
    work->fn = ustl::move(fn);
    work->caller = caller_pc();
    work->done = nullptr;
    return queue_work_cpu(cpu, *work);
}

auto CpuStopper::queue_work(Work &work) -> bool {
    m_canary.verify<Self>();

    bool is_enabled;
    task::AutoPreemptDisabler preemption_disabler{};
    {
        Guard<sync::SpinLock, IrqSave> guard{m_lock};
        is_enabled = m_state == State::Enabled;
        if (is_enabled) {
            m_works.push_back(work);
        } else if (work.done) {
            work.done->completion.signal(Status::Ok);
        }
    }

    if (is_enabled) {
        // resume() answers only Ok.
        auto _ = m_worker->resume();
    }

    return is_enabled;
}

auto CpuStopper::queue_work_cpu(CpuNum cpu, Work &work) -> bool {
    return Current::get(cpu).queue_work(work);
}

auto CpuStopper::queue_work_cpus(CpuMask const &cpus, Fn const &fn, Done *done) -> bool {
    bool is_queued = false;

    task::AutoPreemptDisabler preemption_disabler{};
    cpus.for_each([&is_queued, &fn, done](CpuNum cpu) {
        auto &stopper = Current::get(cpu);
        stopper.m_canary.verify<Self>();

        // Assigned, not reconstructed over the old Work, so the old fn is destroyed by the
        // assignment. Each CPU gets a forwarder to the caller's |fn|; see stop_cpus().
        auto &work = stopper.m_stop_work;
        work.fn = [shared = &fn] { return (*shared)(); };
        work.caller = caller_pc();
        work.done = done;
        if (stopper.queue_work(work)) {
            is_queued = true;
        }
    });

    return is_queued;
}

auto CpuStopper::worker_thread() -> void {
    while (1) {
        // Declared per iteration: hoisted out of the loop it would keep the last work once the
        // queue ran dry and run it again, after its done->completion let a stop_cpu() caller return
        // and take the Work, which lives in that caller's frame.
        Work *work = nullptr;
        {
            // IrqSave, as queue_work() takes it: queue_work() may run in any
            // context, so the lock is only ever held with interrupts off.
            Guard<sync::SpinLock, IrqSave> guard{m_lock};
            if (!m_works.empty()) {
                work = &*m_works.front();
                m_works.pop_front();
            }
        }

        if (!work) {
            break;
        }

        // Read through |work| rather than copied out: the Work owns a move-only Function. Nothing
        // touches |work| after signal(), which lets a stop_cpu() caller return and take the Work
        // with it.
        auto *const done = work->done;
        m_caller = work->caller;
        m_fn = &work->fn;

        {
            task::AutoPreemptDisabler preemption_disabler{};
            auto const retval = work->fn();
            if (done) {
                done->retval = retval;
                done->completion.signal();
            }
        }

        m_fn = nullptr;
        m_caller = {};
    };
}

} // namespace ours
