/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/debug.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "../../common/test/fake_fsio.hpp"
#include "../../common/test/host_threads.hpp"
#include "../sums.hpp"
#include <app/text.hpp>
#include <gtest/gtest.h>
#include <wire/sha256.hpp>

namespace {
using ours::Status;
using prot::io::Dirent;
using prot::io::DirentType;
using sha256sum::Request;
using sha256sum::Sums;

constexpr auto SUM_OF_NOTHING =
    std::string_view{"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"};
constexpr auto SUM_OF_ABC =
    std::string_view{"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"};

/// Everything written to the console.
auto console() -> std::string & {
    static auto CONSOLE = std::string{};
    return CONSOLE;
}

/// |sum| and |path| as one line.
auto line(std::string_view const sum, std::string_view const path) -> std::string {
    return std::string{sum} + "  " + std::string{path} + "\n";
}

/// |size| bytes in which none is where it was |BLOCK_SIZE| before.
auto bytes_of(usize const size) -> std::string {
    auto bytes = std::string(size, ' ');
    for (auto at = usize{0}; at < size; ++at) {
        bytes[at] = static_cast<char>(at * 7 + at / 251);
    }
    return bytes;
}

class SumsTest: public ::testing::Test {
  protected:
    SumsTest() {
        fake::files() = {};
        fake::threads() = {};
        console().clear();
    }

    ~SumsTest() override {
        EXPECT_TRUE(fake::files().open.empty()) << "a connection was left open";
    }

    static auto put_file(std::string const &path, std::string const &bytes) -> void {
        fake::files().nodes[path] = {.bytes = bytes};
    }

    /// The directory |path| with |count| files "0", "1" and so on, each other than the rest, and
    /// returns the lines of their sums.
    static auto put_files(std::string const &path, usize const count) -> std::string {
        static auto NAMES = std::vector<std::string>{};
        auto lines = std::string{};
        auto page = std::vector<Dirent>{};
        NAMES.clear();
        for (auto index = usize{0}; index < count; ++index) {
            NAMES.push_back(std::to_string(index));
        }
        for (auto const &name: NAMES) {
            auto const bytes = bytes_of(1000 + 37 * page.size());
            page.push_back({.ino = prot::io::INO_UNKNOWN, .type = DirentType::File, .name = name});
            put_file(path + "/" + name, bytes);
            lines += line(app::format_hex(wire::sha256(bytes)).view(), path + "/" + name);
        }
        fake::files().nodes[path] = {.pages = fake::Pages{page}};
        return lines;
    }

    /// Runs sha256sum with |args|, which are right.
    auto run(std::vector<std::string_view> const &args) -> Sums::Tally {
        console().clear();
        auto const request = Request::parse(args).unwrap();
        return std::make_unique<Sums>(request, *m_walk, m_memory, ours::Uandle::Invalid)->run();
    }

    /// What run() writes to the console.
    auto printed(std::vector<std::string_view> const &args) -> std::string {
        auto _ = run(args);
        return console();
    }

    std::vector<u8> m_memory = std::vector<u8>(Sums::MEMORY_SIZE);
    std::unique_ptr<app::TreeWalk> m_walk = std::make_unique<app::TreeWalk>();
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(SumsTest, PrintsWhatOtherSystemsDo) {
    put_file("/abc", "abc");
    put_file("/empty", "");
    EXPECT_EQ(printed({"/abc", "/empty", "//abc"}),
              line(SUM_OF_ABC, "/abc") + line(SUM_OF_NOTHING, "/empty") + line(SUM_OF_ABC, "/abc"));
}

TEST_F(SumsTest, HashesAFileOfAnySize) {
    constexpr auto BLOCK = Sums::BLOCK_SIZE;
    for (auto const size: {BLOCK - 1, BLOCK, BLOCK + 1, 3 * BLOCK, 3 * BLOCK + 100}) {
        auto const bytes = bytes_of(size);
        put_file("/a", bytes);
        for (auto const *const threads: {"-j1", "-j4"}) {
            auto const tally = run({threads, "/a"});
            EXPECT_EQ(console(), line(app::format_hex(wire::sha256(bytes)).view(), "/a")) << size;
            EXPECT_EQ(tally.bytes, size);
            EXPECT_EQ(tally.files, 1U);
            EXPECT_FALSE(tally.has_failed);
        }
    }
}

TEST_F(SumsTest, PrintsTheSameWhateverTheThreads) {
    // Two batches and a part, the first with files that go on after the others have ended.
    auto expected = put_files("/d", 2 * Sums::FILES_AT_ONCE + 5);
    auto const long_one = bytes_of(2 * Sums::BLOCK_SIZE + 9);
    put_file("/long", long_one);
    expected = line(app::format_hex(wire::sha256(long_one)).view(), "/long") + expected;
    for (auto const *const threads: {"-j1", "-j2", "-j3", "-j16"}) {
        auto const tally = run({"-r", threads, "/long", "/d"});
        EXPECT_EQ(console(), expected) << threads;
        EXPECT_EQ(tally.files, 2 * Sums::FILES_AT_ONCE + 6);
    }
}

TEST_F(SumsTest, UsesNoMoreThreadsThanItHasWorkFor) {
    auto _ = put_files("/d", 3);
    EXPECT_EQ(run({"-r", "/d"}).threads, 1U);
    EXPECT_EQ(run({"-rj2", "/d"}).threads, 2U);
    EXPECT_EQ(run({"-rj8", "/d"}).threads, 3U);
    EXPECT_EQ(run({"-j8", "/d/0"}).threads, 1U);
    EXPECT_EQ(run({"-j8", "-n20", "/d/0"}).threads, 8U);
    // The first round is by itself, for the others to be compared with.
    EXPECT_EQ(run({"-j8", "-n5", "/d/0"}).threads, 4U);
    fake::threads().room = 1;
    EXPECT_EQ(run({"-j8", "-n20", "/d/0"}).threads, 2U);
}

TEST_F(SumsTest, HashesEachBlockAsManyTimesAsAsked) {
    auto const long_one = bytes_of(2 * Sums::BLOCK_SIZE + 9);
    auto const lines =
        put_files("/d", 3) + line(app::format_hex(wire::sha256(long_one)).view(), "/long");
    put_file("/long", long_one);
    auto const once = run({"-r", "/d", "/long"});
    for (auto const *const threads: {"-j1", "-j4"}) {
        auto const tally = run({"-r", threads, "-n5", "/d", "/long"});
        EXPECT_EQ(console(), lines);
        EXPECT_EQ(tally.bytes, 5 * once.bytes);
        EXPECT_EQ(tally.files, 4U);
        EXPECT_FALSE(tally.has_failed);
    }
}

TEST_F(SumsTest, SaysWhenTheRoundsDiffer) {
    put_file("/a", "abc");
    put_file("/b", bytes_of(1000));
    // The second file's bytes change once both have been hashed, before a round of theirs is again.
    auto starts = 0;
    fake::threads().on_start = [&] {
        starts += 1;
        if (starts == 2) {
            m_memory[Sums::BLOCK_SIZE] ^= 1;
        }
    };
    auto const tally = run({"-j2", "-n4", "/a", "/b"});
    EXPECT_EQ(console(),
              "sha256sum: /b: its rounds gave different sums\n" + line(SUM_OF_ABC, "/a"));
    EXPECT_TRUE(tally.has_failed);
    EXPECT_EQ(tally.files, 1U);
}

TEST_F(SumsTest, TakesADirectoryOnlyWithTheOption) {
    auto _ = put_files("/d", 1);
    put_file("/a", "abc");
    auto const tally = run({"/d", "/a"});
    EXPECT_EQ(console(), "sha256sum: /d is a directory, which takes -r\n" + line(SUM_OF_ABC, "/a"));
    EXPECT_TRUE(tally.has_failed);
}

TEST_F(SumsTest, GoesOnPastWhatItCannotRead) {
    auto _ = put_files("/d", 2);
    put_file("/d/1", "abc");
    fake::files().nodes["/d/0"].opens = Status::AccessDenied;
    auto const text = bytes_of(Sums::BLOCK_SIZE + 10);
    fake::files().nodes["/torn"] = {.bytes = text, .breaks_at = Sums::BLOCK_SIZE + 5};
    auto const tally = run({"-r", "/none", "none", "/torn", "/d"});
    EXPECT_EQ(console(), "sha256sum: reading none failed: NotFound\n"
                         "sha256sum: reading /none failed: NotFound\n"
                         "sha256sum: reading /d/0 failed: AccessDenied\n"
                         "sha256sum: reading /torn failed: PeerClosed\n" +
                             line(SUM_OF_ABC, "/d/1"));
    EXPECT_TRUE(tally.has_failed);
    EXPECT_EQ(tally.files, 1U);

    fake::files().nodes["/d"].ends = Status::PeerClosed;
    EXPECT_EQ(printed({"-r", "/d"}), "sha256sum: reading /d failed: PeerClosed\n"
                                     "sha256sum: reading /d/0 failed: AccessDenied\n" +
                                         line(SUM_OF_ABC, "/d/1"));
}

TEST_F(SumsTest, GoesThroughDirectoriesInDirectories) {
    auto const entry = [](std::string_view const name, DirentType const type) {
        return Dirent{.ino = prot::io::INO_UNKNOWN, .type = type, .name = name};
    };
    fake::files().nodes["/s"] = {
        .pages = fake::Pages{{entry("a", DirentType::File), entry("closed", DirentType::Directory),
                              entry("d", DirentType::Directory), entry("z", DirentType::File)}}};
    fake::files().nodes["/s/closed"] = {.opens = Status::AccessDenied, .pages = fake::Pages{}};
    fake::files().nodes["/s/d"] = {.pages = fake::Pages{{entry("b", DirentType::File)}}};
    put_file("/s/a", "abc");
    put_file("/s/d/b", "");
    put_file("/s/z", "abc");
    EXPECT_EQ(printed({"-r", "/s"}), "sha256sum: reading /s/closed failed: AccessDenied\n" +
                                         line(SUM_OF_ABC, "/s/a") + line(SUM_OF_NOTHING, "/s/d/b") +
                                         line(SUM_OF_ABC, "/s/z"));
}

TEST_F(SumsTest, KeepsOneShortFileOpenAtATime) {
    auto _ = put_files("/d", Sums::FILES_AT_ONCE);
    auto most = usize{0};
    fake::threads().on_start = [&] { most = std::max(most, fake::files().open.size()); };
    EXPECT_EQ(run({"-rj2", "/d"}).threads, 2U);
    // None is left by the time they are hashed, but what the walk holds.
    EXPECT_LE(most, 1U);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace

auto ours::debug_write(char const *const buffer, usize const length) -> Status {
    console().append(buffer, length);
    return Status::Ok;
}
