/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TIME_VDSO_TIME_HPP
#define OURS_TIME_VDSO_TIME_HPP 1

#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vm_object_physical.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso_time_page.hpp>

#include <ustl/rc.hpp>
#include <ustl/result.hpp>

namespace ours::time {
/// Consistent snapshot of `SteadyClock`'s single hardware anchor and wall-clock offset.
struct AnchorSnapshot {
    u64 cycle_base = 0;
    i64 mono_ns_base = 0;
    u32 ns_numerator = 0;
    u32 ns_denominator = 1;
    u64 ticks_per_second = 0;
    i64 mono_to_utc_offset_ns = 0;
    ClockReadMode mode = ClockReadMode::SyscallFallback;
    PhysAddr mmio_phys{};
    u64 mmio_offset = 0;
};

/// Owns the kernel's 1-page pinned `VdsoTimePage` RAM VMO and optional companion MMIO counter VMO,
/// updating `VdsoTimePage` directly through its kernel physmap pointer under a `SeqLock` protocol.
class VdsoTime {
  public:
    /// Allocates and initializes the 1-page `VdsoTimePage` VMO if not yet created.
    static auto init() -> void;

    /// Publishes |snapshot| into the shared `VdsoTimePage` directly via its physmap pointer.
    ///
    /// Behavior: no-op before `init()`; never allocates or sleeps.
    static auto publish(AnchorSnapshot const &snapshot) -> void;

    /// Returns the shared 1-page pinned `VdsoTimePage` VMO for export to `kernel/object`.
    ///
    /// Returns:
    ///   - ok: shared reference to the pinned 1-page `VmObjectPaged`.
    ///   - err: allocation or physical lookup failure status.
    [[nodiscard]]
    static auto time_page_vmo() -> ustl::Result<ustl::Arc<mm::VmObjectPaged>, Status>;

    /// Exports the optional read-only physical MMIO counter VMO when the active clock source uses
    /// `ClockReadMode::Mmio64`.
    ///
    /// Returns:
    ///   - ok: physical VMO over the active MMIO counter page, or an empty `Arc` when no MMIO
    ///     mapping is required.
    ///   - err: VMO creation failure status.
    [[nodiscard]]
    static auto export_mmio_counter_vmo() -> ustl::Result<ustl::Arc<mm::VmObjectPhysical>, Status>;

    /// Reads a consistent snapshot of the live `VdsoTimePage` using the reader sequence protocol.
    [[nodiscard]]
    static auto read_page_snapshot() -> VdsoTimePage;
};
} // namespace ours::time

#endif // #ifndef OURS_TIME_VDSO_TIME_HPP
