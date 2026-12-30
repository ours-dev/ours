/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <memory>
#include <string>
#include <vector>

#include "fake_fsio.hpp"
#include <app/tree_walk.hpp>
#include <gtest/gtest.h>

namespace {
using ours::Status;
using prot::io::Dirent;
using prot::io::DirentType;

using Pages = std::vector<std::vector<Dirent>>;

auto directory(std::string_view const name) -> Dirent {
    return {.ino = prot::io::INO_UNKNOWN, .type = DirentType::Directory, .name = name};
}

auto file(std::string_view const name) -> Dirent {
    return {.ino = prot::io::INO_UNKNOWN, .type = DirentType::File, .name = name};
}

class TreeWalkTest: public ::testing::Test {
  protected:
    TreeWalkTest() {
        fake::files() = {};
    }

    static auto put(std::string const &path, Pages pages) -> void {
        fake::files().nodes[path] = {.pages = std::move(pages)};
    }

    /// What the walk of |root| says, a line each: "d" or "f" and the path, or "!", the path and
    /// why.
    auto walk(std::string_view const root) -> std::vector<std::string> {
        m_walk->start(app::Path::parse(root).unwrap());
        return rest();
    }

    auto rest() -> std::vector<std::string> {
        auto lines = std::vector<std::string>{};
        while (lines.size() < 1000) {
            auto const next = m_walk->next();
            if (next.is_err()) {
                auto const &failure = next.unwrap_err();
                lines.push_back("! " + std::string{failure.path} + " " +
                                std::string{ours::to_string(failure.status)});
            } else if (next->is_none()) {
                break;
            } else {
                auto const &entry = **next;
                auto const *const kind = entry.type == DirentType::Directory ? "d " : "f ";
                lines.push_back(kind + std::string{entry.path});
            }
        }
        return lines;
    }

    std::unique_ptr<app::TreeWalk> m_walk = std::make_unique<app::TreeWalk>();
};

using Lines = std::vector<std::string>;

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(TreeWalkTest, GivesADirectoryBeforeWhatIsInItAndEveryPage) {
    put("/r", {{directory("."), directory("a"), file("x")}, {file("y")}});
    put("/r/a", {{directory("."), directory("b"), file("p")}});
    put("/r/a/b", {{directory(".")}});
    EXPECT_EQ(walk("/r"), (Lines{"d /r/a", "d /r/a/b", "f /r/a/p", "f /r/x", "f /r/y"}));
    EXPECT_TRUE(fake::files().open.empty());
}

TEST_F(TreeWalkTest, SaysWhereAnEntryIsBelowTheRoot) {
    put("/r", {{directory("a")}});
    put("/r/a", {{file("p")}});
    m_walk->start(app::Path::parse("/r").unwrap());
    EXPECT_EQ((*m_walk->next())->relative, "a");
    EXPECT_EQ((*m_walk->next())->relative, "a/p");

    put("/", {{file("top")}});
    m_walk->start(app::Path::parse("/").unwrap());
    auto const top = **m_walk->next();
    EXPECT_EQ(top.path, "/top");
    EXPECT_EQ(top.relative, "top");
}

TEST_F(TreeWalkTest, AnEmptyDirectoryHasNothing) {
    put("/r", {});
    EXPECT_EQ(walk("/r"), Lines{});
    EXPECT_EQ(rest(), Lines{});
}

TEST_F(TreeWalkTest, ARootThatCannotBeReadIsTheOneFailure) {
    EXPECT_EQ(walk("/r"), Lines{"! /r NotFound"});
}

TEST_F(TreeWalkTest, GoesOnPastADirectoryItCannotRead) {
    put("/r", {{directory("a"), directory("b"), file("x")}});
    fake::files().nodes["/r/a"] = {.opens = Status::AccessDenied};
    fake::files().nodes["/r/b"] = {.pages = {{file("p")}}, .ends = Status::PeerClosed};
    EXPECT_EQ(walk("/r"), (Lines{"d /r/a", "! /r/a AccessDenied", "d /r/b", "f /r/b/p",
                                 "! /r/b PeerClosed", "f /r/x"}));
    EXPECT_TRUE(fake::files().open.empty());
}

TEST_F(TreeWalkTest, GoesOnPastAListingThatIsCutShort) {
    put("/r", {{directory("a"), file("x")}});
    fake::files().nodes["/r/a"] = {.pages = {{file("p")}}, .torn = "torn"};
    EXPECT_EQ(walk("/r"), (Lines{"d /r/a", "f /r/a/p", "! /r/a InvArgs", "f /r/x"}));
}

TEST_F(TreeWalkTest, NeverLeavesTheRootForANameThatIsNone) {
    put("/r", {{directory(".."), directory("../s"), file("a/b"), file("x")}});
    put("/s", {{file("secret")}});
    EXPECT_EQ(walk("/r"), (Lines{"! /r BadPath", "! /r BadPath", "f /r/x"}));
}

TEST_F(TreeWalkTest, GoesOnlySoDeep) {
    auto path = std::string{"/r"};
    for (auto depth = usize{0}; depth <= app::TreeWalk::MAX_DEPTH; ++depth) {
        put(path, {{directory("a"), file("x")}});
        path += "/a";
    }
    auto const lines = walk("/r");
    auto const deepest = "/r" + [] {
        auto names = std::string{};
        for (auto depth = usize{0}; depth < app::TreeWalk::MAX_DEPTH; ++depth) {
            names += "/a";
        }
        return names;
    }();
    // Each of the MAX_DEPTH directories gives its two entries, and the last one is not entered.
    EXPECT_EQ(lines.size(), (2 * app::TreeWalk::MAX_DEPTH) + 1);
    EXPECT_EQ(lines[app::TreeWalk::MAX_DEPTH], "! " + deepest + " NoResource");
    EXPECT_TRUE(fake::files().open.empty());
}

TEST_F(TreeWalkTest, GoesOnPastAPathThatIsTooLong) {
    auto const name = std::string(prot::io::MAX_NAME_LENGTH, 'n');
    put("/r", {{directory(name), file("x")}});
    auto path = std::string{"/r"};
    // Three of these names fit a path, and a fourth does not.
    for (auto depth = 0; depth < 3; ++depth) {
        path += "/" + name;
        put(path, {{directory(name)}});
    }
    auto const lines = walk("/r");
    ASSERT_EQ(lines.size(), 5U);
    EXPECT_EQ(lines[3], "! " + path + " BadPath");
    EXPECT_EQ(lines[4], "f /r/x");
}

TEST_F(TreeWalkTest, StartsOverAndLetsGoWhereverItIs) {
    put("/r", {{directory("a"), file("x")}});
    put("/r/a", {{file("p")}});
    put("/s", {{file("y")}});
    m_walk->start(app::Path::parse("/r").unwrap());
    auto _ = m_walk->next();
    auto _ = m_walk->next();
    EXPECT_EQ(fake::files().open.size(), 2U);
    EXPECT_EQ(walk("/s"), Lines{"f /s/y"});

    m_walk->start(app::Path::parse("/r").unwrap());
    auto _ = m_walk->next();
    m_walk.reset();
    EXPECT_TRUE(fake::files().open.empty());
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
