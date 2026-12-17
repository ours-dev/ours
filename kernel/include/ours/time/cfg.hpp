/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TIME_CFG_HPP
#define OURS_TIME_CFG_HPP 1

#include <ours/chrono.hpp>
#include <ours/types.hpp>

/// The build may pin the tick rate; 100 Hz otherwise. A macro because it is a build knob settable
/// from the command line.
#ifndef OURS_CONFIG_HZ
#define OURS_CONFIG_HZ 100
#endif // #ifndef OURS_CONFIG_HZ

namespace ours::time {
/// Ticks per second: the rate the periodic tick runs at. Typed as Duration::rep, not usize, so
/// dividing a duration by it stays a duration of the same representation (`Nanoseconds / u64` would
/// deduce uint64_t).
constexpr auto HZ = static_cast<Duration::rep>(OURS_CONFIG_HZ);

/// How long one tick lasts.
constexpr auto NSEC_PER_TICK = duration_cast<Nanoseconds>(Seconds(1)) / HZ;

static_assert(NSEC_PER_TICK > Duration::zero(), "HZ is too high for a nanosecond tick");

} // namespace ours::time

#endif // #ifndef OURS_TIME_CFG_HPP
