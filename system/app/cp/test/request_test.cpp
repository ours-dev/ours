/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <string>
#include <vector>

#include "../request.hpp"
#include <gtest/gtest.h>

namespace {
using cp::Request;

/// What parse() finds wrong with |args|, empty when nothing is.
auto wrong_with(std::vector<std::string_view> const &args) -> std::string {
    auto const parsed = Request::parse(args);
    if (parsed.is_ok()) {
        return {};
    }
    return std::string{parsed.unwrap_err()};
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Request, IsASourceAndATarget) {
    auto const request =
        Request::parse(std::vector<std::string_view>{"/boot//bin/dd", "/vfs/tmp/"}).unwrap();
    EXPECT_EQ(request.source.view(), "/boot/bin/dd");
    EXPECT_EQ(request.target.view(), "/vfs/tmp");
    EXPECT_FALSE(request.recursive);
}

TEST(Request, TakesTheOptionAnywhere) {
    for (auto const &args: std::vector<std::vector<std::string_view>>{{"-r", "/a", "/b"},
                                                                      {"/a", "-r", "/b"},
                                                                      {"/a", "/b", "-r"},
                                                                      {"-r", "/a", "-r", "/b"}}) {
        auto const request = Request::parse(args).unwrap();
        EXPECT_TRUE(request.recursive);
        EXPECT_EQ(request.source.view(), "/a");
        EXPECT_EQ(request.target.view(), "/b");
    }
}

TEST(Request, SaysWhatIsWrong) {
    constexpr auto COUNT = "one source and one target are needed";
    constexpr auto PATHS = "a path starts with / and has at most 1024 characters";
    EXPECT_EQ(wrong_with({}), COUNT);
    EXPECT_EQ(wrong_with({"-r"}), COUNT);
    EXPECT_EQ(wrong_with({"/a"}), COUNT);
    EXPECT_EQ(wrong_with({"/a", "/b", "/c"}), COUNT);
    EXPECT_EQ(wrong_with({"-a", "/a", "/b"}), "the only option is -r");
    EXPECT_EQ(wrong_with({"-rr", "/a", "/b"}), "the only option is -r");
    EXPECT_EQ(wrong_with({"-", "/b"}), "the only option is -r");
    EXPECT_EQ(wrong_with({"a", "/b"}), PATHS);
    EXPECT_EQ(wrong_with({"/a", ""}), PATHS);
    auto const longest = "/" + std::string(fsio::MAX_PATH_LENGTH - 1, 'a');
    EXPECT_EQ(wrong_with({longest, "/b"}), "");
    EXPECT_EQ(wrong_with({longest + "a", "/b"}), PATHS);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
