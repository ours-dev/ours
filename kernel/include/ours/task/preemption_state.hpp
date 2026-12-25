/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_PREEMPTION_STATE_HPP
#define OURS_TASK_PREEMPTION_STATE_HPP 1

#include <ours/assert.hpp>
#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/types.hpp>

#include <atomic>

#include <ustl/bitfields.hpp>
#include <ustl/limits.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::task {
/// TODO(SmallHuaZi): From per thread to per scheduler.
class PreemptionState {
    using Self = PreemptionState;

  public:
    PreemptionState() : m_counter(), m_pendings() {
        m_counter.set<Tag::NoReschedEager>(true);
        m_counter.set<Tag::NoReschedPreempt>(true);
    }

    ~PreemptionState() = default;

    /// Enabled iff no disable count is outstanding and no timeslice extension is in force.
    ///
    /// Behavior: the word also packs the two NoResched flags, which say nothing about whether
    /// preemption is allowed and are left out: NoReschedPreempt is clear while a request this CPU
    /// made for itself is pending, and nothing clears NoReschedEager. There is no interrupt or NMI
    /// term: an interrupt handler is covered by the two disable counts irq::enter_trap() raises,
    /// and an NMI takes no bookkeeping by design (see Tag).
    FORCE_INLINE
    auto is_preemption_enabled() const -> bool {
        return preemption_disabled_count() == 0 && eager_resched_disabled_count() == 0 &&
               !m_counter.get<Tag::TimesliceExtension>();
    }

    FORCE_INLINE
    auto enable_eager_reschedule() -> void {
        auto const old_state = m_counter.sub<Tag::EagerReschedDisabledCounter>(1);
        if (old_state > 1) {
            return;
        }

        if (is_preemption_enabled()) {
            flush_pending_local();
        }
        flush_pending_remote();
    }

    FORCE_INLINE
    auto disable_eager_reschedule() -> void {
        m_counter.add<Tag::EagerReschedDisabledCounter>(1);
    }

    FORCE_INLINE
    auto enable_preemption() -> void {
        m_counter.sub<Tag::PreemptionDisabledCounter>(1);
        if (is_preemption_enabled()) {
            flush_pending_local();
        }
    }

    FORCE_INLINE
    auto enable_preemption_delay_resched() -> void {
        DEBUG_ASSERT(preemption_disabled_count() > 0);
        m_counter.sub<Tag::PreemptionDisabledCounter>(1);
    }

    FORCE_INLINE
    auto disable_preemption() -> void {
        DEBUG_ASSERT(preemption_disabled_count() < MAX_COUNT_VALUE);
        m_counter.add<Tag::PreemptionDisabledCounter>(1);
    }

    FORCE_INLINE
    auto add_pending(CpuMask mask = CpuMask::of(Cpu::id())) -> void {
        if (mask.test(Cpu::id())) {
            m_counter.set<Tag::NoReschedPreempt>(false);
        }

        m_pendings.store(m_pendings.load() | mask);
    }

    FORCE_INLINE
    auto clear_pending() -> void {
        m_counter.set<Tag::NoReschedPreempt>(1);
        m_counter.set<Tag::NoReschedEager>(1);
        m_pendings.store(CpuMask());
    }

    FORCE_INLINE
    auto preemption_disabled_count() const -> u8 {
        return m_counter.get<Tag::PreemptionDisabledCounter>();
    }

    FORCE_INLINE
    auto eager_resched_disabled_count() const -> u8 {
        return m_counter.get<Tag::EagerReschedDisabledCounter>();
    }

    FORCE_INLINE
    auto has_preempt_request() const -> bool {
        return !m_counter.get<Tag::NoReschedPreempt>();
    }

    /// Whether a reschedule request for |cpu| is queued in this state.
    [[nodiscard]]
    FORCE_INLINE
    auto has_pending(CpuNum const cpu) const -> bool {
        return m_pendings.load(std::memory_order_relaxed).test(cpu);
    }

    /// Consumes the local CPU's pending preemption: clears its bit in the mask and the request
    /// flag, and says whether there was one. The two live apart (add_pending() sets both), so
    /// clearing the mask bit alone would leave has_preempt_request() true forever. The answer goes
    /// to the caller, who owns the preemption.
    [[nodiscard]]
    FORCE_INLINE
    auto take_pending_local() -> bool {
        auto const this_cpu = Cpu::id();
        auto const pending = m_pendings.load();
        if (!pending.test(this_cpu)) {
            return false;
        }
        m_pendings.store(pending & ~CpuMask::of(this_cpu));
        m_counter.set<Tag::NoReschedPreempt>(true);
        return true;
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

    auto flush_pending_remote() -> void;

    constexpr static auto MAX_COUNT_VALUE = ustl::NumericLimits<u8>::max();

  private:
    USTL_NO_MOVEABLE_AND_COPYABLE(PreemptionState);

    FORCE_INLINE
    auto raw_value() const -> u32 {
        return m_counter.into<u32>();
    }

    auto flush_pending() -> void;

    auto flush_pending_local() -> void;

    /// The word keeps no interrupt nesting counts:
    ///
    ///  - The IRQ preamble already raises both disable counts, so is_preemption_enabled() is false
    ///    for the whole handler; that question needs only the disable counts and the timeslice
    ///    extension.
    ///  - Nothing needs a nesting count's other uses: no deferred work runs on interrupt exit, and
    ///    one preamble serves every vector, #PF included, so a count there could not tell a page
    ///    fault from a device interrupt.
    ///  - The NMI path does none of arch_handle_exception()'s bookkeeping: an NMI lands anywhere,
    ///    halfway through the IRQ preamble included, and must not touch the state beneath it.
    ///
    /// Nesting belongs to the CPU, not the thread: while any handler is on the stack the thread
    /// cannot switch, and the disable counts already nest, so only the outermost exit takes a
    /// pending preemption. "Is this CPU handling an interrupt" is answered per CPU by
    /// irq::current_frame(), which entry sets and exit restores; logz4 and the sampling profiler
    /// read it.
    enum class Tag {
        PreemptionDisabledCounter,
        EagerReschedDisabledCounter,

        NoReschedPreempt,
        NoReschedEager,
        TimesliceExtension,
    };

    template <Tag Id, usize Bits, typename Type>
    using Field = ustl::Field<ustl::bitfields::Id<Id>, ustl::bitfields::Bits<Bits>,
                              ustl::bitfields::Type<Type>>;

    using BitField = ustl::BitFields<Field<Tag::PreemptionDisabledCounter, 8, u8>,   // Bits 0..7
                                     Field<Tag::EagerReschedDisabledCounter, 8, u8>, // Bits 8..15
                                     Field<Tag::NoReschedPreempt, 1, bool>,          // Bit 16
                                     Field<Tag::NoReschedEager, 1, bool>,            // Bit 17
                                     Field<Tag::TimesliceExtension, 1, bool>         // Bit 18
                                     >;
    BitField m_counter;

    std::atomic<Duration> m_timeslice_extension;

    /// CPUs whose current threads need a pending reschedule.
    std::atomic<CpuMask> m_pendings;
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_PREEMPTION_STATE_HPP
