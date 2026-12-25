#include <ours/koid.hpp>
#include <ours/mm/stack.hpp>
#include <ours/task/idle_thread.hpp>
#include <ours/task/init.hpp>
#include <ours/task/scheduler.hpp>

#include <ustl/lazy_init.hpp>
#include <ustl/mem/object.hpp>

namespace ours::task {
namespace {
    /// The boot CPU's thread until the idlers exist. Static storage, since it is constructed before
    /// the slab. Not an IdleThread: the boot context and the idle loop are separate roles, and
    /// IdleThread::init() spawns, which allocates a stack, so it cannot run this early.
    ustl::LazyInit<Thread> BOOT_THREAD;

    /// Brings up the idler of |cpunum|, which need not be the running CPU.
    /// Requires CpuLocal::init() to have filled in the per-CPU offsets.
    INIT_CODE
    auto init_idle_task_percpu(CpuNum cpunum) -> void {
        auto &idler = IdleThread::Current::get(cpunum);
        idler.init(cpunum);

        Thread::Current::set(&idler.thread(), cpunum);

        // Thread::Current now says the idler is what this CPU is running, and the scheduler has to
        // say the same: reschedule_common() asserts curr == m_run_queue.m_curr_thread, which only a
        // context switch writes. The idler is also the thread this scheduler idles to, the other
        // field only this call fills in.
        Scheduler::init_first_thread(&idler.thread(), cpunum);
    }
} // namespace

/// Gives the boot CPU a Thread so Thread::Current works, and nothing more. Runs before init_pmm()
/// and init_vmm(), so it must not allocate: create_first() wraps the context already executing
/// here. The idlers, including this CPU's, are built later by init().
INIT_CODE
auto init_early() -> void {
    Thread::create_first(KoIdGenerator::generate(), "boot", BaseProfile(DEFAULT_PRIORITY),
                         BOOT_THREAD.data());
    Thread::Current::set(&*BOOT_THREAD);

    [[maybe_unused]]
    auto thread = Thread::Current::get();
    DEBUG_ASSERT(thread);
}

/// Declares the running CPU ready to be scheduled on. Both statements reach through
/// Scheduler::Current and Thread::Current, so they land on the CPU that executes them: they are not
/// part of init()'s loop over cpu_possible_mask(), and each secondary runs them for itself on its
/// way in. Without set_active() the CPU stays out of the scheduler's Active mask, which
/// select_target_cpu() consults first, and would be handed only threads no active CPU may run. The
/// preemption disable matches the enable_preemption() at the end of Thread::Current::become_idle(),
/// an unconditional decrement: an idler reaching it with no disable outstanding would wrap the
/// counter and never be preemptible again.
INIT_CODE
auto init_percpu() -> void {
    Scheduler::Current::set_active(true);
    Thread::Current::preemption_state().disable_preemption();
}

INIT_CODE
auto init() -> void {
    // The boot thread could not be given an address space when it was made: init_early() runs
    // before init_vmm(). Attach it before the first context switch, so a null m_aspace means "not
    // attached yet" and nothing else; a kernel thread's null aspace left as "use the kernel page
    // table" would carry two meanings indistinguishable at the point of use.
    Thread::Current::get()->set_aspace(mm::VmAspace::kernel_aspace());

    cpu_possible_mask().for_each([](CpuNum cpu) {
        auto &scheduler = Scheduler::Current::get(cpu);
        scheduler.init(cpu);

        init_idle_task_percpu(cpu);
    });

    init_percpu();
}

} // namespace ours::task