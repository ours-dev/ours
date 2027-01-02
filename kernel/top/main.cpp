#include <ours/boot/handoff.hpp>
#include <ours/boot/options.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/init.hpp>
#include <ours/ipi_service.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/start.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <userabi/userboot.hpp>

/// Init calls
#include <ours/mm/early_mem.hpp>
#include <ours/mm/init.hpp>
#include <ours/phys/handoff.hpp>
#include <ours/platform/acpi.hpp>
#include <ours/platform/init.hpp>
#include <ours/task/init.hpp>

#include <arch/boot_marker.hpp>
#include <ccrt/runtime.hpp>
#include <gktl/init_hook.hpp>
#include <logz4/log.hpp>

using gktl::InitLevel;
using ours::task::Thread;

namespace ours {
namespace {
    /// Not INIT_CODE, and it is the one function on the boot path that must not be: it has the
    /// `.init*` sections unmapped partway through and then keeps running, so its own instructions
    /// lie outside them. The INIT_CODE work is reached through calls that have returned by then
    /// (init_arch(), init_platform()).
    auto labour_routine(void *) -> i32 {
        init_arch();
        set_init_level(InitLevel::Platform);
        init_platform();
        set_init_level(InitLevel::Complete);

        // Both init_arch() and init_platform() have returned, so every
        // INIT_CODE frame this thread ever entered is gone and nothing below
        // reaches into the `.init*` sections, which this unmaps: the CpuLocal
        // template there is only ever a source to copy from (see
        // cpu_local.cpp's canonical_base).
        // This function itself is not INIT_CODE, which is the other half of
        // the condition -- see the note on its definition.
        mm::EarlyMem::reclaim_init_area();

        // Here and not earlier: it reads the kernel package out of the
        // handoff and allocates whole frames for the decompressed copy, so
        // it needs the frame allocator, and it will shortly need to create
        // threads. It is also deliberately after reclaim_init_area(), so
        // that the pages it takes come from the pool the reclaim has already
        // returned rather than competing with it.
        userabi::userboot_init();

        return 0;
    }
} // namespace

/// Called from arch code once `PhysBoot` is in the handoff and early memory is up.
///
/// Assumptions:
///     1). The early memory allocator has been initialized.
extern "C" INIT_CODE
auto start_kernel(PhysAddr handoff) -> void {
    arch::boot_marker('C');
    ccrt::init_global_static_objects();
    arch::boot_marker('B');

    // Everything below logs through logz4; install the serial logger first
    // so early failures are visible.
    init_bootstrap_logging();
    arch::boot_marker('L');

    boot::setup_handoff(handoff);
    boot::setup_options();
    arch::boot_marker('H');

    mm::CpuLocal::init_early();
    arch::boot_marker('U');

    task::init_early();
    arch::boot_marker('T');

    init_arch_early();
    arch::boot_marker('X');

    // From here on each step is preceded by the level it brings up, which runs the hooks of every
    // level before it. They are in dependency order.
    init_platform_early();

    // Every CPU's units, and the objects in them: allocated out of the page allocator, so no
    // earlier; and the slab below wants a per-CPU cache per MemCache, so no later.
    set_init_level(InitLevel::CpuLocal);
    mm::CpuLocal::init();

    // The kernel object heap: the object caches, and kmalloc on top of them.
    // (The VMM's own vmalloc heap is a later step, inside init_vmm().)
    set_init_level(InitLevel::Heap);
    mm::init_cache();

    set_init_level(InitLevel::Vmm);
    mm::init_vmm();

    // Interrupts, the timers and the clock come up in hooks alone.
    set_init_level(InitLevel::Threading);
    task::init();
    set_init_level(InitLevel::Arch);

    auto const laborer = Thread::spawn("laborer", labour_routine, nullptr, task::DEFAULT_PRIORITY);
    laborer->set_cpu_affinity_hard(CpuMask::of(0));
    // detach() fails only for a thread that is already Dead or that a
    // join() has claimed, and one just spawned is neither; resume()
    // answers only Ok.
    [[maybe_unused]]
    auto const detached = laborer->detach();
    DEBUG_ASSERT(Status::Ok == detached);
    auto _ = laborer->resume();

    Thread::Current::become_idle();
}

/// The tail of an application CPU's bring-up, reached from the arch entry --
/// on x86, x86_start_nonboot_cpu() -- once that CPU is running on its own
/// per-CPU area, GDT, IDT, TSS and local APIC. It ends by publishing the CPU,
/// then falls into the idle loop the first reschedule preempts.
///
/// Everything that another CPU could have prepared already has been. The boot
/// CPU built this CPU's Scheduler, TimerQueue and the rest of its per-CPU
/// objects in CpuLocal::init(), and its idle thread in task::init() -- because
/// a sleep or a wait-queue timeout started on the boot CPU may name a CPU that
/// has not booted yet. What is left here is only what this CPU must do for
/// itself.
extern "C" [[noreturn]]
auto start_nonboot_cpu() -> void {
    // The half of task::init() that only the CPU it concerns can run; the boot
    // CPU runs it from init() itself.
    task::init_percpu();

    // Published last, and deliberately: `Online` is what x86_bring_aps()
    // spins on before it starts the next CPU and reuses the single trampoline
    // data page, and what Scheduler::Balancer::select_target_cpu() falls back to when
    // no scheduler is Active anywhere. Setting it any earlier would advertise
    // a CPU that cannot yet take a thread.
    Cpu::set_state(Cpu::State::Online);
    log::info("CPU[{}] is online", Cpu::id());

    task::IdlePowerThread::Current::run();
}
} // namespace ours
