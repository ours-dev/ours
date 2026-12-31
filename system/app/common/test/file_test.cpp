/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "fake_fsio.hpp"
#include <app/file.hpp>
#include <fsio/fsio.hpp>
#include <gtest/gtest.h>

namespace {
using ours::Status;
using ours::Uandle;

class FileTest: public ::testing::Test {
  protected:
    FileTest() {
        fake::files() = {};
    }

    /// The file "/f", holding |bytes| and moving |step| of them a call, opened.
    static auto open(std::string const &bytes, usize const step = 3) -> Uandle {
        fake::files().nodes["/f"] = {.bytes = bytes, .step = step};
        return fsio::open("/f", prot::io::PERM_READABLE).unwrap();
    }

    static auto bytes_of(std::string_view const text) -> std::span<u8 const> {
        return {reinterpret_cast<u8 const *>(text.data()), text.size()};
    }
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(FileTest, ReadsAFileWholeWhateverEachReadGives) {
    auto out = std::array<u8, 16>{};
    auto const read = app::read_all(open("contents"), out);
    ASSERT_TRUE(read.is_ok());
    EXPECT_EQ(*read, 8U);
    EXPECT_TRUE(std::ranges::equal(std::span{out}.first(8), bytes_of("contents")));
}

TEST_F(FileTest, TellsAFileThatFillsTheBufferFromOneThatDoesNotFit) {
    auto out = std::array<u8, 8>{};
    EXPECT_EQ(*app::read_all(open("contents"), out), 8U);
    EXPECT_EQ(app::read_all(open("contents!"), out).unwrap_err(), Status::BufferTooSmall);
    EXPECT_EQ(*app::read_all(open(""), std::span{out}.first(0)), 0U);
}

TEST_F(FileTest, FillsABlockUnlessTheFileEndsInIt) {
    auto const file = open("contents");
    auto out = std::array<u8, 5>{};
    EXPECT_EQ(*app::read_block(file, out), 5U);
    EXPECT_TRUE(std::ranges::equal(out, bytes_of("conte")));
    EXPECT_EQ(*app::read_block(file, out), 3U);
    EXPECT_TRUE(std::ranges::equal(std::span{out}.first(3), bytes_of("nts")));
    EXPECT_EQ(*app::read_block(file, out), 0U);
}

TEST_F(FileTest, SaysWhyItCannotRead) {
    fake::files().nodes["/f"] = {.opens = Status::AccessDenied};
    auto out = std::array<u8, 8>{};
    auto const file = fsio::open("/f", prot::io::PERM_READABLE).unwrap();
    EXPECT_EQ(app::read_all(file, out).unwrap_err(), Status::AccessDenied);
    EXPECT_EQ(app::read_block(file, out).unwrap_err(), Status::AccessDenied);
    // A block of nothing still asks: it is how a caller hears that there is no such file.
    EXPECT_EQ(app::read_block(file, {}).unwrap_err(), Status::AccessDenied);
}

TEST_F(FileTest, WritesEveryByteWhateverEachWriteTakes) {
    EXPECT_EQ(app::write_all(open(""), bytes_of("contents")), Status::Ok);
    EXPECT_EQ(fake::files().nodes["/f"].bytes, "contents");
    EXPECT_EQ(app::write_all(open("a"), {}), Status::Ok);
    EXPECT_EQ(fake::files().nodes["/f"].bytes, "a");
}

TEST_F(FileTest, WritesMoreThanOneMessageCarries) {
    auto const text = std::string((2 * prot::io::MAX_TRANSFER_SIZE) + 1, 'x');
    EXPECT_EQ(app::write_all(open("", prot::io::MAX_TRANSFER_SIZE), bytes_of(text)), Status::Ok);
    EXPECT_EQ(fake::files().nodes["/f"].bytes, text);
}

TEST_F(FileTest, SaysWhenTheRestDoesNotFit) {
    auto const file = open("");
    fake::files().nodes["/f"].room = 5;
    EXPECT_EQ(app::write_all(file, bytes_of("contents")), Status::NoSpace);
    EXPECT_EQ(fake::files().nodes["/f"].bytes, "conte");
}

TEST_F(FileTest, DoesNotAskForeverOfAServerThatTakesNothing) {
    EXPECT_EQ(app::write_all(open("", 0), bytes_of("contents")), Status::NoSpace);
}

TEST_F(FileTest, ClosesWhatItOpenedOnce) {
    auto const &open = fake::files().open;
    fake::files().nodes["/f"] = {.bytes = "contents"};
    {
        auto file = app::File::open("/f", prot::io::Flags::PermReadBytes).unwrap();
        auto moved = std::move(file);
        EXPECT_EQ(open.size(), 1U);
        auto out = std::array<u8, 8>{};
        EXPECT_EQ(*app::read_block(moved.handle(), out), 8U);

        auto other = app::File::open("/f", prot::io::Flags::PermReadBytes).unwrap();
        other = std::move(moved);
        EXPECT_EQ(other.close(), Status::Ok);
        EXPECT_EQ(open.size(), 1U);
    }
    EXPECT_TRUE(open.empty());
}

TEST_F(FileTest, IsNoDirectory) {
    fake::files().nodes["/d"] = {.pages = fake::Pages{}};
    auto file = app::File::open("/d", prot::io::Flags::PermReadBytes).unwrap();
    EXPECT_EQ(file.close(), Status::NotFile);
}

TEST_F(FileTest, TellsWhatCanBeListed) {
    auto &nodes = fake::files().nodes;
    auto page = std::vector<u8>(prot::io::MAX_BUF);
    nodes["/d"] = {.pages = fake::Pages{}};
    nodes["/closed"] = {.opens = Status::AccessDenied, .pages = fake::Pages{}};
    nodes["/f"] = {.bytes = "contents"};
    EXPECT_TRUE(app::is_directory("/d", page));
    for (auto const *const path: {"/closed", "/f", "/none"}) {
        EXPECT_FALSE(app::is_directory(path, page)) << path;
    }
    EXPECT_TRUE(fake::files().open.empty());
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
