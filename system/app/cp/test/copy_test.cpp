/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "../../common/test/fake_fsio.hpp"
#include "../copy.hpp"
#include <gtest/gtest.h>

namespace {
using cp::Copy;
using cp::Plan;
using cp::Request;
using ours::Status;
using prot::io::Dirent;
using prot::io::DirentType;

using Lines = std::vector<std::string>;

auto entry(std::string_view const name, DirentType const type) -> Dirent {
    return {.ino = prot::io::INO_UNKNOWN, .type = type, .name = name};
}

/// What a run of cp comes to: |why| when it was refused, else what failed, a line each, and how
/// much was copied.
struct Ran {
    std::string why;
    Lines failures;
    Copy::Tally tally;
};

class CopyTest: public ::testing::Test {
  protected:
    CopyTest() {
        fake::files() = {};
    }

    ~CopyTest() override {
        // A copy that stops leaves the walk where it is, and the walk lets go of that.
        m_walk.reset();
        EXPECT_TRUE(fake::files().open.empty()) << "a connection was left open";
    }

    static auto put_file(std::string const &path, std::string const &bytes) -> void {
        fake::files().nodes[path] = {.bytes = bytes, .step = 3};
    }

    static auto put_directory(std::string const &path, std::vector<Dirent> const &entries = {})
        -> void {
        fake::files().nodes[path] = {.pages = fake::Pages{entries}};
    }

    /// "/s", with two files, a directory with a third, and an empty one.
    static auto put_tree() -> void {
        put_directory("/s", {entry("a", DirentType::File), entry("d", DirentType::Directory),
                             entry("e", DirentType::Directory), entry("z", DirentType::File)});
        put_directory("/s/d", {entry("b", DirentType::File)});
        put_directory("/s/e");
        put_file("/s/a", "of a");
        put_file("/s/d/b", "of b, longer");
        put_file("/s/z", "");
    }

    /// Runs cp with |args|, which are right.
    auto run(std::vector<std::string_view> const &args) -> Ran {
        auto const plan = Plan::make(Request::parse(args).unwrap(), m_block);
        if (plan.is_err()) {
            return {.why = std::string{plan.unwrap_err()}, .failures = {}, .tally = {}};
        }
        auto copy = Copy{*plan, *m_walk, m_block};
        auto failures = Lines{};
        for (auto failure = copy.run(); failure.is_some() && failures.size() < 100;
             failure = copy.run()) {
            auto const *const side =
                failure->side == Copy::Failure::Side::Source ? "source " : "target ";
            failures.push_back(side + std::string{failure->path} + " " +
                               std::string{ours::to_string(failure->status)});
        }
        return {.why = {}, .failures = failures, .tally = copy.tally()};
    }

    static auto exists(std::string_view const path) -> bool {
        return fake::files().nodes.contains(path);
    }

    static auto is_directory(std::string_view const path) -> bool {
        return exists(path) && fake::files().nodes.find(path)->second.pages.has_value();
    }

    static auto contents(std::string_view const path) -> std::string {
        if (!exists(path)) {
            return "(nothing there)";
        }
        return fake::files().nodes.find(path)->second.bytes;
    }

    std::vector<u8> m_block = std::vector<u8>(prot::io::MAX_BUF);
    std::unique_ptr<app::TreeWalk> m_walk = std::make_unique<app::TreeWalk>();
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(CopyTest, CopiesAFileToANewName) {
    put_file("/a", "contents");
    auto const ran = run({"/a", "/b"});
    EXPECT_EQ(ran.why, "");
    EXPECT_EQ(ran.failures, Lines{});
    EXPECT_EQ(contents("/b"), "contents");
    EXPECT_EQ(contents("/a"), "contents");
    EXPECT_EQ(ran.tally.files, 1U);
    EXPECT_EQ(ran.tally.directories, 0U);
    EXPECT_EQ(ran.tally.bytes, 8U);
}

TEST_F(CopyTest, CopiesAFileOfManyBlocks) {
    auto bytes = std::string(prot::io::MAX_BUF * 5 / 2, 'x');
    for (auto i = usize{0}; i < bytes.size(); ++i) {
        bytes[i] = static_cast<char>('a' + (i % 23));
    }
    fake::files().nodes["/a"] = {.bytes = bytes};
    EXPECT_EQ(run({"/a", "/b"}).tally.bytes, bytes.size());
    EXPECT_EQ(contents("/b"), bytes);
}

TEST_F(CopyTest, ReplacesWhatAFileHeld) {
    put_file("/a", "new");
    put_file("/b", "something longer than that");
    EXPECT_EQ(run({"/a", "/b"}).failures, Lines{});
    EXPECT_EQ(contents("/b"), "new");
    put_file("/a", "");
    EXPECT_EQ(run({"/a", "/b"}).tally.files, 1U);
    EXPECT_EQ(contents("/b"), "");
}

TEST_F(CopyTest, PutsTheCopyIntoADirectoryUnderItsOwnName) {
    put_file("/x/a", "contents");
    put_directory("/d");
    EXPECT_EQ(run({"/x/a", "/d"}).failures, Lines{});
    EXPECT_EQ(contents("/d/a"), "contents");

    put_tree();
    EXPECT_EQ(run({"-r", "/s", "/d"}).failures, Lines{});
    EXPECT_EQ(contents("/d/s/d/b"), "of b, longer");
}

TEST_F(CopyTest, CopiesATreeWithItsEmptyDirectoriesAndFiles) {
    put_tree();
    auto const ran = run({"-r", "/s", "/t"});
    EXPECT_EQ(ran.failures, Lines{});
    EXPECT_TRUE(is_directory("/t"));
    EXPECT_TRUE(is_directory("/t/d"));
    EXPECT_TRUE(is_directory("/t/e"));
    EXPECT_EQ(contents("/t/a"), "of a");
    EXPECT_EQ(contents("/t/d/b"), "of b, longer");
    EXPECT_EQ(contents("/t/z"), "");
    EXPECT_EQ(ran.tally.files, 3U);
    EXPECT_EQ(ran.tally.directories, 3U);
    EXPECT_EQ(ran.tally.bytes, 16U);
}

TEST_F(CopyTest, AddsATreeToTheOneThatIsThere) {
    put_tree();
    put_directory("/t");
    put_directory("/t/s", {entry("own", DirentType::File)});
    put_file("/t/s/own", "stays");
    put_file("/t/s/a", "goes");
    EXPECT_EQ(run({"-r", "/s", "/t"}).failures, Lines{});
    EXPECT_EQ(contents("/t/s/a"), "of a");
    EXPECT_EQ(contents("/t/s/own"), "stays");
}

TEST_F(CopyTest, CopiesAFileWithTheOptionToo) {
    put_file("/a", "contents");
    EXPECT_EQ(run({"-r", "/a", "/b"}).tally.files, 1U);
    EXPECT_EQ(contents("/b"), "contents");
}

TEST_F(CopyTest, RefusesADirectoryWithoutTheOption) {
    put_tree();
    EXPECT_EQ(run({"/s", "/t"}).why, "the source is a directory, which takes -r");
    EXPECT_FALSE(exists("/t"));
}

TEST_F(CopyTest, RefusesAFileOntoItself) {
    constexpr auto SAME = "the source and the target are the same";
    put_file("/d/a", "contents");
    put_directory("/d", {entry("a", DirentType::File)});
    EXPECT_EQ(run({"/d/a", "/d//a"}).why, SAME);
    EXPECT_EQ(run({"/d/a", "/d"}).why, SAME);
    EXPECT_EQ(contents("/d/a"), "contents");
}

TEST_F(CopyTest, RefusesATreeIntoItself) {
    constexpr auto INSIDE = "a directory cannot be copied into itself";
    put_tree();
    put_directory("/");
    put_directory("/sibling");
    EXPECT_EQ(run({"-r", "/s", "/s"}).why, INSIDE);
    EXPECT_EQ(run({"-r", "/s", "/s/d"}).why, INSIDE);
    EXPECT_EQ(run({"-r", "/s", "/s/new"}).why, INSIDE);
    EXPECT_EQ(run({"-r", "/s", "/"}).why, "the source and the target are the same");
    EXPECT_FALSE(exists("/s/s"));
    EXPECT_FALSE(exists("/s/new"));
    // Its name only starts like the source's.
    EXPECT_EQ(run({"-r", "/s", "/sibling"}).why, "");
}

TEST_F(CopyTest, RefusesATargetWhosePathIsTooLong) {
    auto const directory = "/" + std::string(fsio::MAX_PATH_LENGTH - 2, 'd');
    put_file("/ab", "contents");
    put_directory(directory);
    EXPECT_EQ(run({"/ab", directory}).why, "the target's path is too long");
}

TEST_F(CopyTest, RefusesTheRootWhereTheCopyWouldNeedItsName) {
    put_directory("/", {entry("d", DirentType::Directory)});
    put_directory("/d");
    EXPECT_EQ(run({"-r", "/", "/d"}).why, "the source has no name to go into a directory under");
}

TEST_F(CopyTest, LeavesTheTargetWhenTheSourceCannotBeRead) {
    put_file("/b", "stays");
    EXPECT_EQ(run({"/none", "/b"}).failures, Lines{"source /none NotFound"});
    EXPECT_EQ(contents("/b"), "stays");
    auto const ran = run({"-r", "/none", "/new"});
    EXPECT_EQ(ran.failures, Lines{"source /none NotFound"});
    EXPECT_EQ(ran.tally.files, 0U);
    EXPECT_FALSE(exists("/new"));
}

TEST_F(CopyTest, GoesOnPastWhatItCannotRead) {
    put_tree();
    fake::files().nodes["/s/a"].opens = Status::AccessDenied;
    fake::files().nodes["/s/d"].opens = Status::PeerClosed;
    auto const ran = run({"-r", "/s", "/t"});
    EXPECT_EQ(ran.failures, (Lines{"source /s/a AccessDenied", "source /s/d PeerClosed"}));
    EXPECT_FALSE(exists("/t/a"));
    EXPECT_TRUE(is_directory("/t/e"));
    EXPECT_TRUE(exists("/t/z"));
    EXPECT_EQ(ran.tally.files, 1U);
}

TEST_F(CopyTest, KeepsWhatItReadBeforeAFileBroke) {
    put_tree();
    auto const whole = std::string(prot::io::MAX_BUF, 'x');
    fake::files().nodes["/s/a"] = {.bytes = whole + "rest", .breaks_at = whole.size() + 1};
    auto const ran = run({"-r", "/s", "/t"});
    EXPECT_EQ(ran.failures, Lines{"source /s/a PeerClosed"});
    EXPECT_EQ(contents("/t/a"), whole);
    EXPECT_EQ(ran.tally.files, 2U);
    EXPECT_EQ(ran.tally.bytes, whole.size() + 12);
}

TEST_F(CopyTest, StopsWhenTheTargetTakesNoMore) {
    put_tree();
    fake::files().nodes["/t/d/b"] = {.room = 5};
    auto const ran = run({"-r", "/s", "/t"});
    EXPECT_EQ(ran.failures, Lines{"target /t/d/b NoSpace"});
    EXPECT_TRUE(exists("/t/a"));
    EXPECT_FALSE(exists("/t/e"));
    EXPECT_FALSE(exists("/t/z"));
    EXPECT_EQ(ran.tally.files, 1U);
}

TEST_F(CopyTest, StopsWhenADirectoryCannotBeMade) {
    put_tree();
    fake::files().nodes["/t"] = {.opens = Status::AccessDenied};
    EXPECT_EQ(run({"-r", "/s", "/t"}).failures, Lines{"target /t AccessDenied"});
    EXPECT_FALSE(exists("/t/a"));

    fake::files().nodes.erase("/t");
    put_file("/t/d", "a file where the directory goes");
    auto const ran = run({"-r", "/s", "/t"});
    EXPECT_EQ(ran.failures, Lines{"target /t/d NotDir"});
    EXPECT_EQ(ran.tally.directories, 1U);
    EXPECT_FALSE(exists("/t/z"));
}

TEST_F(CopyTest, StopsWhereAFileWouldReplaceADirectory) {
    put_file("/a", "contents");
    put_directory("/d");
    put_directory("/d/a");
    EXPECT_EQ(run({"/a", "/d"}).failures, Lines{"target /d/a NotFile"});
}

TEST_F(CopyTest, StopsAtAPathTheTargetHasNoRoomFor) {
    put_tree();
    // It leaves room for "/a" and "/d", and not for "/d/b".
    auto const target = "/" + std::string(fsio::MAX_PATH_LENGTH - 3, 't');
    auto const ran = run({"-r", "/s", target});
    EXPECT_EQ(ran.failures, Lines{"target " + target + " BadPath"});
    EXPECT_EQ(contents(target + "/a"), "of a");
}

TEST_F(CopyTest, SaysWhenClosingTheCopyFails) {
    put_file("/a", "contents");
    fake::files().nodes["/b"] = {.closes = Status::PeerClosed};
    auto const ran = run({"/a", "/b"});
    EXPECT_EQ(ran.failures, Lines{"target /b PeerClosed"});
    EXPECT_EQ(ran.tally.files, 0U);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
