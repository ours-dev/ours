/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <string>
#include <string_view>
#include <vector>

#include "../../common/test/fake_fsio.hpp"
#include "../copy.hpp"
#include <gtest/gtest.h>

namespace {
using dd::Generator;
using dd::Outcome;
using ours::Status;
using Side = dd::Outcome::Side;

class CopyTest: public ::testing::Test {
  protected:
    CopyTest() {
        fake::files() = {};
        fake::files().nodes["/in"] = {.bytes = "0123456789", .step = 3};
    }

    ~CopyTest() override {
        EXPECT_TRUE(fake::files().open.empty()) << "a connection was left open";
    }

    /// Runs dd with |args|, which are right.
    static auto run(std::vector<std::string_view> const &args) -> Outcome {
        auto const request = dd::Request::parse(args).unwrap();
        auto block = std::vector<u8>(request.block_size);
        return dd::copy(request, block);
    }

    static auto contents(std::string_view const path) -> std::string {
        return fake::files().nodes.find(path)->second.bytes;
    }

    static auto exists(std::string_view const path) -> bool {
        return fake::files().nodes.contains(path);
    }

    static auto expect_failure(Outcome const &outcome, Side const side, Status const status)
        -> void {
        ASSERT_TRUE(outcome.failure.is_some());
        EXPECT_EQ(outcome.failure->side, side);
        EXPECT_EQ(outcome.failure->status, status);
    }
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(CopyTest, CopiesAFileToItsEndWhateverTheBlock) {
    for (auto const size: {"bs=1", "bs=4", "bs=5", "bs=10", "bs=11", "bs=1M"}) {
        // Longer than the input: what was there before goes.
        fake::files().nodes["/out"] = {.bytes = "something longer than that"};
        auto const outcome = run({"in=/in", "out=/out", size});
        EXPECT_TRUE(outcome.failure.is_none()) << size;
        EXPECT_EQ(outcome.copied, 10U) << size;
        EXPECT_EQ(contents("/out"), "0123456789") << size;
    }
}

TEST_F(CopyTest, StopsAfterSoManyWholeBlocks) {
    // A read gives 3 bytes at most, and a block is 4 all the same.
    auto const outcome = run({"in=/in", "out=/out", "bs=4", "count=2"});
    EXPECT_EQ(outcome.copied, 8U);
    EXPECT_EQ(contents("/out"), "01234567");
    EXPECT_EQ(run({"in=/in", "out=/out", "bs=4", "count=9"}).copied, 10U);
    EXPECT_EQ(contents("/out"), "0123456789");

    // Nothing is asked past the last block, so what is wrong there does not matter.
    fake::files().nodes["/in"].breaks_at = 8;
    EXPECT_TRUE(run({"in=/in", "out=/out", "bs=4", "count=2"}).failure.is_none());
}

TEST_F(CopyTest, MakesAnEmptyFileOfNothing) {
    fake::files().nodes["/empty"] = {};
    EXPECT_EQ(run({"in=/empty", "out=/out"}).copied, 0U);
    EXPECT_EQ(contents("/out"), "");
    EXPECT_EQ(run({"in=/in", "out=/other", "count=0"}).copied, 0U);
    EXPECT_EQ(contents("/other"), "");
}

TEST_F(CopyTest, WritesMadeUpDataTheSameWhateverTheBlock) {
    EXPECT_EQ(run({"in=lines", "out=/a", "bs=7", "count=512", "seed=3"}).copied, 3584U);
    EXPECT_EQ(run({"in=lines", "out=/b", "bs=512", "count=7", "seed=3"}).copied, 3584U);
    EXPECT_EQ(contents("/a").size(), 3584U);
    EXPECT_EQ(contents("/a"), contents("/b"));
    EXPECT_NE(contents("/a").substr(0, 512), contents("/a").substr(512, 512));
}

TEST_F(CopyTest, DropsWhatItReads) {
    EXPECT_EQ(run({"in=/in", "out=null", "bs=4"}).copied, 10U);
    EXPECT_EQ(run({"in=pattern", "out=null", "bs=1M", "count=3"}).copied, 3U << 20);
    EXPECT_EQ(fake::files().nodes.size(), 1U);
}

TEST_F(CopyTest, LeavesTheOutputAloneWhenItCannotRead) {
    fake::files().nodes["/out"] = {.bytes = "kept"};
    for (auto const count: {"count=0", "count=1"}) {
        auto const outcome = run({"in=/missing", "out=/out", count});
        expect_failure(outcome, Side::Input, Status::NotFound);
        EXPECT_EQ(outcome.copied, 0U);
        EXPECT_EQ(contents("/out"), "kept");
        expect_failure(run({"in=/missing", "out=/new", count}), Side::Input, Status::NotFound);
        EXPECT_FALSE(exists("/new"));
    }
}

TEST_F(CopyTest, KeepsWhatCameBeforeAReadThatFailed) {
    fake::files().nodes["/in"].breaks_at = 9;
    auto const outcome = run({"in=/in", "out=/out", "bs=4"});
    expect_failure(outcome, Side::Input, Status::PeerClosed);
    EXPECT_EQ(outcome.copied, 8U);
    EXPECT_EQ(contents("/out"), "01234567");
}

TEST_F(CopyTest, SaysWhyItCannotWrite) {
    fake::files().nodes["/out"] = {.opens = Status::AccessDenied};
    auto const outcome = run({"in=/in", "out=/out"});
    expect_failure(outcome, Side::Output, Status::AccessDenied);
    EXPECT_EQ(outcome.copied, 0U);
    // Nothing is written there, so only the close can tell.
    expect_failure(run({"in=/in", "out=/out", "count=0"}), Side::Output, Status::AccessDenied);
}

TEST_F(CopyTest, CountsTheWholeBlocksBeforeAFullDevice) {
    fake::files().nodes["/out"] = {.room = 7};
    auto const outcome = run({"in=/in", "out=/out", "bs=3"});
    expect_failure(outcome, Side::Output, Status::NoSpace);
    EXPECT_EQ(outcome.copied, 6U);
    EXPECT_EQ(contents("/out"), "0123456");
}

TEST_F(CopyTest, SaysWhenTheLastOfItIsLostOnClose) {
    fake::files().nodes["/out"] = {.closes = Status::NoSpace};
    auto const outcome = run({"in=/in", "out=/out"});
    expect_failure(outcome, Side::Output, Status::NoSpace);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
