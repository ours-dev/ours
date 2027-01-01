/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Model-based property test for ours::mm::ProtectionRanges: compares randomized
// sequences of direct updates, two-phase prepare/commit updates, and aborted
// prepare_update() transactions against a per-page array oracle, asserting full
// tiling invariants and maximal coalescing after every step.
#include <ours/mm/protection_ranges.hpp>

#include <array>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <cstdio>
#include <cstdlib>

#include <gtest/gtest.h>
#include <pbt/pbt.hpp>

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
constexpr auto NUM_PAGES = usize{32};
constexpr auto WINDOW_SIZE = NUM_PAGES * PAGE;

constexpr auto REGIMES = std::array<MmuFlags, 5>{
    MmuFlags{},
    MmuFlags::Readable,
    MmuFlags::Readable | MmuFlags::Writable,
    MmuFlags::Readable | MmuFlags::Executable,
    MmuFlags::Readable | MmuFlags::Writable | MmuFlags::Executable,
};

struct Op final {
    enum class Kind : u8 {
        Update,
        PrepareCommit,
        PrepareAbort,
        EnumerateSubrange,
    };

    Kind kind;
    usize first_page;
    usize page_count;
    usize regime_index;
};

auto format_op(Op const &op) -> std::string {
    std::ostringstream out;
    if (op.kind == Op::Kind::Update) {
        out << "Update";
    } else if (op.kind == Op::Kind::PrepareCommit) {
        out << "PrepareCommit";
    } else if (op.kind == Op::Kind::PrepareAbort) {
        out << "PrepareAbort";
    } else {
        out << "EnumerateSubrange";
    }
    out << "(pages=[" << op.first_page << ", " << (op.first_page + op.page_count)
        << "), regime=" << op.regime_index << ")";
    return out.str();
}

auto check_against_oracle(ProtectionRanges const &ranges, std::vector<MmuFlags> const &oracle,
                          usize const step) -> pbt::Outcome {
    ranges.validate();

    for (auto page = usize{0}; page < NUM_PAGES; ++page) {
        auto const addr = WINDOW_BASE + page * PAGE;
        if (ranges.flags_at(addr) != oracle[page]) {
            return pbt::Outcome::fail("flags_at mismatch at page " + std::to_string(page) +
                                      " after step " + std::to_string(step));
        }
    }

    // Full enumeration must tile the window completely with no gaps, no
    // overlaps, exact oracle match, and maximal coalescing (no two adjacent
    // spans sharing identical flags).
    auto cursor = WINDOW_BASE;
    auto has_prev = false;
    auto prev_flags = MmuFlags{};
    auto enumerator = ranges.make_enumerator(WINDOW_BASE, WINDOW_SIZE);
    while (auto [span_base, span_size, mmuf] = enumerator.next()) {
        if (span_base != cursor || span_size == 0 || span_size % PAGE != 0) {
            return pbt::Outcome::fail("non-contiguous or unaligned span at step " +
                                      std::to_string(step));
        }
        if (has_prev && prev_flags == mmuf) {
            return pbt::Outcome::fail("adjacent spans failed to coalesce at step " +
                                      std::to_string(step));
        }
        auto const start_page = (span_base - WINDOW_BASE) / PAGE;
        auto const count = span_size / PAGE;
        for (auto p = usize{0}; p < count; ++p) {
            if (oracle[start_page + p] != mmuf) {
                return pbt::Outcome::fail("enumerated flags mismatch at page " +
                                          std::to_string(start_page + p));
            }
        }
        cursor = span_base + span_size;
        prev_flags = mmuf;
        has_prev = true;
    }
    if (cursor != WINDOW_BASE + WINDOW_SIZE) {
        return pbt::Outcome::fail("enumerator did not cover full window at step " +
                                  std::to_string(step));
    }
    return pbt::Outcome::pass();
}

/// Whether |part|, which tracks [|first|, |first| + |count|) alone, agrees with the
/// oracle there.
auto part_matches_oracle(ProtectionRanges const &part, std::vector<MmuFlags> const &oracle,
                         usize const first, usize const count) -> bool {
    part.validate();
    for (auto page = first; page < first + count; ++page) {
        if (part.flags_at(WINDOW_BASE + page * PAGE) != oracle[page]) {
            return false;
        }
    }
    return true;
}

TEST(ProtectionRangesPbt, RandomizedUpdatesMatchPerPageOracle) {
    auto const config = pbt::Config::from_env(/*default_iterations=*/200);

    auto const report = pbt::check_state_machine<Op>(
        "ProtectionRangesVsPageArray", config,
        [](pbt::Rng &rng) {
            auto const steps = static_cast<usize>(rng.range(10, 60));
            std::vector<Op> ops;
            ops.reserve(steps);
            for (auto i = usize{0}; i < steps; ++i) {
                auto const roll = rng.range(0, 99);
                auto kind = Op::Kind::Update;
                if (roll < 40) {
                    kind = Op::Kind::Update;
                } else if (roll < 68) {
                    kind = Op::Kind::PrepareCommit;
                } else if (roll < 86) {
                    kind = Op::Kind::PrepareAbort;
                } else {
                    kind = Op::Kind::EnumerateSubrange;
                }
                auto const first = static_cast<usize>(rng.range(0, NUM_PAGES - 1));
                auto const max_len = NUM_PAGES - first;
                auto const len = static_cast<usize>(rng.range(1, max_len));
                ops.push_back(Op{
                    .kind = kind,
                    .first_page = first,
                    .page_count = len,
                    .regime_index = static_cast<usize>(rng.range(0, REGIMES.size() - 1)),
                });
            }
            return ops;
        },
        [](std::span<Op const> const ops) -> pbt::Outcome {
            ProtectionRanges ranges;
            auto const init_flags = REGIMES[2];
            if (ranges.init(WINDOW_BASE, WINDOW_SIZE, init_flags) != Status::Ok) {
                return pbt::Outcome::fail("init failed");
            }
            std::vector<MmuFlags> oracle(NUM_PAGES, init_flags);

            for (auto step = usize{0}; step < ops.size(); ++step) {
                auto const &op = ops[step];
                auto const base = WINDOW_BASE + op.first_page * PAGE;
                auto const size = op.page_count * PAGE;
                auto const flags = REGIMES[op.regime_index];

                if (op.kind == Op::Kind::Update) {
                    if (ranges.update(base, size, flags) != Status::Ok) {
                        return pbt::Outcome::fail("update failed at step " + std::to_string(step));
                    }
                    for (auto p = op.first_page; p < op.first_page + op.page_count; ++p) {
                        oracle[p] = flags;
                    }
                } else if (op.kind == Op::Kind::PrepareCommit) {
                    auto prepared = ranges.prepare_update(base, size, flags);
                    if (prepared.is_err()) {
                        return pbt::Outcome::fail("prepare_update failed at step " +
                                                  std::to_string(step));
                    }
                    prepared.unwrap().commit();
                    for (auto p = op.first_page; p < op.first_page + op.page_count; ++p) {
                        oracle[p] = flags;
                    }
                } else if (op.kind == Op::Kind::PrepareAbort) {
                    {
                        auto prepared = ranges.prepare_update(base, size, flags);
                        if (prepared.is_err()) {
                            return pbt::Outcome::fail("prepare_update(abort) failed at step " +
                                                      std::to_string(step));
                        }
                        // PendingUpdate destroys uncommitted here and must roll
                        // back any boundary splits without altering permissions.
                    }
                } else {
                    auto cursor = base;
                    auto enumerator = ranges.make_enumerator(base, size);
                    while (auto [span_base, span_size, mmuf] = enumerator.next()) {
                        if (span_base != cursor || span_size == 0 || span_size % PAGE != 0) {
                            return pbt::Outcome::fail("subrange enumerator discontinuity");
                        }
                        auto const start_p = (span_base - WINDOW_BASE) / PAGE;
                        auto const cnt = span_size / PAGE;
                        for (auto p = usize{0}; p < cnt; ++p) {
                            if (oracle[start_p + p] != mmuf) {
                                return pbt::Outcome::fail("subrange enumerator flags mismatch");
                            }
                        }
                        cursor = span_base + span_size;
                    }
                    if (cursor != base + size) {
                        return pbt::Outcome::fail("subrange enumerator incomplete");
                    }

                    // The same part, made once by copying it and once by cutting a
                    // copy of the whole down to it.
                    auto part = ranges.copy_window(base, size);
                    auto whole = ranges.copy_window(WINDOW_BASE, WINDOW_SIZE);
                    if (part.is_err() || whole.is_err()) {
                        return pbt::Outcome::fail("copy_window failed");
                    }
                    whole.unwrap().narrow(base, size);
                    if (!part_matches_oracle(part.unwrap(), oracle, op.first_page, op.page_count) ||
                        !part_matches_oracle(whole.unwrap(), oracle, op.first_page,
                                             op.page_count)) {
                        return pbt::Outcome::fail("a part disagrees with the whole");
                    }
                }

                if (auto outcome = check_against_oracle(ranges, oracle, step); !outcome.ok) {
                    return outcome;
                }
            }
            return pbt::Outcome::pass();
        },
        format_op);

    EXPECT_TRUE(report.passed) << report.summary();
}

} // namespace
