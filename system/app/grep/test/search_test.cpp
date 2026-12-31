/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/debug.hpp>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "../../common/test/fake_fsio.hpp"
#include "../search.hpp"
#include <gtest/gtest.h>

namespace {
using grep::Request;
using grep::Search;
using ours::Status;
using prot::io::Dirent;
using prot::io::DirentType;

/// Everything written to the console.
auto console() -> std::string & {
    static auto CONSOLE = std::string{};
    return CONSOLE;
}

auto entry(std::string_view const name, DirentType const type) -> Dirent {
    return {.ino = prot::io::INO_UNKNOWN, .type = type, .name = name};
}

class SearchTest: public ::testing::Test {
  protected:
    SearchTest() {
        fake::files() = {};
        console().clear();
    }

    ~SearchTest() override {
        EXPECT_TRUE(fake::files().open.empty()) << "a connection was left open";
    }

    static auto put_file(std::string const &path, std::string const &bytes) -> void {
        fake::files().nodes[path] = {.bytes = bytes, .step = 3};
    }

    static auto put_directory(std::string const &path, std::vector<Dirent> const &entries) -> void {
        fake::files().nodes[path] = {.pages = fake::Pages{entries}};
    }

    /// "/s", with a file, a directory with another, and one that has no "two".
    static auto put_tree() -> void {
        put_directory("/s", {entry("a", DirentType::File), entry("d", DirentType::Directory),
                             entry("z", DirentType::File)});
        put_directory("/s/d", {entry("b", DirentType::File)});
        put_file("/s/a", "one\ntwo\n");
        put_file("/s/d/b", "two\nTwo\ntwo");
        put_file("/s/z", "three\n");
    }

    /// Runs grep with |args|, which are right.
    auto run(std::vector<std::string_view> const &args) -> Search::Tally {
        auto const request = Request::parse(args).unwrap();
        return Search{request, *m_walk, m_block}.run();
    }

    /// What run() writes to the console.
    auto printed(std::vector<std::string_view> const &args) -> std::string {
        console().clear();
        auto _ = run(args);
        return console();
    }

    std::vector<u8> m_block = std::vector<u8>(prot::io::MAX_BUF);
    std::unique_ptr<app::TreeWalk> m_walk = std::make_unique<app::TreeWalk>();
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(SearchTest, PrintsTheLinesOfOneFileAsTheyAre) {
    put_file("/a", "one\ntwo\nthree two\n");
    EXPECT_EQ(printed({"two", "/a"}), "two\nthree two\n");
    EXPECT_EQ(printed({"-n", "two", "/a"}), "2:two\n3:three two\n");
    EXPECT_EQ(printed({"-c", "two", "/a"}), "2\n");
    EXPECT_EQ(printed({"-q", "two", "/a"}), "");
    EXPECT_EQ(printed({"-i", "TWO", "/a"}), "two\nthree two\n");
    EXPECT_EQ(printed({"four", "/a"}), "");
    EXPECT_EQ(printed({"-c", "four", "/a"}), "0\n");
}

TEST_F(SearchTest, NamesTheFileWhenThereMayBeMore) {
    put_file("/a", "one\ntwo\n");
    put_file("/b", "two\n");
    EXPECT_EQ(printed({"two", "/a", "/b"}), "/a:two\n/b:two\n");
    EXPECT_EQ(printed({"-n", "two", "/a", "/b"}), "/a:2:two\n/b:1:two\n");
    EXPECT_EQ(printed({"-c", "one", "/a", "/b"}), "/a:1\n/b:0\n");
    EXPECT_EQ(printed({"-r", "one", "//a"}), "/a:one\n");
}

TEST_F(SearchTest, SearchesEveryFileOfATree) {
    put_tree();
    EXPECT_EQ(printed({"-r", "two", "/s"}), "/s/a:two\n/s/d/b:two\n/s/d/b:two\n");
    EXPECT_EQ(printed({"-rci", "two", "/s"}), "/s/a:1\n/s/d/b:3\n/s/z:0\n");
    EXPECT_EQ(printed({"-rc", "two", "/s/d", "/s/z"}), "/s/d/b:2\n/s/z:0\n");
}

TEST_F(SearchTest, ReadsAllOfItWhateverItShows) {
    put_tree();
    for (auto const *const show: {"-r", "-rc", "-rq"}) {
        auto const tally = run({show, "two", "/s"});
        EXPECT_EQ(tally.lines, 3U) << show;
        EXPECT_EQ(tally.files, 3U) << show;
        EXPECT_EQ(tally.files_with_lines, 2U) << show;
        EXPECT_EQ(tally.bytes, 25U) << show;
        EXPECT_FALSE(tally.has_failed) << show;
    }
}

TEST_F(SearchTest, FindsWhatLiesAcrossTwoBlocks) {
    auto const text = std::string(prot::io::MAX_BUF - 2, 'x') + "word\nword\n";
    fake::files().nodes["/a"] = {.bytes = text};
    EXPECT_EQ(printed({"-c", "word", "/a"}), "2\n");
}

TEST_F(SearchTest, CountsBinaryLinesWithoutPrintingThem) {
    using namespace std::string_literals;
    put_file("/a", "\0ELF\n"s
                   "an ELF\n"
                   "\x1B[2J ELF\n"
                   "\x7F ELF\n");
    EXPECT_EQ(printed({"ELF", "/a"}), "an ELF\ngrep: /a: binary lines, not shown: 3\n");
    EXPECT_EQ(printed({"-r", "ELF", "/a"}), "/a:an ELF\ngrep: /a: binary lines, not shown: 3\n");
    EXPECT_EQ(printed({"-c", "ELF", "/a"}), "4\n");
    EXPECT_EQ(printed({"-q", "ELF", "/a"}), "");
    EXPECT_EQ(run({"ELF", "/a"}).lines, 4U);
}

TEST_F(SearchTest, PrintsTextThatIsNotAscii) {
    put_file("/a", "a\tb\r\n\xE6\x96\x87 b\n");
    EXPECT_EQ(printed({"b", "/a"}), "a\tb\r\n\xE6\x96\x87 b\n");
}

TEST_F(SearchTest, SaysThatALineGoesOn) {
    auto const start = std::string(grep::Scanner::MAX_SHOWN, 'x');
    fake::files().nodes["/a"] = {.bytes = start + "word\n"};
    EXPECT_EQ(printed({"-n", "word", "/a"}), "1:" + start + "...\n");
}

TEST_F(SearchTest, TakesADirectoryOnlyWithTheOption) {
    put_tree();
    put_file("/a", "two\n");
    EXPECT_EQ(printed({"two", "/s", "/a"}), "grep: /s is a directory, which takes -r\n/a:two\n");
    EXPECT_TRUE(run({"two", "/s", "/a"}).has_failed);
}

TEST_F(SearchTest, GoesOnPastWhatItCannotRead) {
    put_tree();
    fake::files().nodes["/s/a"].opens = Status::AccessDenied;
    EXPECT_EQ(printed({"-rc", "two", "/none", "none", "/s"}),
              "grep: reading /none failed: NotFound\n"
              "grep: reading none failed: NotFound\n"
              "grep: reading /s/a failed: AccessDenied\n"
              "/s/d/b:2\n/s/z:0\n");
    auto const tally = run({"-r", "two", "/s"});
    EXPECT_TRUE(tally.has_failed);
    EXPECT_EQ(tally.files, 2U);

    fake::files().nodes["/s/d"].opens = Status::PeerClosed;
    EXPECT_EQ(printed({"-rq", "two", "/s"}), "grep: reading /s/a failed: AccessDenied\n"
                                             "grep: reading /s/d failed: PeerClosed\n");
}

TEST_F(SearchTest, PrintsWhatItFoundBeforeAFileBroke) {
    using namespace std::string_literals;
    auto const start = "two\n\0two\n"s;
    auto const text = start + std::string(prot::io::MAX_BUF, 'x');
    fake::files().nodes["/a"] = {.bytes = text + "two\n", .breaks_at = text.size()};
    EXPECT_EQ(printed({"two", "/a"}), "two\n"
                                      "grep: /a: binary lines, not shown: 1\n"
                                      "grep: reading /a failed: PeerClosed\n");
    // Half a count would pass for one.
    EXPECT_EQ(printed({"-c", "two", "/a"}), "grep: reading /a failed: PeerClosed\n");
    auto const tally = run({"-q", "two", "/a"});
    EXPECT_EQ(tally.lines, 2U);
    EXPECT_EQ(tally.files, 0U);
    EXPECT_EQ(tally.files_with_lines, 0U);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace

auto ours::debug_write(char const *const buffer, usize const length) -> Status {
    console().append(buffer, length);
    return Status::Ok;
}
