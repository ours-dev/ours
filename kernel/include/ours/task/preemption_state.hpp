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

#include <ustl/limits.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::task {
/// TODO(SmallHuaZi): From per thread to per scheduler.
class PreemptionState {
    using Self = PreemptionState;
    static_assert(MAX_CPU <= 64, "pending preemption mask fits in one 64-bit word");

  public:
    PreemptionState() = default;

    ~PreemptionState() = default;

    /// Whether preemption is enabled: no disable count is held and no timeslice extension is
    /// active.
    ///
    /// Behavior: m_counter packs only the two disable counts and the timeslice-extension bit, so
    /// zero is the exact enabled state. Interrupt handlers raise both disable counts in
    /// irq::enter_trap(), and NMIs touch no PreemptionState bookkeeping.
    [[nodiscard]]
    FORCE_INLINE
    auto is_preemption_enabled() const -> bool {
        return m_counter == 0;
    }

    FORCE_INLINE
    auto enable_eager_reschedule() -> void {
        DEBUG_ASSERT(eager_resched_disabled_count() > 0);
        m_counter -= EAGER_STEP;
        if ((m_counter & EAGER_MASK) != 0) {
            return;
        }

        if (m_pendings.load(std::memory_order_relaxed) != 0) [[unlikely]] {
            if (m_counter == 0) {
                flush_pending_local();
            }
            flush_pending_remote();
        }
    }

    FORCE_INLINE
    auto disable_eager_reschedule() -> void {
        DEBUG_ASSERT(eager_resched_disabled_count() < MAX_COUNT_VALUE);
        m_counter += EAGER_STEP;
    }

    FORCE_INLINE
    auto enable_preemption() -> void {
        DEBUG_ASSERT(preemption_disabled_count() > 0);
        m_counter -= PREEMPT_STEP;
        if (m_counter == 0 && m_pendings.load(std::memory_order_relaxed) != 0) [[unlikely]] {
            flush_pending_local();
        }
    }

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

    FORCE_INLINE
    auto add_pending() -> void {
        m_pendings.fetch_or(u64{1} << mm::CpuLocal::current_cpu(), std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto add_pending(CpuNum const cpu) -> void {
        m_pendings.fetch_or(u64{1} << cpu, std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto add_pending(CpuMask const mask) -> void {
        m_pendings.fetch_or(mask.to_u64(), std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto clear_pending() -> void {
        m_pendings.store(0, std::memory_order_relaxed);
    }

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

    /// Whether a reschedule request is pending for the calling CPU on this state.
    [[nodiscard]]
    FORCE_INLINE
    auto has_preempt_request() const -> bool {
        auto const pending = m_pendings.load(std::memory_order_relaxed);
        return pending != 0 && ((pending >> mm::CpuLocal::current_cpu()) & u64{1}) != 0;
    }

    /// Whether a reschedule request for |cpu| is queued in this state.
    [[nodiscard]]
    FORCE_INLINE
    auto has_pending(CpuNum const cpu) const -> bool {
        return ((m_pendings.load(std::memory_order_relaxed) >> cpu) & u64{1}) != 0;
    }

    /// Consumes the calling CPU's pending preemption bit and reports whether it was set.
    [[nodiscard]]
    FORCE_INLINE
    auto take_pending_local() -> bool {
        auto const pending = m_pendings.load(std::memory_order_relaxed);
        if (pending == 0) [[likely]] {
            return false;
        }
        auto const bit = u64{1} << mm::CpuLocal::current_cpu();
        if ((pending & bit) == 0) {
            return false;
        }
        return (m_pendings.fetch_and(~bit, std::memory_order_relaxed) & bit) != 0;
    }

    /// Holds off preemption of this thread until cancel_timeslice_extension().
    ///
    /// Behavior: |duration| is kept, but nothing ends the extension when it has passed. Zero or
    /// less cancels one.
    ///
    /// Returns:
    ///   - Whether an extension is in effect.
    auto set_timeslice_extension(Duration duration) -> bool;
    auto cancel_timeslice_extension() -> void;

    FORCE_INLINE
    auto ignore_local_pending() -> void {}

    FORCE_INLINE
    auto flush_pending_remote() -> void {
        if (m_pendings.load(std::memory_order_relaxed) != 0) [[unlikely]] {
            flush_pending_remote_slow();
        }
    }

    constexpr static auto MAX_COUNT_VALUE = ustl::NumericLimits<u8>::max();

  private:
    USTL_NO_MOVEABLE_AND_COPYABLE(PreemptionState);

    static constexpr auto PREEMPT_MASK = u32{0xFF};
    static constexpr auto PREEMPT_STEP = u32{1};
    static constexpr auto EAGER_SHIFT = usize{8};
    static constexpr auto EAGER_MASK = u32{0xFF} << EAGER_SHIFT;
    static constexpr auto EAGER_STEP = u32{1} << EAGER_SHIFT;
    static constexpr auto TIMESLICE_EXT_BIT = u32{1} << 16;

    [[nodiscard]]
    FORCE_INLINE
    auto raw_value() const -> u32 {
        return m_counter;
    }

    auto flush_pending() -> void;

    auto flush_pending_local() -> void;

    auto flush_pending_remote_slow() -> void;

    /// Local-CPU disable state: bits 0..7 preemption disable count, bits 8..15 eager-reschedule
    /// disable count, bit 16 timeslice extension. Zero means preemption is enabled. Interrupt
    /// handlers raise both counts in irq::enter_trap(), and NMIs leave this word untouched.
    u32 m_counter{0};

    std::atomic<Duration> m_timeslice_extension{};

    /// Bitmask of CPUs with a pending reschedule recorded on this thread's state.
    std::atomic<u64> m_pendings{0};
    static_assert(std::atomic<u64>::is_always_lock_free);
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_PREEMPTION_STATE_HPP
