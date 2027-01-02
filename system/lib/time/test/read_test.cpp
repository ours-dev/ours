/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/vdso_time_page.hpp>

#include <utility>

#include <cstdio>

#include <mtl/scale.hpp>

namespace {
auto fail(char const *const what) -> int {
    // A host test has a console. The message is the mismatch.
    std::fprintf(stderr, "vdso time page: %s\n", what);
    return 1;
}
} // namespace

auto main() -> int {
    static_assert(offsetof(ours::VdsoTimePage, seq) == 16);
    static_assert(offsetof(ours::VdsoTimePage, cycle_base) == 24);
    static_assert(offsetof(ours::VdsoTimePage, mono_ns_base) == 32);
    static_assert(offsetof(ours::VdsoTimePage, mmio_counter_offset) == 64);
    static_assert(sizeof(ours::VdsoTimePage) == 72);

    ours::VdsoTimePage page{};
    page.magic = ours::VDSO_TIME_PAGE_MAGIC;
    page.version = ours::VDSO_TIME_PAGE_VERSION;
    page.mode = std::to_underlying(ours::ClockReadMode::X86Tsc);
    page.mono_ns_base = 1000;
    page.cycle_base = 50;
    page.ns_numerator = 10;
    page.ns_denominator = 1;
    if (ours::monotonic_from(page, 50) != 1000) {
        return fail("a sample at the anchor is the anchor");
    }
    if (ours::monotonic_from(page, 53) != 1030) {
        return fail("three ticks at 10 ns");
    }

    page.ns_numerator = 1;
    page.ns_denominator = 2;
    page.mono_ns_base = 0;
    page.cycle_base = 0;
    if (ours::monotonic_from(page, 1) != 1) {
        return fail("1/2 of a tick rounds up");
    }
    if (ours::monotonic_from(page, 2) != 1) {
        return fail("2/2 of a tick is one");
    }

    // A counter that has wrapped under a real ratio does not fit in an
    // Instant. The standalone scale must match mtl::scale; the sum saturates.
    page.ns_numerator = 50000000;
    page.ns_denominator = 715909;
    page.cycle_base = 10;
    page.mono_ns_base = 42;
    auto const wrapped = u64{4};
    auto const delta = wrapped - page.cycle_base;
    auto const scaled = mtl::scale<mtl::RoundOption::Up, ustl::NumericLimits<u64>::max(), u64, u32>(
        delta, page.ns_numerator, page.ns_denominator);
    auto const sum = static_cast<__int128>(page.mono_ns_base) + static_cast<__int128>(scaled);
    auto want = ustl::NumericLimits<ours::Instant>::max();
    if (sum <= ustl::NumericLimits<ours::Instant>::max()) {
        want = static_cast<ours::Instant>(sum);
    }
    if (ours::monotonic_from(page, wrapped) != want) {
        return fail("wrapped delta disagrees with the kernel scale");
    }

    page.ns_numerator = 0;
    page.ns_denominator = 1;
    if (ours::monotonic_from(page, wrapped) != page.mono_ns_base) {
        return fail("a zero numerator ignores a wrapped counter");
    }

    page.ns_denominator = 0;
    if (ours::monotonic_from(page, 99) != page.mono_ns_base) {
        return fail("a zero denominator does not scale");
    }
    return 0;
}
