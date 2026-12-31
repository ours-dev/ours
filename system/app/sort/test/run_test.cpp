/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/debug.hpp>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "../../common/test/fake_fsio.hpp"
#include "../../common/test/host_threads.hpp"
#include "../run.hpp"
#include <gtest/gtest.h>

namespace {
using ours::Status;
using sort::Outcome;
using sort::Request;
using Args = std::vector<std::string_view>;

/// Everything written to the console.
auto console() -> std::string & {
    static auto CONSOLE = std::string{};
    return CONSOLE;
}

class RunTest: public ::testing::Test {
  protected:
    static constexpr auto MAX_SIZE = usize{8} << 20;

    RunTest() {
        fake::files() = {};
        fake::threads() = {};
        console().clear();
    }

    ~RunTest() override {
        EXPECT_TRUE(fake::files().open.empty()) << "a connection was left open";
    }

    static auto put_file(std::string const &path, std::string const &bytes) -> void {
        fake::files().nodes[path] = {.bytes = bytes};
    }

    static auto contents(std::string_view const path) -> std::string const & {
        return fake::files().nodes.find(path)->second.bytes;
    }

    /// Runs sort with |args|, which are right.
    static auto run(Args const &args, usize const max_size = MAX_SIZE) -> Outcome {
        return sort::run(Request::parse(args).unwrap(), max_size, ours::Uandle::Invalid);
    }

    /// Runs sort with |args|, which has it fail with /out as it was, and says why.
    static auto failure_of(Args const &args, usize const max_size = MAX_SIZE) -> std::string {
        put_file("/out", "kept");
        auto const outcome = run(args, max_size);
        EXPECT_EQ(contents("/out"), "kept");
        return line_of(outcome);
    }

    static auto line_of(Outcome const &outcome) -> std::string {
        if (outcome.failure.is_none()) {
            return {};
        }
        auto const &[doing, what, why] = *outcome.failure;
        return std::string{doing} + " " + std::string{what} + " failed: " + std::string{why};
    }
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(RunTest, WritesTheLinesInOrder) {
    put_file("/in", "b\nc\na");
    put_file("/out", "something that was there");
    auto const outcome = run({"/in", "/out"});
    EXPECT_EQ(line_of(outcome), "");
    EXPECT_EQ(contents("/out"), "a\nb\nc\n");
    EXPECT_EQ(outcome.bytes, 5U);
    EXPECT_EQ(outcome.lines, 3U);
    EXPECT_EQ(outcome.kept, 3U);
    EXPECT_EQ(outcome.threads, 1U);
    EXPECT_EQ(console(), "");
}

TEST_F(RunTest, WritesAsItIsAsked) {
    put_file("/in", "9\n10\n9\n-1\n");
    for (auto const &[options, want]:
         std::vector<std::pair<std::string_view, std::string_view>>{{"-j1", "-1\n10\n9\n9\n"},
                                                                    {"-r", "9\n9\n10\n-1\n"},
                                                                    {"-u", "-1\n10\n9\n"},
                                                                    {"-n", "-1\n9\n9\n10\n"},
                                                                    {"-nru", "10\n9\n-1\n"}}) {
        auto const outcome = run({options, "/in", "/out"});
        EXPECT_EQ(contents("/out"), want) << options;
        EXPECT_EQ(outcome.lines, 4U);
        EXPECT_EQ(outcome.kept, static_cast<usize>(std::ranges::count(want, '\n')));
    }
}

TEST_F(RunTest, MakesAnEmptyFileOfAnEmptyOne) {
    put_file("/in", "");
    EXPECT_EQ(line_of(run({"/in", "/out"})), "");
    EXPECT_EQ(contents("/out"), "");
}

TEST_F(RunTest, SortsAFileIntoItself) {
    put_file("/in", "b\na\n");
    EXPECT_EQ(line_of(run({"/in", "/in"})), "");
    EXPECT_EQ(contents("/in"), "a\nb\n");
}

TEST_F(RunTest, WritesTheSameOnAnyNumberOfThreads) {
    // More than a block of output, with lines across its end and one longer than it.
    auto text = std::string{};
    for (auto number = usize{0}; number < 40'000; ++number) {
        text += std::to_string(number * 7919 % 40'009) + " and its line\n";
    }
    text += std::string(600'000, '5') + "\n";
    put_file("/in", text);
    EXPECT_EQ(line_of(run({"/in", "/out"})), "");
    auto const want = contents("/out");
    EXPECT_EQ(want.size(), text.size());
    for (auto const threads: {"-j2", "-j3", "-j16"}) {
        EXPECT_GT(run({threads, "/in", "/out"}).threads, 1U);
        EXPECT_TRUE(contents("/out") == want) << threads;
    }
    fake::threads().room = 0;
    EXPECT_EQ(run({"-j16", "/in", "/out"}).threads, 1U);
    EXPECT_TRUE(contents("/out") == want);
}

TEST_F(RunTest, PrintsTheLinesWithoutAnOutput) {
    put_file("/in", "b\n\ta tab\n" + std::string(1025, 'c') + "\n" + std::string(1024, 'd') + "\n");
    auto const outcome = run({"/in"});
    EXPECT_EQ(line_of(outcome), "");
    EXPECT_EQ(outcome.kept, 4U);
    EXPECT_EQ(console(),
              "\ta tab\nb\n" + std::string(1024, 'c') + "...\n" + std::string(1024, 'd') + "\n");
}

TEST_F(RunTest, CountsTheLinesATerminalWouldObey) {
    put_file("/in", "\x1B[2J\nb\n\x01\n");
    auto _ = run({"/in"});
    EXPECT_EQ(console(), "b\nsort: binary lines, not shown: 2\n");
}

TEST_F(RunTest, LeavesTheOutputAloneWhenItCannotRead) {
    EXPECT_EQ(failure_of({"/none", "/out"}), "reading /none failed: NotFound");
    fake::files().nodes["/dir"] = {.pages = fake::Pages{}};
    EXPECT_EQ(failure_of({"/dir", "/out"}), "reading /dir failed: NotFile");
    fake::files().nodes["/in"] = {.bytes = "b\na\n", .step = 2, .breaks_at = 2};
    EXPECT_EQ(failure_of({"/in", "/out"}), "reading /in failed: PeerClosed");
}

TEST_F(RunTest, TakesAFileOfAllItHasRoomFor) {
    put_file("/in", "b\na");
    EXPECT_EQ(failure_of({"/in", "/out"}, 2),
              "reading /in failed: it is too large to sort in memory");
    EXPECT_EQ(line_of(run({"/in", "/out"}, 3)), "");
    EXPECT_EQ(contents("/out"), "a\nb\n");
}

TEST_F(RunTest, SaysWhyItCannotWrite) {
    put_file("/in", "b\na\n");
    fake::files().nodes["/out"] = {.room = 3};
    auto const outcome = run({"/in", "/out"});
    EXPECT_EQ(line_of(outcome), "writing /out failed: NoSpace");
    EXPECT_EQ(outcome.kept, 2U);
    fake::files().nodes["/out"] = {.opens = Status::AccessDenied};
    EXPECT_EQ(line_of(run({"/in", "/out"})), "writing /out failed: AccessDenied");
    fake::files().nodes["/out"] = {.closes = Status::NoSpace};
    EXPECT_EQ(line_of(run({"/in", "/out"})), "writing /out failed: NoSpace");

    // A whole block of output, which leaves nothing for the end to fail at.
    put_file("/in", std::string((usize{256} << 10) - 1, 'a') + "\n");
    fake::files().nodes["/out"] = {.room = 1000};
    EXPECT_EQ(line_of(run({"/in", "/out"})), "writing /out failed: NoSpace");
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace

auto ours::debug_write(char const *const text, usize const size) -> Status {
    console().append(text, size);
    return Status::Ok;
}
