/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TIME_CLOCK_SOURCE_HPP
#define OURS_TIME_CLOCK_SOURCE_HPP 1

#include <ours/status.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/time/types.hpp>
#include <ours/types.hpp>
#include <ours/vdso_time_page.hpp>

#include <atomic>

#include <gktl/canary.hpp>
#include <gktl/vtable_packer.hpp>
#include <lockdep/lock_class.hpp>
#include <mtl/ratio.hpp>
#include <ustl/collections/intrusive/list.hpp>

namespace ours::time {
/// Describes how Ring 3 may read a `ClockSource`'s counter without trapping into the kernel.
struct ClockSourceUserCounter {
    ClockReadMode mode = ClockReadMode::SyscallFallback;
    PhysAddr mmio_phys{};
    u64 mmio_offset = 0;
};

class ClockSource {
    using Self = ClockSource;

  public:
    enum class Flags {
        None = 0,
        Enrolled = 0_bit,
        HpClock = 1_bit,
        Unstable = 2_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    class Default;

    /// Describes how Ring 3 may read this source's counter without trapping into the kernel.
    using UserCounter = ClockSourceUserCounter;

    /// How good a time source this is, higher being better. The HPET rates itself 250, leaving room
    /// above for an invariant TSC (300) and below for a worse counter (an ACPI PM timer).
    /// enqueue_source() keeps the registered list in descending order of it, so
    /// select_best_source() walks from the front.
    using Rating = u32;

    struct Vtable {
        template <auto Member>
        using Packer = gktl::VtablePacker<Self, Member>;

        auto (*read)(Self *) -> Ticks;
        auto (*enable)(Self *) -> Status;
        auto (*disable)(Self *) -> Status;
        auto (*suspend)(Self *) -> Status;
        auto (*resume)(Self *) -> Status;
    };

    /// Registers |self| as a source ticking at |hz|, and switches the kernel clocks to it if it is
    /// the best one enrolled so far. The frequency is turned into the tick-to-nanosecond ratio
    /// once, so nothing downstream sees a raw Hz. Requires a 64-bit counter: Clock reads it through
    /// an unsigned subtraction from a fixed anchor and never re-anchors, so a narrower counter
    /// would wrap under it.
    static auto enroll(Self *self, usize hz, Rating rating) -> Status;

    /// Returns the currently active clock source, or null before any source has been enrolled.
    [[nodiscard]]
    static auto current() -> Self * {
        return CURRENT_CLKSRC.load(std::memory_order_acquire);
    }

    [[nodiscard]]
    auto user_counter() const -> UserCounter const & {
        return m_user_counter;
    }

    /// Configures how Ring 3 may sample this source's counter.
    ///
    /// Pre:
    ///   - called before `enroll()`.
    auto set_user_counter(UserCounter const &counter) -> void {
        DEBUG_ASSERT(!(m_flags & Flags::Enrolled), "user_counter must be set before enroll()");
        m_user_counter = counter;
    }

    [[nodiscard]]
    auto name() const -> char const * {
        return m_name;
    }

    [[nodiscard]]
    auto freq_hz() const -> usize {
        return m_freq_hz;
    }

    /// Scales a count of this source's ticks to nanoseconds, exactly, through mtl::Ratio's 96-bit
    /// intermediate. That is why Clock can use an affine map instead of a (mult, shift) pair, which
    /// stays exact only while the delta is bounded.
    [[nodiscard]]
    auto ticks_to_time(Ticks ticks) const -> Duration {
        return Duration(m_ticks_to_ns.scale(ticks));
    }

    [[nodiscard]]
    auto ns_numerator() const -> u32 {
        return m_ticks_to_ns.numerator();
    }

    [[nodiscard]]
    auto ns_denominator() const -> u32 {
        return m_ticks_to_ns.denominator();
    }

    /// The raw counter, in this source's own ticks. Unsigned on purpose: these are hardware
    /// counters that wrap, and Clock reads them by subtracting a fixed anchor, which gives the
    /// right answer across a wrap only in unsigned arithmetic.
    auto read() -> Ticks {
        if (m_vtable->read) {
            return m_vtable->read(this);
        }

        return 0;
    }

    auto enable() -> Status {
        if (m_vtable->enable) {
            return m_vtable->enable(this);
        }
        return Status::Unsupported;
    }

    auto disable() -> Status {
        if (m_vtable->disable) {
            return m_vtable->disable(this);
        }
        return Status::Unsupported;
    }

    auto suspend() -> Status {
        if (m_vtable->suspend) {
            return m_vtable->suspend(this);
        }
        return Status::Unsupported;
    }

    auto resume() -> Status {
        if (m_vtable->resume) {
            return m_vtable->resume(this);
        }
        return Status::Unsupported;
    }

    ClockSource(char const *name, Vtable const *, Flags flags = Flags::None,
                UserCounter user_counter = {});

    ~ClockSource() = default;

  private:
    friend struct ClockSourceTestAccess;
    ustl::collections::intrusive::ListMemberHook<> m_managed_hook;
    USTL_DECLARE_HOOK_OPTION(Self, m_managed_hook, ManagedOption);
    USTL_DECLARE_LIST(Self, List, ManagedOption);

    // Declared ahead of the methods below so their TA_REQUIRES can name it.
    static lockdep::Lock<sync::Mutex> REGISTERED_SOURCES_MUTEX;
    static List REGISTERED_SOURCES TA_GUARDED(REGISTERED_SOURCES_MUTEX);

  protected:
    /// Whether `select_best_source()` considers the currently active source as a candidate.
    enum class SelectPolicy : bool {
        Any,
        SkipCurrent,
    };

    TA_REQUIRES(REGISTERED_SOURCES_MUTEX)
    static auto enqueue_source(Self *self) -> void;

    TA_REQUIRES(REGISTERED_SOURCES_MUTEX)
    static auto select_best_source(SelectPolicy policy = SelectPolicy::Any) -> Self *;

    gktl::Canary m_canary;
    Vtable const *m_vtable;
    char const *m_name;
    Flags m_flags;

    /// Ticks to nanoseconds; set once by enroll() from |m_freq_hz|.
    mtl::Ratio<u32> m_ticks_to_ns;

    Rating m_rating;
    usize m_freq_hz;

    /// Reserved for a watchdog that is not written yet: the largest delta this counter can
    /// represent before it wraps, and the last value seen, by which a watchdog notices a source
    /// that has jumped and marks it Flags::Unstable. Neither is read.
    Ticks m_max_cycle;
    Ticks m_last_cycle;

    UserCounter m_user_counter;

    /// Written only under REGISTERED_SOURCES_MUTEX; read atomically by current() and lock-free
    /// diagnostic callers.
    static std::atomic<Self *> CURRENT_CLKSRC;
};

/// Jiffies: the software clock source that a periodic tick advances. It is the fallback before any
/// hardware counter has been found, and the yardstick the local APIC calibrates against. Only a
/// periodic tick advances it: once its CPU runs one-shot, which has no tick, it stands still, read
/// by nothing.
///
/// Only the counter half is live. read() and advance_ticks() work (the periodic tick calls the
/// latter), but init() has no definition and SOURCE is never filled, so it is not enrolled as a
/// ClockSource and get() must not be called. Until it is, SteadyClock has no source and reads zero,
/// until the HPET enrolls at InitLevel::ReferenceTimer.
class ClockSource::Default {
    using Self = ClockSource::Default;

  public:
    static auto init() -> void;

    static auto read() -> Ticks;

    /// Not usable yet: init() is unimplemented, so SOURCE is null.
    static auto get() -> ClockSource & {
        DEBUG_ASSERT(SOURCE, "The jiffies clock source has not been built yet");
        return *SOURCE;
    }

    /// The CPU that advances jiffies (CPUNUM): the boot CPU, the first to bind a tick device. It
    /// never changes, so it is the one CPU that may not go offline (task::take_cpu_offline()).
    /// INVALID_CPU_NUM before any CPU has bound one.
    [[nodiscard]]
    static auto cpunum() -> CpuNum {
        return CPUNUM;
    }

  private:
    friend class TickDevice;

    static auto advance_ticks(Ticks num_ticks) -> void;

    static auto advance_time(Duration delta) -> void;

    static inline ClockSource *SOURCE;

    /// The one CPU that advances jiffies, so a tick on every CPU does not advance it once per CPU.
    /// Nobody until the first CPU binds a tick device (TickDevice::rebind_device claims it), since
    /// only a CPU with a running device is sure to tick.
    static inline CpuNum CPUNUM = INVALID_CPU_NUM;

    /// One unit is 1/HZ second. Atomic and lock-free: one CPU writes it and every reader only loads
    /// it. A spin lock would not do, since the IrqSave option is inert (see TimerQueue's note) and
    /// the tick interrupt could land on this CPU while read() held the lock, leaving
    /// advance_ticks() spinning on a lock held by the code it interrupted. Relaxed ordering is
    /// enough: the counter carries no data with it, and only ClockSource::Default::CPUNUM writes
    /// it.
    static inline std::atomic<Ticks> TICKS;
    static inline Ticks LAST_TICKS;
    static inline TimePoint<> NEXT_PERIOD;
};

} // namespace ours::time

#endif // #ifndef OURS_TIME_CLOCK_SOURCE_HPP