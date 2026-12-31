/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <array>
#include <string>
#include <string_view>

#include "fake_fsio.hpp"
#include <app/stream.hpp>
#include <gtest/gtest.h>

namespace {
using app::Failure;
using app::Input;
using app::Output;
using ours::Status;

class StreamTest: public ::testing::Test {
  protected:
    StreamTest() {
        fake::files() = {};
    }

    ~StreamTest() override {
        EXPECT_TRUE(fake::files().open.empty()) << "a connection was left open";
    }

    static auto bytes_of(std::string_view const text) -> std::span<u8 const> {
        return {reinterpret_cast<u8 const *>(text.data()), text.size()};
    }

    /// The line a program prints of |failure|, without its own name.
    static auto line_of(Failure const &failure) -> std::string {
        return std::string{failure.doing} + " " + std::string{failure.what} +
               " failed: " + std::string{failure.why};
    }

    app::Path m_path = app::Path::parse("/f").unwrap();
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(StreamTest, ReadsOnFromWhereItWas) {
    fake::files().nodes["/f"] = {.bytes = "contents", .step = 3};
    auto input = Input{m_path};
    auto memory = std::array<u8, 5>{};
    EXPECT_TRUE(std::ranges::equal(input.read(memory).unwrap(), bytes_of("conte")));
    EXPECT_TRUE(std::ranges::equal(input.read(memory).unwrap(), bytes_of("nts")));
    EXPECT_TRUE(input.read(memory).unwrap().empty());
    EXPECT_EQ(input.size(), 8U);
}

TEST_F(StreamTest, SaysWhatItCannotRead) {
    auto input = Input{m_path};
    auto memory = std::array<u8, 5>{};
    EXPECT_EQ(line_of(input.read(memory).unwrap_err()), "reading /f failed: NotFound");
    EXPECT_EQ(input.size(), 0U);
}

TEST_F(StreamTest, EmptiesTheFileWithTheFirstWrite) {
    fake::files().nodes["/f"] = {.bytes = "something that was there"};
    auto output = Output{m_path};
    EXPECT_EQ(fake::files().opened, 0U);
    EXPECT_TRUE(output.write(bytes_of("con")).is_none());
    EXPECT_TRUE(output.write(bytes_of("tents")).is_none());
    EXPECT_TRUE(output.finish().is_none());
    EXPECT_EQ(fake::files().nodes["/f"].bytes, "contents");
    EXPECT_EQ(output.size(), 8U);
}

TEST_F(StreamTest, MakesAnEmptyFileOfNoWrites) {
    auto output = Output{m_path};
    EXPECT_TRUE(output.finish().is_none());
    EXPECT_TRUE(fake::files().nodes.contains("/f"));
}

TEST_F(StreamTest, SaysWhatItCannotWrite) {
    fake::files().nodes["/f"] = {.room = 2};
    auto full = Output{m_path};
    EXPECT_EQ(line_of(*full.write(bytes_of("contents"))), "writing /f failed: NoSpace");
    EXPECT_EQ(full.size(), 0U);
    EXPECT_EQ(full.finish().is_some(), false);

    fake::files().nodes["/f"] = {.closes = Status::NoSpace};
    auto late = Output{m_path};
    EXPECT_TRUE(late.write(bytes_of("contents")).is_none());
    EXPECT_EQ(line_of(*late.finish()), "writing /f failed: NoSpace");
}

TEST_F(StreamTest, SaysThatThereIsNoMemory) {
    EXPECT_EQ(line_of(Failure::getting_memory(Status::NoMemory)),
              "getting memory failed: NoMemory");
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
