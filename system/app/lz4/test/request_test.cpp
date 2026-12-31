/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <string>
#include <string_view>
#include <vector>

#include "../request.hpp"
#include <gtest/gtest.h>

namespace {
using lz4::Request;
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
TEST(Request, CompressesFastOnOneThread) {
    auto const request = parse({"/a", "/b//c"});
    EXPECT_EQ(request.input.view(), "/a");
    EXPECT_EQ(request.output.view(), "/b/c");
    EXPECT_EQ(request.packing->level.value, 1U);
    EXPECT_EQ(request.packing->block_size.bytes(), 256U << 10);
    EXPECT_EQ(request.threads, 1U);
}

TEST(Request, TakesOptionsAnywhereAloneOrTogether) {
    for (auto const &args: std::vector<Args>{{"-9", "-j", "4", "-b", "64K", "/a", "/b"},
                                             {"-9j4", "-b64K", "/a", "/b"},
                                             {"-9b", "64K", "/a", "-j4", "/b"},
                                             {"-12", "/a", "/b", "-j2", "-b1M", "-9b64K", "-j4"}}) {
        auto const request = parse(args);
        EXPECT_EQ(request.packing->level.value, 9U);
        EXPECT_EQ(request.packing->block_size.bytes(), 64U << 10);
        EXPECT_EQ(request.threads, 4U);
        EXPECT_EQ(request.input.view(), "/a");
        EXPECT_EQ(request.output.view(), "/b");
    }
    for (auto const &args: std::vector<Args>{{"-dj4", "/a", "/b"}, {"/a", "/b", "-j4", "-d"}}) {
        auto const request = parse(args);
        EXPECT_TRUE(request.packing.is_none());
        EXPECT_EQ(request.threads, 4U);
    }
}

TEST(Request, SaysWhatIsWrong) {
    constexpr auto OPTIONS = "the options are -d, -1 to -12, -j and -b";
    constexpr auto FILES = "one input and one output are needed";
    constexpr auto PATHS = "a path starts with / and has at most 1024 characters";
    constexpr auto THREADS = "-j takes a number of threads from 1 to 16";
    constexpr auto BLOCKS = "-b takes 64K, 256K, 1M or 4M";
    constexpr auto FRAME = "-d takes no level and no -b, since the file says what it needs";
    EXPECT_EQ(wrong_with({}), FILES);
    EXPECT_EQ(wrong_with({"-d", "/a"}), FILES);
    EXPECT_EQ(wrong_with({"/a", "/b", "/c"}), FILES);
    EXPECT_EQ(wrong_with({"/a", "b"}), PATHS);
    EXPECT_EQ(wrong_with({"", "/b"}), PATHS);
    EXPECT_EQ(wrong_with({"/a/b", "/a//b/"}), "the input and the output are the same");
    for (auto const *const option: {"-", "-x", "-dx", "--", "-0", "-13", "-9x", "-99999999999"}) {
        EXPECT_EQ(wrong_with({option, "/a", "/b"}), OPTIONS) << option;
    }
    EXPECT_EQ(wrong_with({"-j0", "/a", "/b"}), THREADS);
    EXPECT_EQ(wrong_with({"-j17", "/a", "/b"}), THREADS);
    EXPECT_EQ(wrong_with({"/a", "/b", "-j"}), THREADS);
    for (auto const *const size: {"-b0", "-b63K", "-b128K", "-b16M", "-bx"}) {
        EXPECT_EQ(wrong_with({size, "/a", "/b"}), BLOCKS) << size;
    }
    EXPECT_EQ(wrong_with({"/a", "/b", "-b"}), BLOCKS);
    EXPECT_EQ(wrong_with({"-d9", "/a", "/b"}), FRAME);
    EXPECT_EQ(wrong_with({"-b1M", "/a", "/b", "-d"}), FRAME);
    for (auto const *const right: {"-1", "-12", "-j16", "-b4M", "-b65536"}) {
        EXPECT_EQ(wrong_with({right, "/a", "/b"}), "") << right;
    }
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
