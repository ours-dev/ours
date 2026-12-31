/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <string>
#include <vector>

#include "../request.hpp"
#include <gtest/gtest.h>

namespace {
using grep::Request;
using Args = std::vector<std::string_view>;
using Show = Request::Show;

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

/// Whether what |request| looks for is |text|.
auto looks_for(Request const &request, std::string_view const text) -> bool {
    return request.pattern.is_whole(request.pattern.advance(0, text));
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Request, IsAPatternAndThenPaths) {
    auto const request = parse({"word", "/a", "/b"});
    EXPECT_TRUE(looks_for(request, "word"));
    EXPECT_FALSE(looks_for(request, "Word"));
    EXPECT_TRUE(std::ranges::equal(request.paths, Args{"/a", "/b"}));
    EXPECT_FALSE(request.recursive);
    EXPECT_FALSE(request.numbered);
    EXPECT_EQ(request.show, Show::Lines);
}

TEST(Request, TakesOptionsAnywhereAloneOrTogether) {
    for (auto const &args: std::vector<Args>{{"-r", "-i", "-n", "word", "/a"},
                                             {"-rin", "word", "/a"},
                                             {"word", "-r", "/a", "-ni"},
                                             {"-r", "-r", "word", "/a", "-i", "-n"}}) {
        auto const request = parse(args);
        EXPECT_TRUE(looks_for(request, "WORD"));
        EXPECT_TRUE(request.recursive);
        EXPECT_TRUE(request.numbered);
        EXPECT_TRUE(std::ranges::equal(request.paths, Args{"/a"}));
    }
}

TEST(Request, ShowsTheLeastItWasAskedFor) {
    EXPECT_EQ(parse({"-c", "word", "/a"}).show, Show::Counts);
    EXPECT_EQ(parse({"-q", "word", "/a"}).show, Show::Nothing);
    EXPECT_EQ(parse({"-qc", "word", "/a"}).show, Show::Nothing);
    EXPECT_EQ(parse({"-cq", "word", "/a"}).show, Show::Nothing);
}

TEST(Request, TakesNoOptionAfterTheMarkThatEndsThem) {
    auto const request = parse({"-n", "--", "-r", "-c", "--"});
    EXPECT_TRUE(request.numbered);
    EXPECT_FALSE(request.recursive);
    EXPECT_TRUE(looks_for(request, "-r"));
    EXPECT_TRUE(std::ranges::equal(request.paths, Args{"-c", "--"}));
}

TEST(Request, SaysWhatIsWrong) {
    constexpr auto COUNT = "a pattern and at least one path are needed";
    constexpr auto OPTIONS = "the options are -r, -c, -n, -i and -q";
    constexpr auto PATTERN = "a pattern has from 1 to 255 characters";
    EXPECT_EQ(wrong_with({}), COUNT);
    EXPECT_EQ(wrong_with({"-r"}), COUNT);
    EXPECT_EQ(wrong_with({"word"}), COUNT);
    EXPECT_EQ(wrong_with({"-x", "word", "/a"}), OPTIONS);
    EXPECT_EQ(wrong_with({"-rx", "word", "/a"}), OPTIONS);
    EXPECT_EQ(wrong_with({"-", "word", "/a"}), OPTIONS);
    EXPECT_EQ(wrong_with({"", "/a"}), PATTERN);
    auto const longest = std::string(255, 'a');
    EXPECT_EQ(wrong_with({longest, "/a"}), "");
    EXPECT_EQ(wrong_with({longest + "a", "/a"}), PATTERN);
    EXPECT_EQ(wrong_with(Args(1 + Request::MAX_PATHS, "/a")), "");
    EXPECT_EQ(wrong_with(Args(2 + Request::MAX_PATHS, "/a")), "there are too many paths");
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
