/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <array>
#include <string>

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

TEST_F(FileTest, SaysWhyItCannotRead) {
    fake::files().nodes["/f"] = {.opens = Status::AccessDenied};
    auto out = std::array<u8, 8>{};
    EXPECT_EQ(app::read_all(fsio::open("/f", prot::io::PERM_READABLE).unwrap(), out).unwrap_err(),
              Status::AccessDenied);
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
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
