#include <ours/koid.hpp>
#include <ours/mm/stack.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/init.hpp>
#include <ours/task/scheduler.hpp>

#include <ustl/lazy_init.hpp>
#include <ustl/mem/object.hpp>

namespace ours::task {
namespace {
    /// The boot CPU's thread until the idlers exist. Static storage, since it is constructed before
    /// the slab. Not an IdlePowerThread: the boot context and the idle loop are separate roles, and
    /// IdlePowerThread::init() spawns, which allocates a stack, so it cannot run this early.
    ustl::LazyInit<Thread> BOOT_THREAD;

    /// Brings up the idler of |cpunum|, which need not be the running CPU.
    /// Requires CpuLocal::init() to have filled in the per-CPU offsets.
    ///
    /// For every CPU's scheduler the idler runs from here on. A CPU still to be started finds it as
    /// its current thread, on whose stack it starts. The boot CPU goes on as the boot thread, which
    /// its scheduler never learns of, until Thread::Current::become_idle() puts it on its idler.
    INIT_CODE
    auto init_idle_task_percpu(CpuNum cpunum) -> void {
        auto &idler = IdlePowerThread::Current::get(cpunum);
        idler.init(cpunum);

        if (cpunum != mm::CpuLocal::current_cpu()) {
            Thread::Current::set(&idler.thread(), cpunum);
        }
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

/// Declares the running CPU ready to be scheduled on, which each CPU does for itself on its way in.
/// Until then it stays out of the scheduler's Active mask, which select_target_cpu() consults
/// first, and is handed only threads no active CPU may run.
INIT_CODE
auto init_percpu() -> void {
    Scheduler::set_active(true);
}

INIT_CODE
auto init() -> void {
    // The boot thread could not be given an address space when it was made: init_early() runs
    // before init_vmm(). Attach it before the first context switch, so a null m_aspace means "not
    // attached yet" and nothing else; a kernel thread's null aspace left as "use the kernel page
    // table" would carry two meanings indistinguishable at the point of use.
    Thread::Current::get()->set_aspace(mm::VmAspace::kernel_aspace());

    cpu_possible_mask().for_each([](CpuNum cpu) {
        auto &scheduler = Scheduler::of(cpu);
        scheduler.init(cpu);

        init_idle_task_percpu(cpu);
    });

    init_percpu();
}

} // namespace ours::task