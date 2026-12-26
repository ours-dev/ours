/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/arch/idle_power_thread.hpp>
#include <ours/arch/x86/feature.hpp>
#include <ours/init.hpp>
#include <ours/mm/cpu_local.hpp>

#include <atomic>

#include <arch/x86/cpuid_observer.hpp>
#include <gktl/counter.hpp>
#include <gktl/init_hook.hpp>
#include <idle_states/idle_states.hpp>
#include <logz4/log.hpp>

// NOLINTBEGIN(readability-identifier-naming): named like every other GKTL_COUNTER in the tree.
GKTL_COUNTER(IDLE_MONITOR_WAKES, "idle.monitor_wakes");
// NOLINTEND(readability-identifier-naming)

namespace ours {
namespace {
    /// What a CPU's monitor word says: whether the CPU is waiting in MWAIT on
    /// it, or about to.
    enum class MonitorState : u32 {
        NotWaiting = 0,
        Waiting = 1,
    };

    /// The span MONITOR watches. CPUID leaf 5 gives the real one; 64 bytes,
    /// a cache line, is what every x86 part this kernel runs on has.
    constexpr usize MONITOR_LINE = 64;

    /// A CPU's monitor word, alone on its line: MONITOR watches the whole
    /// line, so anything else on it that another CPU writes would end the
    /// wait for nothing. Zero is NotWaiting, so the per-CPU image needs no
    /// initialiser.
    struct alignas(MONITOR_LINE) MonitorLine {
        std::atomic<MonitorState> state;
    };
    CPU_LOCAL MonitorLine MONITOR;

    /// The states an idle CPU may wait in, the boot CPU's, which every CPU
    /// is taken to share: C1 alone until ArchIdlePowerThread::find_states() has
    /// asked CPUID, and never written again after.
    idle_states::IdleStates IDLE_STATES;

    /// CPUID leaves 0, 1, 5 and 6, as idle_states wants them.
    struct VendorLeaf {
        static constexpr u32 LEAF = 0;
        static constexpr u32 SUBLEAF = 0;
        u32 max_leaf = 0;
        bool intel = false;
        auto observe(u32 const eax, u32 const ebx, u32 const ecx, u32 const edx) -> void {
            max_leaf = eax;
            // "GenuineIntel", in EBX, EDX, ECX.
            intel = ebx == 0x756e6547 && edx == 0x49656e69 && ecx == 0x6c65746e;
        }
    };
    struct SignatureLeaf {
        static constexpr u32 LEAF = 1;
        static constexpr u32 SUBLEAF = 0;
        u32 eax = 0;
        auto observe(u32 const a, u32, u32, u32) -> void {
            eax = a;
        }
    };
    struct ThermalAndPowerLeaf {
        static constexpr u32 LEAF = 6;
        static constexpr u32 SUBLEAF = 0;
        bool arat = false;
        auto observe(u32 const eax, u32, u32, u32) -> void {
            arat = (eax & 0x4) != 0;
        }
    };
    struct MwaitLeaf {
        static constexpr u32 LEAF = 5;
        static constexpr u32 SUBLEAF = 0;
        idle_states::MwaitLeaf leaf{};
        auto observe(u32, u32, u32 const ecx, u32 const edx) -> void {
            leaf = {.ecx = ecx, .edx = edx};
        }
    };

    /// Says which states an idle CPU waits in, once the console is up; they
    /// were found long before, on the boot CPU alone (find_states()).
    INIT_CODE
    auto log_idle_states() -> void {
        if (!FEATURE_HAS_MONITOR) {
            log::info("idle: HLT, C1");
            return;
        }
        log::info("idle: MWAIT, {} states", IDLE_STATES.states().size());
        for (auto const &state: IDLE_STATES.states()) {
            auto note = "";
            if (!IDLE_STATES.is_enabled(state)) {
                note = ", not enabled";
            }
            log::info("idle:   {} (hint {:#04x}, exit {} us){}", state.name, state.mwait_hint,
                      state.exit_latency_us, note);
        }
    }
    GKTL_INIT_HOOK(LogIdleStates, log_idle_states, gktl::InitLevel::Platform);
} // namespace

auto ArchIdlePowerThread::idle(Duration const last_idle, Duration const until_deadline) -> void {
    if (!FEATURE_HAS_MONITOR) {
        // `sti` takes effect after the next instruction, so `sti; hlt` closes the window between
        // checking for runnable work with interrupts off and halting.
        asm volatile("sti; hlt" ::: "memory");
        return;
    }

    auto until_us = idle_states::IdleStates::NO_DEADLINE;
    if (until_deadline != Duration::max()) {
        until_us = static_cast<u64>(duration_cast<Microseconds>(until_deadline).count());
    }
    auto const &chosen = IDLE_STATES.pick(
        static_cast<u64>(duration_cast<Microseconds>(last_idle).count()), until_us);

    auto &state = mm::CpuLocal::access(MONITOR).state;
    state.store(MonitorState::Waiting, std::memory_order_relaxed);
    asm volatile("monitor" : : "a"(&state), "c"(0), "d"(0) : "memory");
    if (state.load(std::memory_order_acquire) == MonitorState::Waiting) {
        asm volatile("sti; mwait" : : "a"(chosen.mwait_hint), "c"(0) : "memory");
    } else {
        asm volatile("sti" ::: "memory");
    }

    // Acquire, as the load above: a waker that wrote the word did so after
    // queueing whatever it woke this CPU for, and the caller is about to look.
    if (state.exchange(MonitorState::NotWaiting, std::memory_order_acquire) ==
        MonitorState::NotWaiting) {
        IDLE_MONITOR_WAKES.add(1);
    }
}

auto ArchIdlePowerThread::wake(CpuNum const cpu) -> bool {
    if (!FEATURE_HAS_MONITOR) {
        return false;
    }
    // Release orders prior queue mutations or power-state updates before the monitor wakeup.
    return mm::CpuLocal::access(MONITOR, cpu)
               .state.exchange(MonitorState::NotWaiting, std::memory_order_acq_rel) ==
           MonitorState::Waiting;
}

INIT_CODE
auto ArchIdlePowerThread::find_states() -> void {
    if (!FEATURE_HAS_MONITOR) {
        return;
    }
    auto vendor = VendorLeaf();
    arch::dispatch_cpuid(vendor);
    auto signature = SignatureLeaf();
    arch::dispatch_cpuid(signature);
    auto mwait = MwaitLeaf();
    if (vendor.max_leaf >= MwaitLeaf::LEAF) {
        arch::dispatch_cpuid(mwait);
    }
    auto power = ThermalAndPowerLeaf();
    if (vendor.max_leaf >= ThermalAndPowerLeaf::LEAF) {
        arch::dispatch_cpuid(power);
    }
    IDLE_STATES = idle_states::IdleStates::for_cpu({
        .intel = vendor.intel,
        .signature = idle_states::decode_signature(signature.eax),
        .mwait = mwait.leaf,
        .arat = power.arat,
    });
}

auto ArchIdlePowerThread::waits_in_mwait() -> bool {
    return FEATURE_HAS_MONITOR;
}

auto ArchIdlePowerThread::num_monitor_wakes(CpuNum const cpu) -> u64 {
    return static_cast<u64>(IDLE_MONITOR_WAKES.get(cpu));
}
} // namespace ours
