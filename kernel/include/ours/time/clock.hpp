/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TIME_CLOCK_HPP
#define OURS_TIME_CLOCK_HPP 1

#include <ours/chrono.hpp>
#include <ours/status.hpp>
#include <ours/sync/seqlock.hpp>
#include <ours/time/anchor_page.hpp>
#include <ours/time/clock_type.hpp>
#include <ours/time/types.hpp>

#include <gktl/canary.hpp>

namespace ours::time {
/// A clock is an affine map from a ClockSource's counter to nanoseconds, pinned at one point, the
/// anchor, so that switching sources does not make time jump. now() is a pure function of the
/// counter: it reads the anchor, reads the counter, scales the difference, and writes nothing. The
/// only writer is a source switch, and the delta can grow without bound because
/// ClockSource::ticks_to_time() scales through a 96-bit intermediate.
class Clock {
    using Self = Clock;

  public:
    using TimePoint = TimePoint<Self>;

    Clock();

    /// Zero until a source has been installed: nothing has started counting, so nothing has
    /// elapsed. Early boot reads the clock before one exists (page ageing, the scheduler clock),
    /// and a zero there is a delta of zero.
    [[nodiscard]]
    auto now() const -> TimePoint;

    /// The clock source's raw counter, with none of the scaling now() applies. Zero before a source
    /// has been registered.
    [[nodiscard]]
    auto ticks() const -> Ticks;

    /// Installs |source|, keeping now() continuous across the switch: the time under the old source
    /// at the moment of the switch becomes the anchor time under the new one.
    auto change_source(ClockSource *source) -> Status;

    /// Same as change_source() but skips the "already installed" shortcut;
    /// the anchor is re-pinned even when |source| is the current one.
    auto override_source(ClockSource *source) -> Status;

    [[nodiscard]]
    auto source() const -> ClockSource *;

    [[nodiscard]]
    auto reading() const -> AnchorReading;

  private:
    /// The point the affine map is pinned at: reading |ticks| on |source| meant |time| had elapsed
    /// since the epoch. Three words, snapshotted as a unit under the seqlock, since a new |source|
    /// with the old |ticks| would compute nonsense.
    struct Anchor {
        ClockSource *source;
        Ticks ticks;
        Duration time;
    };

    static auto time_of(Anchor const &anchor) -> Duration;

    gktl::Canary m_canary;

    /// A source switch is the only writer. Readers never block on it, since now() is called from
    /// interrupt handlers and from under the scheduler's locks.
    sync::SeqLock m_seqlock;
    Anchor m_anchor;
};

class SystemClock {
    using Self = SystemClock;

  public:
    using TimePoint = TimePoint<Self>;

    static auto now() -> TimePoint;

    static auto ticks() -> Ticks;

    /// Nanoseconds added to the monotonic clock to get the boot clock.
    /// Zero: nothing sets the epoch, and there is no suspend.
    [[nodiscard]]
    static auto boot_offset() -> i64;

    // For changes on ClockSource is able to notify system clock.
    static auto notify(ClockSource *source) -> Status;

  private:
    static inline Clock CLOCK;
    static inline TimePoint REAL_BASE;
};

class SteadyClock {
    using Self = SteadyClock;

  public:
    using TimePoint = TimePoint<Self>;

    /// The monotonic time since the first clock source was enrolled, in nanoseconds. It is not
    /// wall-clock time; that is SystemClock. Takes no parameters.
    ///
    /// Returns a TimePoint of this clock: subtract two for the Duration elapsed, or add a
    /// Duration to make a deadline. The resolution is one tick of the source, so two calls close
    /// together may return the same value.
    ///
    /// Until a source is enrolled it returns zero and stands still. That is valid as a timestamp,
    /// but not as the base of a deadline or a wait, which the clock would never reach. The
    /// platform must enroll a source by InitLevel::ReferenceTimer, so code after that level need not care.
    /// The source must also advance by itself, with interrupts off too, and read the same on
    /// every CPU.
    ///
    /// It takes no lock, so it may be called on any CPU, with locks held, with interrupts off and
    /// from interrupt handlers. It may not be called:
    ///   - before the kernel's static constructors have run;
    ///   - from an NMI handler: one that lands inside a source switch on its own CPU spins for
    ///     ever.
    ///
    /// Edge cases:
    ///   - a reading that races a source switch may be slightly ahead of those taken right after;
    ///   - now() + Duration::max() overflows. For no deadline, use Deadline::infinite().
    static auto now() -> TimePoint;

    /// The raw counter of the current source. Not for deadlines: there is no duration-to-ticks
    /// conversion, and a count means nothing across a source switch.
    static auto ticks() -> Ticks;

    [[nodiscard]]
    static auto reading() -> AnchorReading;

    /// Called by ClockSource::enroll() when the best available source changes. This is the clock
    /// everything in the kernel reads, so it must never be left without a source.
    static auto notify(ClockSource *source) -> Status;

  private:
    static inline Clock CLOCK;
};

} // namespace ours::time

#endif // #ifndef OURS_TIME_CLOCK_HPP
