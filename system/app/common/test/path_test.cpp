/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <string>
#include <string_view>

#include <app/path.hpp>
#include <gtest/gtest.h>

namespace {
using ours::Status;

auto path(std::string_view const text) -> app::Path {
    return app::Path::parse(text).unwrap();
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Path, IsCleanedAsItIsRead) {
    EXPECT_EQ(path("/vfs//tmp/./a/../b/").view(), "/vfs/tmp/b");
    EXPECT_EQ(path("/..").view(), "/");
}

TEST(Path, IsAbsolute) {
    EXPECT_EQ(app::Path::parse("a/b").unwrap_err(), Status::NotFound);
    EXPECT_EQ(app::Path::parse("").unwrap_err(), Status::NotFound);
}

TEST(Path, HasALongestLength) {
    auto const longest = "/" + std::string(fsio::MAX_PATH_LENGTH - 1, 'a');
    EXPECT_EQ(path(longest).view(), longest);
    EXPECT_EQ(app::Path::parse(longest + "a").unwrap_err(), Status::BadPath);
}

TEST(Path, NameIsItsLast) {
    EXPECT_EQ(path("/vfs/tmp").name(), "tmp");
    EXPECT_EQ(path("/vfs").name(), "vfs");
    EXPECT_EQ(path("/").name(), "");
}

TEST(Path, GoesDownAndUp) {
    auto at = path("/");
    EXPECT_EQ(at.push("vfs"), Status::Ok);
    EXPECT_EQ(at.view(), "/vfs");
    EXPECT_EQ(at.push("tmp/a"), Status::Ok);
    EXPECT_EQ(at.view(), "/vfs/tmp/a");
    at.pop();
    EXPECT_EQ(at.view(), "/vfs/tmp");
    at.pop();
    at.pop();
    EXPECT_EQ(at.view(), "/");
    at.pop();
    EXPECT_EQ(at.view(), "/");
}

TEST(Path, StaysAsItWasWhenItCannotGoDown) {
    auto at = path("/vfs");
    for (auto const *const refused: {"", ".", "..", "/a", "a/", "a//b", "a/../b"}) {
        EXPECT_EQ(at.push(refused), Status::BadPath) << '"' << refused << '"';
    }
    EXPECT_EQ(at.push(std::string(fsio::MAX_PATH_LENGTH - 4, 'a')), Status::BadPath);
    EXPECT_EQ(at.view(), "/vfs");
    EXPECT_EQ(at.push(std::string(fsio::MAX_PATH_LENGTH - 5, 'a')), Status::Ok);
}

TEST(Path, KnowsWhatItIsBelow) {
    auto const directory = path("/vfs/tmp");
    EXPECT_TRUE(path("/vfs/tmp").is_at_or_below(directory));
    EXPECT_TRUE(path("/vfs/tmp/a/b").is_at_or_below(directory));
    EXPECT_TRUE(path("/vfs/x/../tmp/a").is_at_or_below(directory));
    EXPECT_FALSE(path("/vfs/tmpfile").is_at_or_below(directory));
    EXPECT_FALSE(path("/vfs").is_at_or_below(directory));
    EXPECT_TRUE(path("/vfs").is_at_or_below(path("/")));
    EXPECT_TRUE(path("/").is_at_or_below(path("/")));
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
