/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_PREEMPTION_STATE_HPP
#define OURS_TASK_PREEMPTION_STATE_HPP 1

#include <ours/assert.hpp>
#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/types.hpp>

#include <atomic>

#include <arch/interrupt.hpp>
#include <ktl/rwonce.hpp>
#include <ustl/limits.hpp>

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
// Every byte a thread is made of has a name: a gap is a padding member, sized to be renamed into
// the next field that needs the room.
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wpadded"

/// What holds off the preemption of one thread, and the reschedule IPIs it has still to send.
///
/// Used by the thread itself and by interrupts on its CPU, which leave the counts as they found
/// them. Whether the CPU has to pick anew is not kept here: RescheduleRequest.
class PreemptionState {
    using Self = PreemptionState;
    static_assert(MAX_CPU <= 64, "the CPUs to ask fit in one 64-bit word");

  public:
    PreemptionState() = default;

    ~PreemptionState() = default;

    /// Whether preemption is enabled: no disable count is held and no timeslice extension is
    /// active.
    ///
    /// Behavior: interrupt handlers raise both disable counts in irq::enter_trap(), and NMIs touch
    /// none of this.
    [[nodiscard]]
    FORCE_INLINE
    auto is_preemption_enabled() const -> bool {
        return m_counter == 0 && !m_extension_active.load(std::memory_order_relaxed);
    }

    /// Whether a scope holds preemption off, whose end carries out a reschedule asked for
    /// meanwhile.
    ///
    /// Behavior: an extension does not count, since it can run out at any moment.
    [[nodiscard]]
    FORCE_INLINE
    auto is_held_off_by_scope() const -> bool {
        return (m_counter & COUNTS_MASK) != 0;
    }

    /// Ends a disable_eager_reschedule().
    ///
    /// Behavior: the last one sends the IPIs held back meanwhile, and then preempts the thread if
    /// that is due and nothing else holds it off.
    FORCE_INLINE
    auto enable_eager_reschedule() -> void {
        DEBUG_ASSERT(eager_resched_disabled_count() > 0);
        m_counter -= EAGER_STEP;
        if ((m_counter & EAGER_MASK) == 0) {
            flush_pending_remote();
            preempt_if_due();
        }
    }

    FORCE_INLINE
    auto disable_eager_reschedule() -> void {
        DEBUG_ASSERT(eager_resched_disabled_count() < MAX_COUNT_VALUE);
        m_counter += EAGER_STEP;
    }

    /// Ends a disable_preemption().
    ///
    /// Behavior: the last one preempts the thread if that is due and nothing else holds it off.
    FORCE_INLINE
    auto enable_preemption() -> void {
        DEBUG_ASSERT(preemption_disabled_count() > 0);
        m_counter -= PREEMPT_STEP;
        preempt_if_due();
    }

    /// Ends a disable_preemption() without preempting.
    ///
    /// Pre:
    ///   - The caller looks at should_preempt() itself, or has just come from a pick.
    FORCE_INLINE
    auto enable_preemption_delay_resched() -> void {
        DEBUG_ASSERT(preemption_disabled_count() > 0);
        m_counter -= PREEMPT_STEP;
    }

    FORCE_INLINE
    auto disable_preemption() -> void {
        DEBUG_ASSERT(preemption_disabled_count() < MAX_COUNT_VALUE);
        m_counter += PREEMPT_STEP;
    }

    /// Asks |cpus| to reschedule, at once or, while eager reschedules are off, when they are back
    /// on.
    ///
    /// Pre:
    ///   - |cpus| does not hold the calling CPU, which is asked with RescheduleRequest::raise().
    ///   - The thread cannot move to another CPU meanwhile.
    auto request_remote(CpuMask const &cpus) -> void;

    [[nodiscard]]
    FORCE_INLINE
    auto preemption_disabled_count() const -> u8 {
        return static_cast<u8>(m_counter & PREEMPT_MASK);
    }

    [[nodiscard]]
    FORCE_INLINE
    auto eager_resched_disabled_count() const -> u8 {
        return static_cast<u8>((m_counter & EAGER_MASK) >> EAGER_SHIFT);
    }

    /// Whether the thread, which runs here, is to be preempted at once.
    ///
    /// Behavior: an active timeslice extension answers no until it has run out. A caller that
    /// drops a count first misses no request: an interrupt before the drop leaves its request for
    /// this look, and one after it preempts the thread itself.
    [[nodiscard]]
    FORCE_INLINE
    auto should_preempt() -> bool {
        // The read of the request is a compiler barrier, so the caller's count is written by then.
        return RescheduleRequest::is_raised() && !is_held_off_by_scope() &&
               (!m_extension_active.load(std::memory_order_acquire) || !is_extension_holding());
    }

    /// Whether an active timeslice extension currently holds off an explicit reschedule.
    ///
    /// Behavior: arms the extension deadline on the first call, clears an expired extension, and
    /// answers false when no extension is active or it has run out.
    [[nodiscard]]
    FORCE_INLINE
    auto hold_extension_if_active() -> bool {
        return m_extension_active.load(std::memory_order_acquire) && is_extension_holding();
    }

    /// Holds off preemption of this thread for |duration| at most, counted from the first request
    /// to preempt it.
    ///
    /// Behavior: replaces an extension that is active. It ends with cancel_timeslice_extension(),
    /// or when it has run out: the CPU's preemption deadline is then set to its end. Zero or less
    /// cancels one.
    ///
    /// Returns:
    ///   - Whether an extension is in effect.
    auto set_timeslice_extension(Duration duration) -> bool;

    /// Ends the timeslice extension, if there is one.
    ///
    /// Behavior: preempts the thread if that is due and nothing else holds it off.
    auto cancel_timeslice_extension() -> void;

    /// Sends the reschedule IPIs held back so far.
    FORCE_INLINE
    auto flush_pending_remote() -> void {
        if (m_pending_remote.load(std::memory_order_relaxed) != 0) [[unlikely]] {
            flush_pending_remote_slow();
        }
    }

    constexpr static auto MAX_COUNT_VALUE = ustl::NumericLimits<u8>::max();

  private:
    PreemptionState(PreemptionState const &) = delete ("the counts are one thread's own");
    auto operator=(PreemptionState const &)
        -> PreemptionState & = delete ("the counts are one thread's own");

    static constexpr auto PREEMPT_MASK = u32{0xFF};
    static constexpr auto PREEMPT_STEP = u32{1};
    static constexpr auto EAGER_SHIFT = usize{8};
    static constexpr auto EAGER_MASK = u32{0xFF} << EAGER_SHIFT;
    static constexpr auto EAGER_STEP = u32{1} << EAGER_SHIFT;
    static constexpr auto COUNTS_MASK = PREEMPT_MASK | EAGER_MASK;

    FORCE_INLINE
    auto preempt_if_due() -> void {
        if (!arch::irqs_disabled() && should_preempt()) [[unlikely]] {
            preempt();
        }
    }

    static auto preempt() -> void;

    /// Whether the active extension still holds the thread on, now that it is to be preempted.
    ///
    /// Behavior: the first call starts its time. The one that finds it run out ends it.
    auto is_extension_holding() -> bool;

    auto flush_pending_remote_slow() -> void;

    /// Bits 0..7 preemption disable count, bits 8..15 eager-reschedule disable count.
    u32 m_counter{0};
    /// Whether a timeslice extension is active. Kept in its own atomic byte rather than inside
    /// m_counter so an interrupt expiring the extension never races a count update.
    std::atomic<bool> m_extension_active{false};
    static_assert(std::atomic<bool>::is_always_lock_free);
    [[maybe_unused]]
    u8 m_padding0{};
    [[maybe_unused]]
    u16 m_padding1{};

    /// How long the extension may hold, and when it ends: none until the first request to preempt.
    Duration m_extension_length{};
    TimePoint<> m_extension_end = INFINITE_TIME;

    /// The CPUs still to be sent a reschedule IPI, never the one the thread runs on. An interrupt
    /// adds to it between any two instructions of the thread.
    std::atomic<u64> m_pending_remote{0};
    static_assert(std::atomic<u64>::is_always_lock_free);
};
#pragma clang diagnostic pop
} // namespace ours::task

#endif // #ifndef OURS_TASK_PREEMPTION_STATE_HPP
