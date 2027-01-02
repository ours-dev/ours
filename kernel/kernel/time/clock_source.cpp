#include <ours/lockdep.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/clock_source.hpp>
#include <ours/time/tick_device.hpp>

#include <atomic>

#include <ktl/rwonce.hpp>
#include <logz4/log.hpp>

namespace ours::time {
lockdep::Lock<sync::Mutex> ClockSource::REGISTERED_SOURCES_MUTEX{
    lockdep::lock_class<struct ClockSourceListLock>};
ClockSource::List ClockSource::REGISTERED_SOURCES;
std::atomic<ClockSource *> ClockSource::CURRENT_CLKSRC{nullptr};

ClockSource::ClockSource(char const *name, Vtable const *vtable, Flags flags,
                         UserCounter user_counter)
    : m_canary(this)
    , m_vtable(vtable)
    , m_name(name)
    , m_flags(flags)
    , m_ticks_to_ns()
    , m_rating(0)
    , m_freq_hz(0)
    , m_max_cycle(0)
    , m_last_cycle(0)
    , m_user_counter(user_counter) {}

auto ClockSource::enroll(Self *self, usize hz, Rating rating) -> Status {
    if (self == nullptr) {
        return Status::InvArgs;
    }
    self->m_canary.verify<Self>();

    if (self->m_vtable == nullptr || self->m_vtable->read == nullptr) {
        log::warn("ClockSource {} enrolled without a valid read vtable.",
                  self->m_name ? self->m_name : "<unnamed>");
        return Status::InvArgs;
    }

    if (hz == 0) {
        log::error("ClockSource {} enrolled with a zero frequency.", self->m_name);
        return Status::InvArgs;
    }

    // ns/tick = 1e9 / hz, reduced so both halves fit the u32 ratio: ordinary frequencies fit
    // (1e9/14318180 reduces to 50000000/715909), a frequency above 2^32 Hz would not.
    auto numerator = usize(duration_cast<Duration>(1_s).count());
    auto denominator = hz;
    mtl::reduce(numerator, denominator);
    if (numerator > ustl::NumericLimits<u32>::max() ||
        denominator > ustl::NumericLimits<u32>::max()) {
        log::error("ClockSource {}: {} Hz does not fit the tick-to-ns ratio.", self->m_name, hz);
        return Status::InvArgs;
    }

    // Hold REGISTERED_SOURCES_MUTEX across enrollment, selection, SteadyClock::notify(), and
    // CURRENT_CLKSRC publication so concurrent enrollments cannot race and publish stale anchors.
    Guard guard{REGISTERED_SOURCES_MUTEX};

    if (self->m_managed_hook.is_linked()) {
        log::error("ClockSource {} was already enrolled.", self->m_name);
        return Status::BadState;
    }
    self->m_rating = rating;
    self->m_freq_hz = hz;
    self->m_ticks_to_ns = mtl::Ratio<u32>(u32(numerator), u32(denominator));
    self->m_flags |= Flags::Enrolled;
    enqueue_source(self);

    auto *const best = select_best_source(SelectPolicy::Any);
    if (!best || CURRENT_CLKSRC.load(std::memory_order_relaxed) == best) {
        return Status::Ok;
    }

    // Single hardware anchor: SteadyClock owns the one Clock instance and SystemClock derives from
    // it under the same SeqLock, eliminating inter-clock skew on source switches.
    auto const status = SteadyClock::notify(best);
    if (Status::Ok != status) {
        return status;
    }

    CURRENT_CLKSRC.store(best, std::memory_order_release);
    log::info("switched to clock-source {} ({} Hz, rating {})", best->m_name, best->m_freq_hz,
              best->m_rating);
    return Status::Ok;
}

auto ClockSource::enqueue_source(Self *self) -> void {
    auto iter = REGISTERED_SOURCES.begin();
    for (auto end = REGISTERED_SOURCES.end(); iter != end; ++iter) {
        if (iter->m_rating < self->m_rating) {
            break;
        }
    }

    auto _ = REGISTERED_SOURCES.insert(iter, *self);
}

/// The list is kept in priority order by enqueue_source(), so the best source is the first one not
/// ruled out: a source marked Unstable (the watchdog's verdict, once there is one), or, while the
/// tick device runs in oneshot mode, a source without HpClock, since a coarse source cannot drive
/// high-resolution timers.
auto ClockSource::select_best_source(SelectPolicy const policy) -> Self * {
    auto const oneshot = TickDevice::Current::is_mode_oneshot();
    auto *const current = CURRENT_CLKSRC.load(std::memory_order_relaxed);

    for (auto &source: REGISTERED_SOURCES) {
        if (policy == SelectPolicy::SkipCurrent && &source == current) {
            continue;
        }
        if (!!(source.m_flags & Flags::Unstable)) {
            continue;
        }
        if (oneshot && !(source.m_flags & Flags::HpClock)) {
            continue;
        }
        return &source;
    }

    return nullptr;
}

auto ClockSource::Default::read() -> Ticks {
    return TICKS.load(std::memory_order_relaxed);
}

/// Only ClockSource::Default::CPUNUM calls this, from the periodic tick, so there is one writer and
/// no lock keeps the three fields consistent.
auto ClockSource::Default::advance_ticks(Ticks num_ticks) -> void {
    auto const before = TICKS.load(std::memory_order_relaxed);

    LAST_TICKS = before;
    TICKS.store(before + num_ticks, std::memory_order_relaxed);
    NEXT_PERIOD += num_ticks * NSEC_PER_TICK;
}

auto ClockSource::Default::advance_time(Duration delta) -> void {
    auto const num_ticks = delta / NSEC_PER_TICK;
    advance_ticks(num_ticks);
}

} // namespace ours::time