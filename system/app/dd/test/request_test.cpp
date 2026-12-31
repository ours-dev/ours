/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <array>
#include <string>
#include <vector>

#include "../request.hpp"
#include <gtest/gtest.h>

namespace {
using dd::Generator;
using dd::Request;

auto parse(std::vector<std::string_view> const &args) -> ustl::Result<Request, std::string_view> {
    return Request::parse(args);
}

/// What parse() finds wrong with |args|, empty when nothing is.
auto wrong_with(std::vector<std::string_view> const &args) -> std::string {
    auto const parsed = parse(args);
    if (parsed.is_ok()) {
        return {};
    }
    return std::string{parsed.unwrap_err()};
}

auto first_bytes(Request const &request) -> std::array<u8, 16> {
    auto bytes = std::array<u8, 16>{};
    ustl::get<Generator>(request.input).fill(0, bytes);
    return bytes;
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Request, CopiesAFileToItsEndUnlessTold) {
    auto const request = parse({"in=/boot/bin/dd", "out=/vfs/tmp//a"}).unwrap();
    EXPECT_EQ(ustl::get<app::Path>(request.input).view(), "/boot/bin/dd");
    EXPECT_EQ(request.output->view(), "/vfs/tmp/a");
    EXPECT_EQ(request.block_size, 4096U);
    EXPECT_EQ(request.limit, app::MAX_RATED_BYTES);
}

TEST(Request, TakesTheOperandsInAnyOrder) {
    auto const request = parse({"count=3", "out=null", "bs=64K", "in=/f"}).unwrap();
    EXPECT_TRUE(request.output.is_none());
    EXPECT_EQ(request.block_size, 65'536U);
    EXPECT_EQ(request.limit, 3U * 65'536);
    EXPECT_EQ(parse({"in=/f", "out=null", "bs=1", "bs=2", "count=0"}).unwrap().block_size, 2U);
    EXPECT_EQ(parse({"in=/f", "out=null", "count=0"}).unwrap().limit, 0U);
}

TEST(Request, MakesUpDataOfTheKindAndSeedAsked) {
    using Kind = Generator::Kind;
    auto const expect = [](std::string_view const word, Kind const kind) {
        auto const input = std::string{"in="}.append(word);
        auto expected = std::array<u8, 16>{};
        Generator{kind, 0}.fill(0, expected);
        EXPECT_EQ(first_bytes(parse({input, "out=null", "count=1"}).unwrap()), expected) << word;
    };
    expect("zero", Kind::Zero);
    expect("pattern", Kind::Pattern);
    expect("lines", Kind::Lines);

    auto seeded = std::array<u8, 16>{};
    Generator{Kind::Pattern, 9}.fill(0, seeded);
    // Before in= as well as after: the order says nothing.
    EXPECT_EQ(first_bytes(parse({"seed=9", "in=pattern", "out=null", "count=1"}).unwrap()), seeded);
    EXPECT_EQ(first_bytes(parse({"in=pattern", "out=null", "count=1", "seed=9"}).unwrap()), seeded);
}

TEST(Request, SaysWhatIsWrongWithAnOperand) {
    constexpr auto NAMES = "the operands are in=, out=, bs=, count= and seed=";
    EXPECT_EQ(wrong_with({"in=/f", "out=null", "if=/g"}), NAMES);
    EXPECT_EQ(wrong_with({"in=/f", "out=null", "bs"}), NAMES);
    EXPECT_EQ(wrong_with({"in=/f", "out=null", ""}), NAMES);
    for (auto const in: {"in=", "in=f", "in=null", "in=Zero"}) {
        EXPECT_EQ(wrong_with({in, "out=null"}), "in= is a path from /, zero, pattern or lines");
    }
    for (auto const out: {"out=", "out=f", "out=zero"}) {
        EXPECT_EQ(wrong_with({"in=/f", out}), "out= is a path from / or null");
    }
    for (auto const size: {"bs=", "bs=0", "bs=x", "bs=1048577", "bs=2M"}) {
        EXPECT_EQ(wrong_with({"in=/f", "out=null", size}), "bs= is from 1 to 1M") << size;
    }
    EXPECT_EQ(wrong_with({"in=/f", "out=null", "bs=1M"}), "");
    EXPECT_EQ(wrong_with({"in=/f", "out=null", "count=-1"}), "count= is a number");
    EXPECT_EQ(wrong_with({"in=lines", "out=null", "count=1", "seed=x"}), "seed= is a number");
}

TEST(Request, SaysWhatIsMissing) {
    constexpr auto BOTH = "in= and out= are both needed";
    EXPECT_EQ(wrong_with({}), BOTH);
    EXPECT_EQ(wrong_with({"in=/f"}), BOTH);
    EXPECT_EQ(wrong_with({"out=null"}), BOTH);
}

TEST(Request, RefusesWhatWouldNotEnd) {
    for (auto const in: {"in=zero", "in=pattern", "in=lines"}) {
        EXPECT_EQ(wrong_with({in, "out=/f"}),
                  "zero, pattern and lines have no end: count= is needed");
    }
}

TEST(Request, RefusesToEmptyTheFileItReads) {
    EXPECT_EQ(wrong_with({"in=/a/f", "out=/a//b/../f"}), "in= and out= are the same file");
    EXPECT_EQ(wrong_with({"in=/a/f", "out=/a/f2"}), "");
}

TEST(Request, RefusesASeedNothingUses) {
    constexpr auto SEED = "seed= goes with pattern or lines";
    EXPECT_EQ(wrong_with({"in=/f", "out=null", "seed=1"}), SEED);
    EXPECT_EQ(wrong_with({"in=zero", "out=null", "count=1", "seed=1"}), SEED);
}

TEST(Request, RefusesMoreThanItCanCount) {
    constexpr auto MOST = "bs= times count= is at most 1 PiB";
    EXPECT_EQ(wrong_with({"in=zero", "out=null", "bs=1M", "count=1073741824"}), "");
    EXPECT_EQ(wrong_with({"in=zero", "out=null", "bs=1M", "count=1073741825"}), MOST);
    EXPECT_EQ(wrong_with({"in=zero", "out=null", "bs=1M", "count=18446744073709551615"}), MOST);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
