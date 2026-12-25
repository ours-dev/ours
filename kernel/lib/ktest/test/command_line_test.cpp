/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The `ktest` command line's rules, each with the console line its refusal
// prints. The booted command prints exactly refusal() after `ktest: ERROR `,
// so these texts are the host's contract that `./ours ktest` reads.
#include <ktest/command_line.hpp>

#include <initializer_list>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace {

/// One checker for the suite, as the command keeps one: every case also
/// shows that an answer does not leak into the next line.
ktest::CommandLine LINE;

auto plan(std::initializer_list<std::string_view> const words)
    -> ustl::Option<ktest::Request const &> {
    static std::vector<std::string_view> held;
    held.assign(words);
    return LINE.plan(held);
}

auto refusal_of(std::initializer_list<std::string_view> const words) -> std::string_view {
    auto const request = plan(words);
    EXPECT_TRUE(request.is_none());
    return LINE.refusal();
}

TEST(KtestCommandLine, ABareLineRunsEveryTestOnce) {
    auto const request = plan({});
    ASSERT_TRUE(request.is_some());
    EXPECT_EQ(request->selection, ktest::Selection::Live);
    EXPECT_TRUE(request->filter.empty());
    EXPECT_FALSE(request->plan.shuffle);
    EXPECT_EQ(request->plan.repeat, usize{1});
    EXPECT_EQ(request->plan.shard.n, usize{1});
    EXPECT_TRUE(request->plan.options.entries().empty());
}

TEST(KtestCommandLine, AFilterSelectionRunsWhatMatchesAndKeepsTheTestsWords) {
    auto const request = plan({"sel=Ktest.*", "rounds=4", "big"});
    ASSERT_TRUE(request.is_some());
    EXPECT_EQ(request->selection, ktest::Selection::Live);
    EXPECT_EQ(request->filter, "Ktest.*");
    auto const &options = request->plan.options;
    EXPECT_EQ(options.get("rounds"), "4");
    EXPECT_TRUE(options.has("big"));
    EXPECT_FALSE(options.has("sel"));
}

TEST(KtestCommandLine, TheRunnersWordsSetThePlanAndReachTheTests) {
    auto const request = plan({"sel=all", "shuffle=0x10", "repeat=2", "shard=1/3"});
    ASSERT_TRUE(request.is_some());
    EXPECT_TRUE(request->filter.empty());
    auto const &run = request->plan;
    EXPECT_TRUE(run.shuffle);
    EXPECT_EQ(run.seed, u64{16});
    EXPECT_EQ(run.repeat, usize{2});
    EXPECT_EQ(run.shard.m, usize{1});
    EXPECT_EQ(run.shard.n, usize{3});
    ASSERT_EQ(run.options.entries().size(), usize{3});
    EXPECT_EQ(run.options.get("shuffle"), "0x10");
    EXPECT_EQ(run.options.get("repeat"), "2");
    EXPECT_EQ(run.options.get("shard"), "1/3");
}

TEST(KtestCommandLine, ABareShuffleUsesTheFixedSeed) {
    auto const request = plan({"shuffle"});
    ASSERT_TRUE(request.is_some());
    EXPECT_TRUE(request->plan.shuffle);
    EXPECT_EQ(request->plan.seed, ktest::DEFAULT_SHUFFLE_SEED);
}

TEST(KtestCommandLine, TheListSelectionsTakeNoOtherWord) {
    for (auto const word: {std::string_view{"sel=list"}, std::string_view{"sel=?"}}) {
        auto const request = plan({word});
        ASSERT_TRUE(request.is_some());
        EXPECT_EQ(request->selection, ktest::Selection::List);
    }
    EXPECT_EQ(refusal_of({"sel=list", "rounds=4"}), "ktest sel=list takes no options");
}

TEST(KtestCommandLine, TheDeathSelectionTakesOnlyItsFilter) {
    auto const bare = plan({"sel=death"});
    ASSERT_TRUE(bare.is_some());
    EXPECT_EQ(bare->selection, ktest::Selection::Death);
    EXPECT_TRUE(bare->filter.empty());

    auto const filtered = plan({"sel=death", "filter=KtestDeath.*"});
    ASSERT_TRUE(filtered.is_some());
    EXPECT_EQ(filtered->filter, "KtestDeath.*");

    EXPECT_EQ(refusal_of({"sel=death", "rounds=4"}), "usage: ktest sel=death [filter=<glob>]");
}

TEST(KtestCommandLine, TheRunnersWordsNeedTheAllSelection) {
    for (auto const word: {std::string_view{"shuffle"}, std::string_view{"repeat=2"},
                           std::string_view{"shard=0/2"}}) {
        EXPECT_EQ(refusal_of({"sel=Ktest.*", word}),
                  "shuffle, repeat and shard need \"ktest sel=all\"");
    }
    EXPECT_EQ(refusal_of({"sel=death", "repeat=2"}),
              "shuffle, repeat and shard need \"ktest sel=all\"");
}

TEST(KtestCommandLine, BadRunnerValuesNameTheirWord) {
    EXPECT_EQ(refusal_of({"repeat=0"}), "repeat is not a count of at least 1: \"0\"");
    EXPECT_EQ(refusal_of({"shard=3/2"}), "shard is not M/N with 0 <= M < N: \"3/2\"");
    EXPECT_EQ(refusal_of({"shuffle=0xzz"}), "shuffle seed is not a number: \"0xzz\"");
    EXPECT_EQ(refusal_of({"repeat=many"}), "repeat is not a count of at least 1: \"many\"");
}

TEST(KtestCommandLine, AMalformedWordIsAUsageError) {
    EXPECT_EQ(refusal_of({"=4"}),
              "usage: ktest sel=<all|list|?|death|<filter>> [filter=<glob>] [name=value ...]");
}

TEST(KtestCommandLine, TheOptionBoundCountsTheWordsBesidesTheSelection) {
    // sel= and 14 options: the console's full line, accepted.
    auto const full = plan({"sel=all", "a1", "a2", "a3", "a4", "a5", "a6", "a7", "a8", "a9", "a10",
                            "a11", "a12", "a13", "a14"});
    ASSERT_TRUE(full.is_some());
    EXPECT_EQ(full->plan.options.entries().size(), ktest::MAX_RUN_OPTIONS);

    EXPECT_EQ(refusal_of({"a1", "a2", "a3", "a4", "a5", "a6", "a7", "a8", "a9", "a10", "a11", "a12",
                          "a13", "a14", "a15"}),
              "at most 14 options, got 15");
}

TEST(KtestCommandLine, ARefusalDoesNotLeakIntoTheNextLine) {
    EXPECT_TRUE(plan({"repeat=0"}).is_none());
    auto const request = plan({"sel=Ktest.*"});
    ASSERT_TRUE(request.is_some());
    EXPECT_EQ(request->plan.repeat, usize{1});
    EXPECT_EQ(request->filter, "Ktest.*");
}

} // namespace
