/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <string>
#include <string_view>
#include <vector>

#include "../request.hpp"
#include <gtest/gtest.h>

namespace {
using sort::Request;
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
TEST(Request, IsAFileSortedByItsBytesOnOneThreadForTheConsole) {
    auto const request = parse({"/a"});
    EXPECT_EQ(request.input.view(), "/a");
    EXPECT_TRUE(request.output.is_none());
    EXPECT_FALSE(request.rules.by_number);
    EXPECT_FALSE(request.rules.reversed);
    EXPECT_FALSE(request.rules.unique);
    EXPECT_EQ(request.threads, 1U);
}

TEST(Request, TakesEachOptionForItself) {
    EXPECT_TRUE(parse({"-n", "/a"}).rules.by_number);
    EXPECT_FALSE(parse({"-n", "/a"}).rules.reversed);
    EXPECT_TRUE(parse({"-r", "/a"}).rules.reversed);
    EXPECT_FALSE(parse({"-r", "/a"}).rules.unique);
    EXPECT_TRUE(parse({"-u", "/a"}).rules.unique);
    EXPECT_FALSE(parse({"-u", "/a"}).rules.by_number);
}

TEST(Request, TakesOptionsAnywhereAloneOrTogether) {
    for (auto const &args: std::vector<Args>{{"-r", "-n", "-u", "-j", "4", "/a", "/b"},
                                             {"-rnuj4", "/a", "/b"},
                                             {"/a", "-unr", "/b", "-j16", "-j", "4"}}) {
        auto const request = parse(args);
        EXPECT_TRUE(request.rules.by_number);
        EXPECT_TRUE(request.rules.reversed);
        EXPECT_TRUE(request.rules.unique);
        EXPECT_EQ(request.threads, 4U);
        EXPECT_EQ(request.input.view(), "/a");
        EXPECT_EQ(request.output->view(), "/b");
    }
}

TEST(Request, LetsAFileBeSortedIntoItself) {
    EXPECT_EQ(parse({"/a", "/b/../a"}).output->view(), "/a");
}

TEST(Request, SaysWhatIsWrong) {
    constexpr auto NAMES = "one input is needed, and at most one output";
    constexpr auto OPTIONS = "the options are -r, -u, -n and -j";
    constexpr auto PATH = "a path starts with / and has at most 1024 characters";
    constexpr auto THREADS = "-j takes a number of threads from 1 to 16";
    EXPECT_EQ(wrong_with({}), NAMES);
    EXPECT_EQ(wrong_with({"-r"}), NAMES);
    EXPECT_EQ(wrong_with({"/a", "/b", "/c"}), NAMES);
    EXPECT_EQ(wrong_with({"-k", "/a"}), OPTIONS);
    EXPECT_EQ(wrong_with({"-", "/a"}), OPTIONS);
    EXPECT_EQ(wrong_with({"-rk", "/a"}), OPTIONS);
    EXPECT_EQ(wrong_with({"a"}), PATH);
    EXPECT_EQ(wrong_with({"/a", "b"}), PATH);
    EXPECT_EQ(wrong_with({"/" + std::string(1024, 'a')}), PATH);
    for (auto const &args: std::vector<Args>{
             {"/a", "-j"}, {"-j0", "/a"}, {"-j17", "/a"}, {"-j", "/a"}, {"-j4r", "/a"}}) {
        EXPECT_EQ(wrong_with(args), THREADS);
    }
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
