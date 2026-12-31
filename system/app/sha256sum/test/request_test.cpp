/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <string>
#include <vector>

#include "../request.hpp"
#include <gtest/gtest.h>

namespace {
using sha256sum::Request;
using Args = std::vector<std::string_view>;

/// What parse() finds wrong with |args|, empty when nothing is.
auto wrong_with(Args const &args) -> std::string {
    auto const parsed = Request::parse(args);
    if (parsed.is_ok()) {
        return {};
    }
    return std::string{parsed.unwrap_err()};
}

auto parse(Args const &args) -> Request {
    return Request::parse(args).unwrap();
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Request, IsPathsHashedOnceOnOneThread) {
    auto const request = parse({"/a", "/b"});
    EXPECT_TRUE(std::ranges::equal(request.paths, Args{"/a", "/b"}));
    EXPECT_FALSE(request.recursive);
    EXPECT_EQ(request.threads, 1U);
    EXPECT_EQ(request.rounds, 1U);
}

TEST(Request, TakesOptionsAnywhereAloneOrTogether) {
    for (auto const &args: std::vector<Args>{{"-r", "-j", "4", "-n", "20", "/a"},
                                             {"-rj4", "-n20", "/a"},
                                             {"-rj", "4", "/a", "-n", "20"},
                                             {"/a", "-j9", "-n20", "-rj4"}}) {
        auto const request = parse(args);
        EXPECT_TRUE(request.recursive);
        EXPECT_EQ(request.threads, 4U);
        EXPECT_EQ(request.rounds, 20U);
        EXPECT_TRUE(std::ranges::equal(request.paths, Args{"/a"}));
    }
}

TEST(Request, TakesNoOptionAfterTheMarkThatEndsThem) {
    auto const request = parse({"-j2", "--", "-r", "--"});
    EXPECT_EQ(request.threads, 2U);
    EXPECT_FALSE(request.recursive);
    EXPECT_TRUE(std::ranges::equal(request.paths, Args{"-r", "--"}));
}

TEST(Request, SaysWhatIsWrong) {
    constexpr auto PATHS = "at least one path is needed";
    constexpr auto OPTIONS = "the options are -r, -j and -n";
    constexpr auto THREADS = "-j takes a number of threads from 1 to 16";
    constexpr auto ROUNDS = "-n takes a number of rounds from 1 to 10000";
    EXPECT_EQ(wrong_with({}), PATHS);
    EXPECT_EQ(wrong_with({"-r", "-j", "2"}), PATHS);
    EXPECT_EQ(wrong_with({"-", "/a"}), OPTIONS);
    EXPECT_EQ(wrong_with({"-x", "/a"}), OPTIONS);
    EXPECT_EQ(wrong_with({"-rx", "/a"}), OPTIONS);
    for (auto const *const number: {"0", "17", "4K", "", "18446744073709551616"}) {
        EXPECT_EQ(wrong_with({"-j", number, "/a"}), THREADS) << number;
    }
    EXPECT_EQ(wrong_with({"/a", "-j"}), THREADS);
    EXPECT_EQ(wrong_with({"-j4r", "/a"}), THREADS);
    EXPECT_EQ(wrong_with({"-n0", "/a"}), ROUNDS);
    EXPECT_EQ(wrong_with({"-n10001", "/a"}), ROUNDS);
    EXPECT_EQ(wrong_with({"/a", "-n"}), ROUNDS);
    EXPECT_EQ(wrong_with({"-j16", "-n10000", "/a"}), "");
    EXPECT_EQ(wrong_with(Args(Request::MAX_PATHS, "/a")), "");
    EXPECT_EQ(wrong_with(Args(Request::MAX_PATHS + 1, "/a")), "there are too many paths");
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
