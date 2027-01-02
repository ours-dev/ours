/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TIME_CLOCK_HPP
#define OURS_TIME_CLOCK_HPP 1

#include <ours/chrono.hpp>
#include <ours/status.hpp>
#include <ours/sync/seqlock.hpp>
#include <ours/time/clock_type.hpp>
#include <ours/time/types.hpp>
#include <ours/time/vdso_time.hpp>

#include <gktl/canary.hpp>

namespace ours::time {
/// A clock is an affine map from a ClockSource's counter to nanoseconds, pinned at one point, the
/// anchor, so that switching sources does not make time jump. now() is a pure function of the
/// counter: it reads the anchor, reads the counter, scales the difference, and writes nothing. The
/// only writer is a source switch or realtime-offset update, and the delta can grow without bound
/// because ClockSource::ticks_to_time() scales through a 96-bit intermediate.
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

    /// Returns monotonic time plus the wall-clock offset sampled atomically from the same anchor.
    [[nodiscard]]
    auto now_with_offset() const -> Duration;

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

    /// Sets the wall-clock offset added to monotonic time under the same SeqLock.
    auto set_realtime_offset(Duration offset) -> void;

    [[nodiscard]]
    auto realtime_offset() const -> Duration;

    [[nodiscard]]
    auto source() const -> ClockSource *;

    [[nodiscard]]
    auto anchor() const -> AnchorSnapshot;

  private:
    /// The point the affine map is pinned at: reading |ticks| on |source| meant |time| had elapsed
    /// since the epoch, and |realtime_offset| converts monotonic time to wall-clock time. All four
    /// words are snapshotted as a unit under the seqlock.
    struct Anchor {
        ClockSource *source;
        Ticks ticks;
        Duration time;
        Duration realtime_offset;
    };

    static auto time_of(Anchor const &anchor) -> Duration;

    gktl::Canary m_canary;

    /// A source switch (or realtime offset update) is the only writer. Readers never block on it,
    /// since now() is called from interrupt handlers and from under the scheduler's locks.
    sync::SeqLock m_seqlock;
    Anchor m_anchor;
};

class SteadyClock {
    using Self = SteadyClock;

  public:
    using TimePoint = TimePoint<Self>;

    /// Returns the monotonic time elapsed since the first clock source was enrolled, in
    /// nanoseconds.
    ///
    /// Behavior: returns zero until a source is enrolled at `InitLevel::ReferenceTimer`;
    /// afterwards reads `CLOCK` locklessly from any CPU, including interrupt context and under
    /// scheduler locks. A reading that races a source switch may be slightly ahead of one taken
    /// immediately after.
    ///
    /// Pre:
    ///   - static constructors have run;
    ///   - not called from an NMI handler (an NMI landing inside a source switch on the same CPU
    ///     would spin indefinitely).
    static auto now() -> TimePoint;

    /// Returns the raw counter of the current source.
    ///
    /// Behavior: not for deadlines, since there is no duration-to-ticks conversion and counts are
    /// incomparable across a source switch.
    static auto ticks() -> Ticks;

    [[nodiscard]]
    static auto anchor() -> AnchorSnapshot;

    /// Switches the kernel's single hardware clock anchor to |source| and republishes
    /// `VdsoTimePage`.
    ///
    /// Returns:
    ///   - Status::Ok: the anchor was updated and published.
    static auto notify(ClockSource *source) -> Status;

  private:
    friend class SystemClock;
    static inline Clock CLOCK;
};

/// Wall-clock time derived from `SteadyClock`'s single hardware anchor plus a wall-clock offset
/// under the same `SeqLock`, so switching `ClockSource` never introduces skew between `SteadyClock`
/// and `SystemClock`.
class SystemClock {
    using Self = SystemClock;

  public:
    using TimePoint = TimePoint<Self>;

    static auto now() -> TimePoint;

    static auto ticks() -> Ticks;

    /// Nanoseconds added to the monotonic clock to get the wall/boot clock.
    [[nodiscard]]
    static auto boot_offset() -> i64;

    /// Updates the wall-clock offset under `SteadyClock`'s SeqLock and republishes `VdsoTimePage`.
    static auto set_realtime_offset(Duration offset) -> void;
};

} // namespace ours::time

#endif // #ifndef OURS_TIME_CLOCK_HPP
