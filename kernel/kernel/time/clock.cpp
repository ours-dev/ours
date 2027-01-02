#include <ours/time/clock.hpp>
#include <ours/time/clock_source.hpp>
#include <ours/time/vdso_time.hpp>

namespace ours::time {
/// A Clock is born without a source: `SteadyClock::CLOCK` is `static inline`, so this runs inside
/// `ccrt::init_global_static_objects()`, many init levels ahead of the first source. now() and
/// ticks() answer zero until change_source() pins the first anchor.
Clock::Clock()
    : m_canary(this), m_seqlock(), m_anchor{nullptr, 0, Duration::zero(), Duration::zero()} {}

/// The affine map itself. Reading the counter outside the seqlock is fine: the snapshot is
/// internally consistent, sources are never destroyed, and a counter read that lands after a
/// concurrent switch only makes the delta under the old source a little larger, still the right
/// answer for the snapshot taken. The unsigned subtraction keeps a wrapped 64-bit counter reading
/// correctly (a narrower counter would need a mask and periodic re-anchoring, which is why enroll()
/// takes only 64-bit sources).
auto Clock::time_of(Anchor const &anchor) -> Duration {
    if (!anchor.source) {
        return Duration::zero();
    }

    auto const delta_ticks = anchor.source->read() - anchor.ticks;
    return anchor.time + anchor.source->ticks_to_time(delta_ticks);
}

auto Clock::now() const -> TimePoint {
    m_canary.verify<Self>();

    auto const anchor = m_seqlock.read([this] { return m_anchor; });
    return TimePoint(time_of(anchor));
}

auto Clock::now_with_offset() const -> Duration {
    m_canary.verify<Self>();

    auto const anchor = m_seqlock.read([this] { return m_anchor; });
    return anchor.realtime_offset + time_of(anchor);
}

auto Clock::ticks() const -> Ticks {
    m_canary.verify<Self>();

    auto const source = m_seqlock.read([this] { return m_anchor.source; });
    if (!source) {
        return Ticks(0);
    }
    return source->read();
}

auto Clock::source() const -> ClockSource * {
    return m_seqlock.read([this] { return m_anchor.source; });
}

auto Clock::set_realtime_offset(Duration const offset) -> void {
    m_canary.verify<Self>();

    m_seqlock.write([&] { m_anchor.realtime_offset = offset; });
}

auto Clock::realtime_offset() const -> Duration {
    m_canary.verify<Self>();

    return m_seqlock.read([this] { return m_anchor.realtime_offset; });
}

auto Clock::anchor() const -> AnchorSnapshot {
    return m_seqlock.read([this] {
        AnchorSnapshot snapshot;
        snapshot.mono_ns_base = m_anchor.time.count();
        snapshot.cycle_base = m_anchor.ticks;
        snapshot.mono_to_utc_offset_ns = m_anchor.realtime_offset.count();
        if (m_anchor.source != nullptr) {
            snapshot.ns_numerator = m_anchor.source->ns_numerator();
            snapshot.ns_denominator = m_anchor.source->ns_denominator();
            snapshot.ticks_per_second = m_anchor.source->freq_hz();
            auto const &user = m_anchor.source->user_counter();
            snapshot.mode = user.mode;
            snapshot.mmio_phys = user.mmio_phys;
            snapshot.mmio_offset = user.mmio_offset;
        }
        return snapshot;
    });
}

auto Clock::change_source(ClockSource *source) -> Status {
    m_canary.verify<Self>();

    if (source == this->source()) {
        return Status::Ok;
    }
    return override_source(source);
}

auto Clock::override_source(ClockSource *source) -> Status {
    DEBUG_ASSERT(source);
    m_canary.verify<Self>();

    // Both reads happen inside the write so no second switch can slip in between "what time is it
    // under the old source" and "pin that time to the new source's counter"; readers that arrive
    // meanwhile spin on the odd sequence for the few instructions this takes.
    m_seqlock.write([&] {
        auto const time_now = time_of(m_anchor);
        m_anchor = Anchor{source, source->read(), time_now, m_anchor.realtime_offset};
    });
    return Status::Ok;
}

auto SteadyClock::ticks() -> Ticks {
    return CLOCK.ticks();
}

auto SteadyClock::anchor() -> AnchorSnapshot {
    return CLOCK.anchor();
}

auto SteadyClock::now() -> TimePoint {
    auto const base_now = CLOCK.now();
    return TimePoint(base_now.time_since_epoch());
}

auto SteadyClock::notify(ClockSource *source) -> Status {
    auto const status = CLOCK.change_source(source);
    if (status == Status::Ok) {
        VdsoTime::publish(CLOCK.anchor());
    }
    return status;
}

/// The wall clock: derived directly from `SteadyClock::CLOCK`'s single hardware anchor plus the
/// wall-clock offset stored under the same `SeqLock`, so switching clock sources never introduces
/// skew between `SteadyClock` and `SystemClock`.
auto SystemClock::now() -> TimePoint {
    return TimePoint(SteadyClock::CLOCK.now_with_offset());
}

auto SystemClock::ticks() -> Ticks {
    return SteadyClock::ticks();
}

auto SystemClock::boot_offset() -> i64 {
    return SteadyClock::CLOCK.realtime_offset().count();
}

auto SystemClock::set_realtime_offset(Duration const offset) -> void {
    SteadyClock::CLOCK.set_realtime_offset(offset);
    VdsoTime::publish(SteadyClock::CLOCK.anchor());
}

} // namespace ours::time
