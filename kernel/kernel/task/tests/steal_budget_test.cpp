/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/steal_budget.hpp>

#include <algorithm>
#include <array>

#include <ffl/fixed.hpp>
#include <gtest/gtest.h>

namespace {
using Load = ffl::Fixed<i64, 16>;
using ours::task::find_knob;
using ours::task::Knob;
using ours::task::knob_accepts;
using ours::task::knob_info;
using ours::task::MAX_BATCH;
using ours::task::max_batch_knob;
using ours::task::min_runnable_knob;
using ours::task::NUM_KNOBS;
using ours::task::pull_amount;
using ours::task::PullBudget;

auto threads(i64 const n) -> Load {
    return Load{n};
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without a trailing return type.
TEST(PullAmount, ABusyCpuHandsAnIdleOneItsShareOfTheMean) {
    EXPECT_EQ(pull_amount(threads(0), threads(8), threads(2)), threads(2));
}

TEST(PullAmount, NoMoreThanTheBusiestHasAboveTheMean) {
    EXPECT_EQ(pull_amount(threads(0), threads(4), threads(3)), threads(1));
}

TEST(PullAmount, NothingWhenTheCpuIsAtOrAboveTheMean) {
    EXPECT_EQ(pull_amount(threads(2), threads(5), threads(2)), threads(0));
    EXPECT_EQ(pull_amount(threads(3), threads(5), threads(2)), threads(0));
}

TEST(PullAmount, NothingWhenTheBusiestIsNotAboveTheMean) {
    EXPECT_EQ(pull_amount(threads(0), threads(2), threads(2)), threads(0));
    EXPECT_EQ(pull_amount(threads(0), threads(1), threads(2)), threads(0));
}

TEST(PullAmount, KeepsAFractionOfAThread) {
    auto const mean = threads(3) / 2;
    EXPECT_EQ(pull_amount(threads(0), threads(3), mean), mean);
}

TEST(PullAmount, WorksOnPlainCounts) {
    EXPECT_EQ(pull_amount(0, 8, 2), 2);
    EXPECT_EQ(pull_amount(0, 3, 2), 1);
}

TEST(PullAmount, TheMeanSettlesAnEightThreadMachineInThreeLooks) {
    std::array<i64, 4> loads = {8, 0, 0, 0};
    for (usize looker = 1; looker < loads.size(); ++looker) {
        i64 total = 0;
        for (auto const load: loads) {
            total += load;
        }
        auto const mean = threads(total) / static_cast<i64>(loads.size());
        usize busiest = 0;
        for (usize cpu = 0; cpu < loads.size(); ++cpu) {
            if (cpu != looker && loads[cpu] > loads[busiest]) {
                busiest = cpu;
            }
        }
        auto const amount = pull_amount(threads(loads[looker]), threads(loads[busiest]), mean);
        auto const moved = static_cast<i64>(amount.floor());
        loads[busiest] -= moved;
        loads[looker] += moved;
    }
    EXPECT_EQ(loads, (std::array<i64, 4>{2, 2, 2, 2}));
}

TEST(PullBudget, TheFirstThreadIsTakenWhateverItWeighs) {
    PullBudget<Load> budget{threads(1) / 2, 4, true};
    EXPECT_TRUE(budget.offer(threads(3)));
    EXPECT_EQ(budget.taken(), 1u);
    EXPECT_TRUE(budget.done());
}

TEST(PullBudget, LaterThreadsMustFitWhatIsLeft) {
    PullBudget<Load> budget{threads(5) / 2, 4, true};
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_FALSE(budget.done());
    EXPECT_FALSE(budget.offer(threads(1)));
    EXPECT_EQ(budget.taken(), 2u);
}

TEST(PullBudget, AHeavyThreadIsSkippedAndALightOneBehindItTaken) {
    PullBudget<Load> budget{threads(2), 4, true};
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_FALSE(budget.offer(threads(3)));
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.done());
}

TEST(PullBudget, StopsAtTheBatch) {
    PullBudget<Load> budget{threads(100), 3, true};
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.done());
    EXPECT_FALSE(budget.offer(threads(1)));
    EXPECT_EQ(budget.taken(), 3u);
}

TEST(PullBudget, IsNotDoneOneThreadBeforeTheBatchIsFull) {
    PullBudget<Load> budget{threads(100), 3, true};
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_FALSE(budget.done());
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.done());
}

TEST(PullBudget, TakesTheFirstThreadEvenWhenNothingIsToBeMoved) {
    PullBudget<Load> budget{threads(0), 4, true};
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_FALSE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.done());
}

TEST(PullBudget, ABatchOfNoneIsABatchOfOne) {
    PullBudget<Load> budget{threads(100), 0, true};
    EXPECT_TRUE(budget.offer(threads(1)));
    EXPECT_FALSE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.done());
}

TEST(Knob, EveryKnobHasAUniqueNameThatFindsIt) {
    for (usize i = 0; i < NUM_KNOBS; ++i) {
        auto const knob = static_cast<Knob>(i);
        auto const name = knob_info(knob).name;
        EXPECT_FALSE(name.empty());
        Knob found = Knob::Enabled;
        ASSERT_TRUE(find_knob(name, found)) << name;
        EXPECT_EQ(found, knob) << name;
    }
}

TEST(Knob, TheTableSaysWhatEachKnobIs) {
    struct Row {
        Knob knob;
        char const *name;
        usize default_value;
        usize lowest;
        usize highest;
    };
    std::array<Row, 6> const rows = {{
        {Knob::Enabled, "enabled", 1, 0, 1},
        {Knob::MinRunnableSameNode, "min-runnable-same-node", 2, 2, 1024},
        {Knob::MinRunnableOtherNode, "min-runnable-other-node", 3, 2, 1024},
        {Knob::MaxBatchSameNode, "max-batch-same-node", 4, 1, 8},
        {Knob::MaxBatchOtherNode, "max-batch-other-node", 4, 1, 8},
        {Knob::BalancePeriodMs, "balance-period-ms", 32, 0, 10000},
    }};
    ASSERT_EQ(rows.size(), NUM_KNOBS);
    for (auto const &row: rows) {
        auto const info = knob_info(row.knob);
        EXPECT_EQ(info.name, row.name);
        EXPECT_EQ(info.default_value, row.default_value) << row.name;
        EXPECT_EQ(info.lowest, row.lowest) << row.name;
        EXPECT_EQ(info.highest, row.highest) << row.name;
    }
    EXPECT_EQ(MAX_BATCH, 8u);
}

TEST(Knob, ANameMustMatchWholeToFindAKnob) {
    Knob found = Knob::Enabled;
    EXPECT_FALSE(find_knob("enabledx", found));
    EXPECT_FALSE(find_knob("max-batch-same-nod", found));
    EXPECT_FALSE(find_knob("max-batch-same-node ", found));
    EXPECT_FALSE(find_knob("Enabled", found));
}

TEST(Knob, ANonKnobHasNothingInItsRange) {
    auto const nothing = static_cast<Knob>(NUM_KNOBS + 2);
    for (usize value: {usize{0}, usize{1}, usize{4}, usize{1024}}) {
        EXPECT_FALSE(knob_accepts(nothing, value)) << value;
    }
}

TEST(Knob, ANameThatIsNotAKnobFindsNothing) {
    Knob found = Knob::MaxBatchOtherNode;
    EXPECT_FALSE(find_knob("max-batch", found));
    EXPECT_FALSE(find_knob("", found));
    EXPECT_EQ(found, Knob::MaxBatchOtherNode);
}

TEST(Knob, EveryDefaultIsAValueTheKnobAccepts) {
    for (usize i = 0; i < NUM_KNOBS; ++i) {
        auto const knob = static_cast<Knob>(i);
        EXPECT_TRUE(knob_accepts(knob, knob_info(knob).default_value));
    }
}

TEST(Knob, ARangeIncludesBothEndsAndNothingBeyond) {
    for (usize i = 0; i < NUM_KNOBS; ++i) {
        auto const knob = static_cast<Knob>(i);
        auto const info = knob_info(knob);
        EXPECT_TRUE(knob_accepts(knob, info.lowest));
        EXPECT_TRUE(knob_accepts(knob, info.highest));
        EXPECT_FALSE(knob_accepts(knob, info.highest + 1));
        if (info.lowest > 0) {
            EXPECT_FALSE(knob_accepts(knob, info.lowest - 1));
        }
    }
}

TEST(Knob, DomainPolaritySelectsIntraNodeOrCrossNodeKnobs) {
    EXPECT_EQ(min_runnable_knob(false), Knob::MinRunnableSameNode);
    EXPECT_EQ(min_runnable_knob(true), Knob::MinRunnableOtherNode);
    EXPECT_EQ(max_batch_knob(false), Knob::MaxBatchSameNode);
    EXPECT_EQ(max_batch_knob(true), Knob::MaxBatchOtherNode);
}

TEST(PullBudget, BusyCpusEvenOutToWithinOneThreadFromEveryStart) {
    constexpr i64 MOST = 12;
    for (i64 code = 0; code < MOST * MOST * MOST * MOST; ++code) {
        std::array<i64, 4> loads{};
        i64 rest = code;
        i64 total = 0;
        for (auto &load: loads) {
            load = 1 + rest % MOST;
            rest /= MOST;
            total += load;
        }
        auto const mean = threads(total) / static_cast<i64>(loads.size());
        auto moved = true;
        for (usize round = 0; moved; ++round) {
            ASSERT_LT(round, static_cast<usize>(total));
            moved = false;
            for (usize looker = 0; looker < loads.size(); ++looker) {
                usize busiest = 0;
                for (usize cpu = 1; cpu < loads.size(); ++cpu) {
                    if (loads[cpu] > loads[busiest]) {
                        busiest = cpu;
                    }
                }
                auto const here = threads(loads[looker]);
                auto const there = threads(loads[busiest]);
                PullBudget<Load> budget{pull_amount(here, there, mean), 4, false,
                                        here < there ? there - here : Load{}};
                while (budget.offer(threads(1))) {
                    loads[busiest] -= 1;
                    loads[looker] += 1;
                    moved = true;
                }
            }
        }
        auto const [least, most] = std::ranges::minmax(loads);
        ASSERT_LE(most - least, 1);
    }
}
// NOLINTEND(modernize-use-trailing-return-type)

} // namespace
