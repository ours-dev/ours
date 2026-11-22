/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ktest/options.hpp>

#include <string>

#include "host_shim.hpp"
// host_shim.hpp brings in ktest.hpp, which defines the bare assertion names
// gtest.h redefines on arrival; the TEST cases here are gtest's.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmacro-redefined"
#include <gtest/gtest.h>
#pragma clang diagnostic pop

namespace {

TEST(KtestOptions, ReadsNamesAndValuesInOrder) {
    auto options = ktest::TestOptions{};
    ASSERT_TRUE(options.add("rounds", "256"));
    ASSERT_TRUE(options.add("big", ""));
    EXPECT_TRUE(options.has("rounds"));
    EXPECT_TRUE(options.has("big"));
    EXPECT_FALSE(options.has("absent"));
    EXPECT_EQ(options.get("rounds"), "256");
    EXPECT_TRUE(options.get("big").empty());
    EXPECT_EQ(options.get("absent", "fallback"), "fallback");
    ASSERT_EQ(options.entries().size(), usize{2});
    EXPECT_EQ(options.entries()[0].name, "rounds");
    EXPECT_EQ(options.entries()[1].name, "big");
}

TEST(KtestOptions, AnswersTheFirstOfARepeatedName) {
    auto options = ktest::TestOptions{};
    ASSERT_TRUE(options.add("rounds", "16"));
    ASSERT_TRUE(options.add("rounds", "256"));
    EXPECT_EQ(options.get("rounds"), "16");
}

TEST(KtestOptions, AFullTableRefusesTheNextWord) {
    auto options = ktest::TestOptions{};
    for (auto i = usize{0}; i < ktest::MAX_RUN_OPTIONS; ++i) {
        EXPECT_TRUE(options.add("word", "value"));
    }
    EXPECT_FALSE(options.add("one-more", "value"));
    EXPECT_EQ(options.entries().size(), ktest::MAX_RUN_OPTIONS);
}

TEST(KtestOptions, ParsesNumbersAndReportsWhatIsNotOne) {
    auto options = ktest::TestOptions{};
    ASSERT_TRUE(options.add("rounds", "256"));
    ASSERT_TRUE(options.add("empty", ""));
    ASSERT_TRUE(options.add("word", "many"));
    FAILURES.clear();
    auto const errors_before = FRAMEWORK_ERRORS;

    EXPECT_EQ(options.get_usize("rounds", usize{7}), usize{256});
    EXPECT_EQ(options.get_usize("absent", usize{7}), usize{7});
    EXPECT_EQ(FRAMEWORK_ERRORS, errors_before);

    // A value that is not a number falls back, and says which shape it saw.
    EXPECT_EQ(options.get_usize("empty", usize{7}), usize{7});
    EXPECT_EQ(options.get_usize("word", usize{7}), usize{7});
    ASSERT_EQ(FAILURES.size(), usize{2});
    EXPECT_EQ(FAILURES[0], "framework: option \"empty\" needs a number");
    EXPECT_EQ(FAILURES[1], "framework: option \"word\" is not a number: \"many\"");
    // Put back: the suite's other cases assert a well-behaved case causes
    // no framework error.
    FRAMEWORK_ERRORS = errors_before;
    FAILURES.clear();
}

} // namespace
