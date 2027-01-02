/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/object/clock.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/vdso_time.hpp>
#include <ours/version.hpp>

namespace ours::object {
auto create_vdso_time_vmos() -> ustl::Result<VdsoTimeVmos, Status> {
    auto time_vmo = time::VdsoTime::time_page_vmo();
    if (time_vmo.is_err()) {
        return ustl::err(time_vmo.unwrap_err());
    }

    VdsoTimeVmos out;
    Rights unused_rights;
    if (auto const status =
            VmoDispatcher::create(std::move(time_vmo.unwrap()), out.time_page, unused_rights);
        status != Status::Ok) {
        return ustl::err(status);
    }

    auto mmio_vmo = time::VdsoTime::export_mmio_counter_vmo();
    if (mmio_vmo.is_err()) {
        return ustl::err(mmio_vmo.unwrap_err());
    }
    if (mmio_vmo.unwrap()) {
        if (auto const status = VmoDispatcher::create(std::move(mmio_vmo.unwrap()),
                                                      out.mmio_counter, unused_rights);
            status != Status::Ok) {
            return ustl::err(status);
        }
    }

    return ustl::ok(std::move(out));
}

auto monotonic_now() -> Instant {
    return time::SteadyClock::now().time_since_epoch().count();
}

auto ticks_per_second() -> u64 {
    return time::SteadyClock::anchor().ticks_per_second;
}

auto boot_offset() -> i64 {
    return time::SystemClock::boot_offset();
}

auto published_version() -> u64 {
    return 1;
}

auto kernel_version() -> KernelVersion {
    return nullptr;
}
} // namespace ours::object
