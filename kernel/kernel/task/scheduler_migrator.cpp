#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>

namespace ours::task {
class Scheduler::Migrator {
  public:
    /// Enters holding |self|'s runqueue lock and returns holding the target CPU's runqueue lock
    /// instead: the caller's lock is dropped in the middle and a different scheduler's taken. The
    /// analysis can state "requires L" and "acquires L" but not "swaps L for M", so the body is
    /// opted out and the bare acquire()/release() are deliberate; the entry condition is the half
    /// that can be checked.
    ///
    /// Answers preempt_if_needed() for the thread on |newcpu|.
    [[nodiscard]]
    TA_REQUIRES(self->get_lock()) TA_NO_THREAD_SAFETY_ANALYSIS
        static auto move_queued_thread(Scheduler *self, Thread *thread, CpuNum newcpu) -> bool;
};

auto Scheduler::Migrator::move_queued_thread(Scheduler *self, Thread *thread, CpuNum newcpu)
    -> bool {
    self->m_canary.verify<Self>();

    // A thread a CPU is switching away from may be in its queue already.
    wait_until_off_cpu(*thread);
    self->deactivate_thread(thread, DequeueOptions::None);

    self->m_run_queue.m_rqlock.lock().release();

    self = &Current::get(newcpu);

    self->m_run_queue.m_rqlock.lock().acquire();
    self->update_runtime();

    self->activate_thread(thread, EnqueueOptions::None);
    return self->preempt_if_needed(*thread);
}

} // namespace ours::task