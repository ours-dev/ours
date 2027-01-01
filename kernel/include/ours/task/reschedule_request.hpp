/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_RESCHEDULE_REQUEST_HPP
#define OURS_TASK_RESCHEDULE_REQUEST_HPP 1

#include <ours/compiler.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/types.hpp>

#include <ktl/rwonce.hpp>

namespace ours::task {
/// A CPU's request to pick a thread anew: set when one may have to run before the running one, and
/// answered by the next pick.
///
/// The CPU's own, and not the running thread's: whichever thread runs next on the CPU can answer
/// it, and a thread that moves away leaves it behind. Written only by its CPU, in a thread or in an
/// interrupt; another CPU asks with an IPI (IpiService::send_resched()), whose handler raises it.
class RescheduleRequest final {
  public:
    RescheduleRequest() = delete;

    /// Asks the calling CPU to pick a thread anew at its next preemption point.
    FORCE_INLINE
    static auto raise() -> void {
        mm::CpuLocal::write(RAISED, true);
    }

    /// Whether the calling CPU has been asked.
    [[nodiscard]]
    FORCE_INLINE
    static auto is_raised() -> bool {
        return mm::CpuLocal::read(RAISED);
    }

    /// Whether |cpu| has been asked, which may have changed by the time the caller looks.
    [[nodiscard]]
    static auto is_raised(CpuNum const cpu) -> bool {
        return ktl::read_once(mm::CpuLocal::access(RAISED, cpu));
    }

  private:
    friend class Scheduler;

    /// Takes the request back, once a pick has answered it.
    FORCE_INLINE
    static auto clear() -> void {
        mm::CpuLocal::write(RAISED, false);
    }

    CPU_LOCAL static inline bool RAISED{false};
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_RESCHEDULE_REQUEST_HPP
