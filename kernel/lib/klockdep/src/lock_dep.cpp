/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/chrono.hpp>
#include <ours/init.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/panic.hpp>
#include <ours/task/thread.hpp>

#include <array>
#include <atomic>

#include <arch/interrupt.hpp>
#include <gktl/init_hook.hpp>
#include <lockdep/config.hpp>
#include <lockdep/lock_class_state.hpp>
#include <lockdep/runtime_api.hpp>
#include <lockdep/thread_lock_state.hpp>
#include <logz4/log.hpp>

#if defined(CONFIG_LOCK_DEP) && defined(LOCK_DEP_ENABLED_FEATURE_LEVEL) &&                         \
    (LOCK_DEP_ENABLED_FEATURE_LEVEL >= 2)

namespace {
/// Per-CPU held-lock lists for irq-safe locks.
///
/// Kept as a statically constructed, cache-line-aligned array rather than in
/// CPU_LOCAL because `ThreadLockState` embeds an intrusive list whose empty
/// sentinel holds self-referential pointers that raw template memcpy in
/// `mm::CpuLocal::init()` would corrupt.
struct alignas(64) CpuLockStateSlot final {
    lockdep::ThreadLockState state;
};

std::array<CpuLockStateSlot, ours::MAX_CPU> CPU_LOCK_STATES{};
std::atomic<bool> LOOP_DETECTION_DIRTY{false};

auto loop_detector_thread(void *) -> i32 {
    while (true) {
        static_cast<void>(ours::task::Thread::Current::sleep_for(ours::Seconds(2),
                                                                 ours::task::Interruptible::No));
        if (LOOP_DETECTION_DIRTY.exchange(false, std::memory_order_acq_rel)) {
            static_cast<void>(lockdep::loop_detection_pass());
        }
    }
}

INIT_CODE
auto start_lockdep_loop_detector() -> void {
    auto *const thread = ours::task::Thread::spawn("lockdep-detector", loop_detector_thread,
                                                   nullptr, ours::task::DEFAULT_PRIORITY);
    if (thread == nullptr) {
        log::warn("lockdep: failed to spawn loop detector thread");
        return;
    }
    auto _ = thread->detach();
    static_cast<void>(thread->resume());
}

GKTL_INIT_HOOK(LockdepLoopDetector, start_lockdep_loop_detector, gktl::InitLevel::Threading + 1);
} // namespace

namespace lockdep {
auto system_get_thread_lock_state(ValidationOptions const options) -> ThreadLockState * {
    if (!ours::mm::CpuLocal::has_unit(0)) {
        return nullptr;
    }

    if ((options & ValidationOptions::IrqSafe) != ValidationOptions::None) {
        if (!arch::irqs_disabled()) {
            auto *const curr = ours::task::Thread::Current::get();
            if (curr == nullptr || curr->preemption_state().is_preemption_enabled()) {
                return nullptr;
            }
        }
        auto const cpu = ours::mm::CpuLocal::current_cpu();
        if (cpu >= ours::MAX_CPU || !ours::mm::CpuLocal::has_unit(cpu)) {
            return nullptr;
        }
        return &CPU_LOCK_STATES[cpu].state;
    }

    auto *const curr = ours::task::Thread::Current::get();
    if (curr == nullptr) {
        return nullptr;
    }
    return &curr->lock_context();
}

auto system_lock_validation_error(AcquiredLockEntry const &entry,
                                  AcquiredLockEntry const *const conflicting,
                                  ThreadLockState const &, LockResult const result) -> void {
    auto *const curr = ours::task::Thread::Current::get();
    char const *thread_name = "early-boot";
    ours::KoId tid = 0;
    if (curr != nullptr) {
        thread_name = curr->name();
        tid = curr->tid();
    }

    if (conflicting != nullptr) {
        log::error("lockdep: {} on thread '{}' (tid={}): lock='{}' (order={}) conflicts with '{}' "
                   "(order={})",
                   to_string(result), thread_name, tid, name_of(entry.id()), entry.order(),
                   name_of(conflicting->id()), conflicting->order());
    } else {
        log::error("lockdep: {} on thread '{}' (tid={}): lock='{}' (order={})", to_string(result),
                   thread_name, tid, name_of(entry.id()), entry.order());
    }
}

auto system_lock_validation_fatal(AcquiredLockEntry const &entry, ThreadLockState const &,
                                  LockResult const result) -> void {
    ours::panic("lockdep fatal violation: {} on lock='{}' (order={})", to_string(result),
                name_of(entry.id()), entry.order());
}

auto system_circular_lock_dependency_detected(LockClassId const root) -> void {
    auto *const root_state = LockClassState::from_id(root);
    log::error("lockdep: circular lock dependency detected involving '{}'", name_of(root));
    if (root_state == nullptr) {
        return;
    }
    for (usize i = 0; i < LockClassState::dependency_slots(); ++i) {
        auto *const dep = root_state->dependency_at(i);
        if (dep != nullptr) {
            log::error("lockdep:   edge '{}' -> '{}'", root_state->name(), dep->name());
        }
    }
}

auto system_trigger_loop_detection() -> void {
    LOOP_DETECTION_DIRTY.store(true, std::memory_order_release);
}
} // namespace lockdep

#endif
