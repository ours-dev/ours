/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Host unit test for the protection-range tracker. Mirrors the kernel/mm
/// smoke-test convention: a plain main() that returns a non-zero exit code on
/// the first failing check. No kernel is booted; the tracker is pure
/// bookkeeping, so every behaviour of interest is observable from the host.
#include <ours/mm/protection_ranges.hpp>

#include <string_view>
#include <vector>

#include <cstdio>
#include <cstdlib>

#include <ustl/collections/memory_resource.hpp>

// Minimal host definitions of the panic hooks declared by <ours/panic.hpp>.
// DEBUG_ASSERT only reaches the string_view overload (the form the debug
// kernel builds use); the template covers non-debug ASSERT signatures. Both
// must exist to satisfy the link.
namespace ours {
template <typename String, typename FormatArgs>
[[noreturn]]
auto vpanic(String, FormatArgs const &) -> void {
    std::fprintf(stderr, "PANIC\n");
    std::abort();
}

[[noreturn]]
auto vpanic(std::string_view) -> void {
    std::fprintf(stderr, "PANIC\n");
    std::abort();
}
} // namespace ours

namespace {
using ours::Status;
using ours::VirtAddr;
using ours::mm::MmuFlags;
using ours::mm::ProtectionRanges;

constexpr auto WINDOW_BASE = VirtAddr{0x0040'0000};
constexpr auto PAGE = usize{0x1000};

constexpr auto RW = MmuFlags::Readable | MmuFlags::Writable;
constexpr auto R = MmuFlags::Readable;
constexpr auto RX = MmuFlags::Readable | MmuFlags::Executable;

struct Span {
    VirtAddr base;
    usize size;
    MmuFlags mmuf;
};

auto check(bool ok, char const *what) -> int {
    if (!ok) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        return 1;
    }
    return 0;
}

auto collect(ProtectionRanges const &ranges, VirtAddr base, usize size) -> std::vector<Span> {
    std::vector<Span> spans;
    auto enumerator = ranges.make_enumerator(base, size);
    while (auto [span_base, span_size, mmuf] = enumerator.next()) {
        spans.push_back(Span{span_base, span_size, mmuf});
    }
    return spans;
}

/// Compare what the enumerator produced against the expected tiling; both
/// vectors are in address order.
auto check_spans(std::vector<Span> const &got, std::vector<Span> const &want, char const *what)
    -> int {
    if (got.size() != want.size()) {
        std::fprintf(stderr, "FAILED: %s (got %zu spans, want %zu)\n", what, got.size(),
                     want.size());
        return 1;
    }
    for (usize i = 0; i < got.size(); ++i) {
        if (got[i].base != want[i].base || got[i].size != want[i].size ||
            got[i].mmuf != want[i].mmuf) {
            std::fprintf(stderr, "FAILED: %s (span %zu mismatch)\n", what, i);
            return 1;
        }
    }
    return 0;
}

auto test_init_and_full_window() -> int {
    ProtectionRanges ranges;
    ranges.validate();

    if (check(ranges.init(WINDOW_BASE, 16 * PAGE, RW) == Status::Ok, "init succeeds")) {
        return 1;
    }
    ranges.validate();

    if (check(ranges.init(WINDOW_BASE, 0, RW) == Status::InvArgs,
              "init rejects a zero-sized window")) {
        return 1;
    }

    return check_spans(collect(ranges, WINDOW_BASE, 16 * PAGE), {{WINDOW_BASE, 16 * PAGE, RW}},
                       "init lays one region over the window");
}

auto test_middle_update_splits_in_three() -> int {
    ProtectionRanges ranges;
    auto _ = ranges.init(WINDOW_BASE, 16 * PAGE, RW);

    auto const mid_base = WINDOW_BASE + 4 * PAGE;
    if (check(ranges.update(mid_base, 4 * PAGE, RX) == Status::Ok, "middle update succeeds")) {
        return 1;
    }
    ranges.validate();

    int const failed = check_spans(collect(ranges, WINDOW_BASE, 16 * PAGE),
                                   {{WINDOW_BASE, 4 * PAGE, RW},
                                    {mid_base, 4 * PAGE, RX},
                                    {mid_base + 4 * PAGE, 8 * PAGE, RW}},
                                   "middle update tiles the window in three");
    if (failed) {
        return failed;
    }

    // An enumerator clipped into the middle of the RX region sees only the
    // intersection.
    return check_spans(collect(ranges, mid_base + PAGE, 2 * PAGE),
                       {{mid_base + PAGE, 2 * PAGE, RX}},
                       "enumerator clips to the requested range");
}

auto test_restore_coalesces_back() -> int {
    ProtectionRanges ranges;
    auto _ = ranges.init(WINDOW_BASE, 16 * PAGE, RW);
    auto const mid_base = WINDOW_BASE + 4 * PAGE;
    auto _ = ranges.update(mid_base, 4 * PAGE, RX);

    if (check(ranges.update(mid_base, 4 * PAGE, RW) == Status::Ok, "restore succeeds")) {
        return 1;
    }
    ranges.validate();

    // Restoring the previous flags must merge the three regions back into one,
    // otherwise repeated protect/unprotect cycles would grow the list forever.
    return check_spans(collect(ranges, WINDOW_BASE, 16 * PAGE), {{WINDOW_BASE, 16 * PAGE, RW}},
                       "restoring flags coalesces back into one region");
}

auto test_regime_widening_keeps_boundaries_tight() -> int {
    ProtectionRanges ranges;
    auto _ = ranges.init(WINDOW_BASE, 16 * PAGE, RW);
    auto const mid_base = WINDOW_BASE + 4 * PAGE;
    auto _ = ranges.update(mid_base, 4 * PAGE, RX);
    auto _ = ranges.update(WINDOW_BASE + 2 * PAGE, 8 * PAGE, RX);

    ranges.validate();
    return check_spans(collect(ranges, WINDOW_BASE, 16 * PAGE),
                       {{WINDOW_BASE, 2 * PAGE, RW},
                        {WINDOW_BASE + 2 * PAGE, 8 * PAGE, RX},
                        {WINDOW_BASE + 10 * PAGE, 6 * PAGE, RW}},
                       "an update that widens an existing regime keeps boundaries tight");
}

auto test_range_inside_one_region_splits_both_ends() -> int {
    ProtectionRanges ranges;
    auto _ = ranges.init(WINDOW_BASE, 16 * PAGE, RW);

    // Both endpoints land inside the single RW region, so the update must
    // detach a tail on each side and leave both carrying the old flags.
    auto const inner_base = WINDOW_BASE + 6 * PAGE;
    if (check(ranges.update(inner_base, 2 * PAGE, R) == Status::Ok, "inner update succeeds")) {
        return 1;
    }
    ranges.validate();

    return check_spans(collect(ranges, WINDOW_BASE, 16 * PAGE),
                       {{WINDOW_BASE, 6 * PAGE, RW},
                        {inner_base, 2 * PAGE, R},
                        {inner_base + 2 * PAGE, 8 * PAGE, RW}},
                       "an update inside one region splits off both tails");
}

auto test_zero_permission_round_trip() -> int {
    ProtectionRanges ranges;
    auto _ = ranges.init(WINDOW_BASE, 16 * PAGE, RW);
    auto const mid_base = WINDOW_BASE + 4 * PAGE;

    // A region that allows nothing is a region like any other.
    if (check(ranges.update(mid_base, 4 * PAGE, MmuFlags{}) == Status::Ok,
              "zero-permission update succeeds")) {
        return 1;
    }
    ranges.validate();

    auto spans = collect(ranges, WINDOW_BASE, 16 * PAGE);
    int const failed = check_spans(spans,
                                   {{WINDOW_BASE, 4 * PAGE, RW},
                                    {mid_base, 4 * PAGE, MmuFlags{}},
                                    {mid_base + 4 * PAGE, 8 * PAGE, RW}},
                                   "the range becomes a zero-permission region");
    if (failed) {
        return failed;
    }

    if (check(!!(spans[1].mmuf == MmuFlags{}), "zero-permission region has no perms")) {
        return 1;
    }

    // And giving it its permissions back coalesces the window back together.
    auto _ = ranges.update(mid_base, 4 * PAGE, RW);
    ranges.validate();
    return check_spans(collect(ranges, WINDOW_BASE, 16 * PAGE), {{WINDOW_BASE, 16 * PAGE, RW}},
                       "re-mapping coalesces the window back into one region");
}

auto test_edge_aligned_updates() -> int {
    ProtectionRanges ranges;
    auto _ = ranges.init(WINDOW_BASE, 16 * PAGE, RW);

    // Updates whose bounds coincide with existing region edges must not split
    // anything: carve an RX regime, then overwrite its lower quarter with the
    // original flags, leaving exactly two regions.
    auto _ = ranges.update(WINDOW_BASE + 8 * PAGE, 8 * PAGE, RX);
    auto _ = ranges.update(WINDOW_BASE + 8 * PAGE, 4 * PAGE, RW);
    ranges.validate();

    return check_spans(collect(ranges, WINDOW_BASE, 16 * PAGE),
                       {{WINDOW_BASE, 12 * PAGE, RW}, {WINDOW_BASE + 12 * PAGE, 4 * PAGE, RX}},
                       "edge-aligned updates keep the tiling minimal");
}

auto test_invalid_updates_are_rejected() -> int {
    ProtectionRanges ranges;
    auto _ = ranges.init(WINDOW_BASE, 16 * PAGE, RW);

    if (check(ranges.update(WINDOW_BASE, 0, RX) == Status::InvArgs, "zero-sized update rejected")) {
        return 1;
    }
    if (check(ranges.update(WINDOW_BASE - PAGE, PAGE, RX) == Status::InvArgs,
              "update below the window rejected")) {
        return 1;
    }
    if (check(ranges.update(WINDOW_BASE + 15 * PAGE, 2 * PAGE, RX) == Status::InvArgs,
              "update past the window rejected")) {
        return 1;
    }

    ranges.validate();
    return check_spans(collect(ranges, WINDOW_BASE, 16 * PAGE), {{WINDOW_BASE, 16 * PAGE, RW}},
                       "rejected updates leave the tiling untouched");
}

auto test_repeated_cycles_stay_flat() -> int {
    ProtectionRanges ranges;
    auto _ = ranges.init(WINDOW_BASE, 16 * PAGE, RW);

    // Flip one page's regime back and forth many times; coalescing must keep
    // the representation at three regions, not grow with the history.
    auto const page = WINDOW_BASE + 8 * PAGE;
    for (usize i = 0; i < 100; ++i) {
        auto const status = ranges.update(page, PAGE, (i % 2) ? RX : RW);
        if (Status::Ok != status) {
            std::fprintf(stderr, "FAILED: cycle %zu update\n", i);
            return 1;
        }
        ranges.validate();
    }

    return check_spans(collect(ranges, WINDOW_BASE, 16 * PAGE),
                       {{WINDOW_BASE, 8 * PAGE, RW}, {page, PAGE, RX}, {page + PAGE, 7 * PAGE, RW}},
                       "repeated flip-flop cycles keep the tiling flat");
}

class FailingResource final: public ustl::collections::MemoryResource {
  public:
    explicit FailingResource(MemoryResource &upstream) : m_upstream(upstream) {}

    auto reject_allocations(bool const reject) -> void {
        m_reject = reject;
    }

    [[nodiscard]]
    auto alloc_calls() const -> usize {
        return m_alloc_calls;
    }

    [[nodiscard]]
    auto live_bytes() const -> usize {
        return m_live_bytes;
    }

  private:
    auto do_try_allocate(usize const size, usize const alignment) noexcept
        -> ustl::Result<void *, ustl::collections::Error> override {
        if (m_reject) {
            return ustl::err(ustl::collections::Error::OutOfMemory);
        }
        auto res = m_upstream.try_allocate(size, alignment);
        if (res.is_ok()) {
            m_alloc_calls += 1;
            m_live_bytes += size;
        }
        return res;
    }

    auto do_deallocate(void *const pointer, usize const size, usize const alignment) noexcept
        -> void override {
        m_live_bytes -= size;
        m_upstream.deallocate(pointer, size, alignment);
    }

    MemoryResource &m_upstream;
    bool m_reject = false;
    usize m_alloc_calls = 0;
    usize m_live_bytes = 0;
};

auto test_single_regime_zero_alloc_and_collapse() -> int {
    auto *const previous = ustl::collections::get_default_resource();
    FailingResource resource(*previous);
    ProtectionRanges ranges(resource);

    // init(), flags_at(), make_enumerator(), full-window update(), and no-op
    // sub-range update() must perform zero heap allocations.
    resource.reject_allocations(true);
    if (check(ranges.init(WINDOW_BASE, 16 * PAGE, RW) == Status::Ok,
              "single-regime init succeeds with zero allocations")) {
        return 1;
    }
    if (check(ranges.flags_at(WINDOW_BASE + 3 * PAGE) == RW,
              "flags_at returns inline single-regime flags")) {
        return 1;
    }
    if (check(ranges.update(WINDOW_BASE, 16 * PAGE, RX) == Status::Ok,
              "full-window update succeeds with zero allocations")) {
        return 1;
    }
    if (check(ranges.update(WINDOW_BASE + 4 * PAGE, 4 * PAGE, RX) == Status::Ok,
              "no-op sub-range update succeeds with zero allocations")) {
        return 1;
    }
    if (check(resource.alloc_calls() == 0 && resource.live_bytes() == 0,
              "single-regime lifecycle allocates zero bytes")) {
        return 1;
    }

    // Splitting allocates, then restoring uniform flags collapses back to 0 live bytes.
    resource.reject_allocations(false);
    if (check(ranges.update(WINDOW_BASE + 4 * PAGE, 4 * PAGE, RW) == Status::Ok,
              "partial split succeeds when allocation is enabled")) {
        return 1;
    }
    if (check(resource.live_bytes() > 0 && ranges.flags_at(WINDOW_BASE + 5 * PAGE) == RW &&
                  ranges.flags_at(WINDOW_BASE) == RX,
              "multi-region flags_at reflects split")) {
        return 1;
    }
    if (check(ranges.update(WINDOW_BASE + 4 * PAGE, 4 * PAGE, RX) == Status::Ok,
              "restore to uniform flags succeeds")) {
        return 1;
    }
    ranges.validate();
    if (check(resource.live_bytes() == 0 && ranges.flags_at(WINDOW_BASE + 5 * PAGE) == RX,
              "restoring uniform flags releases B-tree back to zero live bytes")) {
        return 1;
    }

    // Aborted PendingUpdate from single-regime mode must also collapse back to zero live bytes.
    {
        auto pending = ranges.prepare_update(WINDOW_BASE + 2 * PAGE, 4 * PAGE, R);
        if (check(pending.is_ok(), "prepare_update succeeds")) {
            return 1;
        }
        // Uncommitted: permissions remain RX and ~PendingUpdate rolls back cleanly.
        if (check(ranges.flags_at(WINDOW_BASE + 3 * PAGE) == RX,
                  "uncommitted PendingUpdate leaves permissions unchanged")) {
            return 1;
        }
    }
    ranges.validate();
    if (check(resource.live_bytes() == 0 && ranges.flags_at(WINDOW_BASE + 3 * PAGE) == RX,
              "aborted PendingUpdate collapses back to zero live bytes")) {
        return 1;
    }

    return 0;
}

auto test_failed_split_preserves_permissions() -> int {
    auto *const previous = ustl::collections::get_default_resource();
    FailingResource resource(*previous);
    ProtectionRanges ranges(resource);

    constexpr usize PAGES = 64;
    resource.reject_allocations(true);
    if (ranges.init(WINDOW_BASE, PAGES * PAGE, RW) != Status::Ok) {
        std::fprintf(stderr, "FAILED: inline init must succeed even under OOM\n");
        return 1;
    }
    if (ranges.update(WINDOW_BASE + PAGE, PAGE, R) != Status::OutOfMem) {
        std::fprintf(stderr, "FAILED: first partial split must fail cleanly under OOM\n");
        return 1;
    }
    if (resource.live_bytes() != 0) {
        std::fprintf(stderr, "FAILED: failed initial split leaked %zu bytes\n",
                     resource.live_bytes());
        return 1;
    }
    resource.reject_allocations(false);

    usize failures = 0;
    for (usize page = 1; page + 1 < PAGES; page += 2) {
        auto const address = WINDOW_BASE + page * PAGE;
        resource.reject_allocations(true);
        auto const status = ranges.update(address, PAGE, R);
        resource.reject_allocations(false);
        if (status == Status::Ok) {
            continue;
        }
        if (status != Status::OutOfMem) {
            std::fprintf(stderr, "FAILED: unexpected split failure\n");
            return 1;
        }
        ++failures;
        for (usize index = 0; index < PAGES; ++index) {
            auto const at = WINDOW_BASE + index * PAGE;
            auto const expected = index < page && index % 2 != 0 ? R : RW;
            if (check_spans(collect(ranges, at, PAGE), {{at, PAGE, expected}},
                            "failed split preserves page permissions")) {
                return 1;
            }
        }
        if (ranges.update(address, PAGE, R) != Status::Ok) {
            std::fprintf(stderr, "FAILED: retrying a failed split\n");
            return 1;
        }
    }
    if (failures == 0) {
        std::fprintf(stderr, "FAILED: the test never reached a split requiring allocation\n");
        return 1;
    }
    return 0;
}

} // namespace

/// A window of R, RW, R in which the cut can fall in each region or between two.
auto make_three_regions(ProtectionRanges &ranges) -> void {
    auto _ = ranges.init(WINDOW_BASE, 12 * PAGE, R);
    auto _ = ranges.update(WINDOW_BASE + 4 * PAGE, 4 * PAGE, RW);
}

auto test_narrow_cuts_either_end() -> int {
    int failed = 0;
    {
        ProtectionRanges ranges;
        make_three_regions(ranges);
        ranges.narrow(WINDOW_BASE + 2 * PAGE, 8 * PAGE);
        ranges.validate();
        failed += check_spans(collect(ranges, WINDOW_BASE + 2 * PAGE, 8 * PAGE),
                              {{WINDOW_BASE + 2 * PAGE, 2 * PAGE, R},
                               {WINDOW_BASE + 4 * PAGE, 4 * PAGE, RW},
                               {WINDOW_BASE + 8 * PAGE, 2 * PAGE, R}},
                              "a cut inside the outer regions shortens them");
        // The window is the smaller one from here on.
        failed += check(ranges.update(WINDOW_BASE, PAGE, RX) == Status::InvArgs,
                        "an update ahead of the narrowed window is refused");
    }
    {
        ProtectionRanges ranges;
        make_three_regions(ranges);
        ranges.narrow(WINDOW_BASE + 4 * PAGE, 8 * PAGE);
        ranges.validate();
        failed += check_spans(
            collect(ranges, WINDOW_BASE + 4 * PAGE, 8 * PAGE),
            {{WINDOW_BASE + 4 * PAGE, 4 * PAGE, RW}, {WINDOW_BASE + 8 * PAGE, 4 * PAGE, R}},
            "a cut at a boundary drops the region before it");
    }
    {
        ProtectionRanges ranges;
        make_three_regions(ranges);
        ranges.narrow(WINDOW_BASE + 5 * PAGE, 2 * PAGE);
        ranges.validate();
        failed += check_spans(collect(ranges, WINDOW_BASE + 5 * PAGE, 2 * PAGE),
                              {{WINDOW_BASE + 5 * PAGE, 2 * PAGE, RW}},
                              "a window inside one region has that region's flags");
    }
    return failed;
}

auto test_copy_window_is_independent() -> int {
    ProtectionRanges ranges;
    make_three_regions(ranges);
    auto copied = ranges.copy_window(WINDOW_BASE + 6 * PAGE, 6 * PAGE);
    if (check(copied.is_ok(), "a part of the window is copied")) {
        return 1;
    }
    auto &copy = copied.unwrap();
    copy.validate();
    int failed =
        check_spans(collect(copy, WINDOW_BASE + 6 * PAGE, 6 * PAGE),
                    {{WINDOW_BASE + 6 * PAGE, 2 * PAGE, RW}, {WINDOW_BASE + 8 * PAGE, 4 * PAGE, R}},
                    "the copy has the flags of its part");
    auto _ = copy.update(WINDOW_BASE + 6 * PAGE, 6 * PAGE, RX);
    failed += check(ranges.flags_at(WINDOW_BASE + 6 * PAGE) == RW, "the original keeps its own");
    return failed;
}

/// A copy of more than one regime allocates, and a failure leaves the original
/// whole; a cut never allocates.
auto test_copy_window_out_of_memory() -> int {
    auto *const previous = ustl::collections::get_default_resource();
    FailingResource resource(*previous);
    ProtectionRanges ranges(resource);
    make_three_regions(ranges);

    resource.reject_allocations(true);
    int failed = 0;
    auto const copied = ranges.copy_window(WINDOW_BASE + 6 * PAGE, 6 * PAGE);
    failed += check(copied.is_err() && copied.unwrap_err() == Status::OutOfMem,
                    "a copy of two regimes without memory is OutOfMem");
    failed += check(ranges.copy_window(WINDOW_BASE, 4 * PAGE).is_ok(),
                    "a copy of one regime needs no memory");
    ranges.validate();
    ranges.narrow(WINDOW_BASE + 2 * PAGE, 8 * PAGE);
    ranges.validate();
    failed += check(ranges.flags_at(WINDOW_BASE + 5 * PAGE) == RW, "a cut needs none either");
    return failed;
}

auto main() -> int {
    int failed = 0;
    failed += test_init_and_full_window();
    failed += test_middle_update_splits_in_three();
    failed += test_restore_coalesces_back();
    failed += test_regime_widening_keeps_boundaries_tight();
    failed += test_range_inside_one_region_splits_both_ends();
    failed += test_zero_permission_round_trip();
    failed += test_edge_aligned_updates();
    failed += test_invalid_updates_are_rejected();
    failed += test_repeated_cycles_stay_flat();
    failed += test_single_regime_zero_alloc_and_collapse();
    failed += test_failed_split_preserves_permissions();
    failed += test_narrow_cuts_either_end();
    failed += test_copy_window_is_independent();
    failed += test_copy_window_out_of_memory();

    if (failed) {
        std::fprintf(stderr, "%d test(s) failed\n", failed);
        return 1;
    }
    std::printf("protection-ranges-smoke: all tests passed\n");
    return 0;
}
