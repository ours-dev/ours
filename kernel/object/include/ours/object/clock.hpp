/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_CLOCK_HPP
#define OURS_OBJECT_CLOCK_HPP 1

#include <ours/object/handle.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/version.hpp>

#include <ustl/result.hpp>

namespace ours::object {
/// Read-only VMOs backing Ring-3 vDSO time reads, exported from `kernel/kernel/time` through
/// `kernel/object` so `kernel/lib/userabi` never touches `time::` or `arch::` directly.
struct VdsoTimeVmos {
    /// Always present: the 1-page pinned RAM VMO holding `ours::VdsoTimePage`.
    KernelHandle<VmoDispatcher> time_page;
    /// Optional: the 1-page read-only physical MMIO counter VMO, present only when the active
    /// clock source uses `ClockReadMode::Mmio64`.
    KernelHandle<VmoDispatcher> mmio_counter;
};

/// Creates read-only `VmoDispatcher` handles over `kernel/kernel/time`'s `VdsoTimePage` VMO and
/// optional companion MMIO counter VMO.
///
/// Returns:
///   - ok: `VdsoTimeVmos` with `time_page` always populated and `mmio_counter` populated when
///     `ClockReadMode::Mmio64` is active.
///   - err: VMO or dispatcher creation failure status.
[[nodiscard]]
auto create_vdso_time_vmos() -> ustl::Result<VdsoTimeVmos, Status>;

/// Nanoseconds since boot on the monotonic clock: the reading `time::SteadyClock` gives the rest of
/// the kernel. The system-call layer asks here and does not name a clock.
[[nodiscard]]
auto monotonic_now() -> Instant;

[[nodiscard]]
auto ticks_per_second() -> u64;

[[nodiscard]]
auto boot_offset() -> i64;

[[nodiscard]]
auto published_version() -> u64;

/// The kernel version string. Null from the trap: the bytes a program reads
/// are in the vDSO, and this only exists so the trap stub links.
[[nodiscard]]
auto kernel_version() -> KernelVersion;
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_CLOCK_HPP
