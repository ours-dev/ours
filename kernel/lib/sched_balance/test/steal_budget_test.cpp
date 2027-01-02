/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <array>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

#include <ffl/fixed.hpp>
#include <gtest/gtest.h>
#include <sched_balance/steal_budget.hpp>

namespace {
using Load = ffl::Fixed<i64, 16>;
using sched_balance::find_knob;
using sched_balance::Knob;
using sched_balance::knob_accepts;
using sched_balance::knob_info;
using sched_balance::MAX_BATCH;
using sched_balance::max_batch_knob;
using sched_balance::min_runnable_knob;
using sched_balance::NUM_KNOBS;
using sched_balance::pull_amount;
using sched_balance::PullBudget;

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

TEST(PullBudget, ABusyCpuTakesAHeavyThreadThatClosesMostOfTheGap) {
    // Two threads of nine beside one of one: the taker is short of the mean by less than a thread.
    PullBudget<Load> budget{pull_amount(threads(1), threads(18), threads(19) / 2), 4, false,
                            threads(17)};
    EXPECT_TRUE(budget.offer(threads(9)));
    EXPECT_FALSE(budget.offer(threads(1)));
    EXPECT_TRUE(budget.done());
}

TEST(PullBudget, ABusyCpuTakesAThreadOnlyForAGapAQuarterLargerThanIt) {
    auto const takes = [](Load const &thread, Load const &gap) {
        PullBudget<Load> budget{Load{}, 4, false, gap};
        return budget.offer(thread);
    };
    EXPECT_TRUE(takes(threads(4), threads(5)));
    EXPECT_FALSE(takes(threads(4), threads(5) - Load::epsilon()));
    // As heavy as the gap: the move would only swap which of the two CPUs is the busier.
    EXPECT_FALSE(takes(threads(4), threads(4)));
}

TEST(PullBudget, ALightThreadThatComesAndGoesMovesNoneOfThreeEqualOnes) {
    // Two threads beside one, and with the two a thread of a fifth of their weight, awake.
    auto const visitor = threads(1) / 5;
    auto const here = threads(1);
    auto const there = threads(2) + visitor;
    PullBudget<Load> budget{pull_amount(here, there, (here + there) / 2), 4, false, there - here};
    EXPECT_FALSE(budget.offer(threads(1)));
}

/// CPUs that are never idle, each a list of the weights of its threads.
class BusyCpus {
  public:
    using Cpu = std::vector<i64>;

    explicit BusyCpus(std::vector<Cpu> cpus) : m_cpus(std::move(cpus)) {}

    [[nodiscard]]
    auto size() const -> usize {
        return m_cpus.size();
    }

    [[nodiscard]]
    auto load(usize const cpu) const -> i64 {
        return std::accumulate(m_cpus[cpu].begin(), m_cpus[cpu].end(), i64{0});
    }

    [[nodiscard]]
    auto lightest(usize const cpu) const -> i64 {
        return std::ranges::min(m_cpus[cpu]);
    }

    [[nodiscard]]
    auto sum_of_squares() const -> i64 {
        i64 sum = 0;
        for (usize cpu = 0; cpu < size(); ++cpu) {
            sum += load(cpu) * load(cpu);
        }
        return sum;
    }

    /// The CPU |looker| would take from: the busiest of the others with a thread that waits.
    [[nodiscard]]
    auto victim_of(usize const looker) const -> std::optional<usize> {
        std::optional<usize> busiest;
        for (usize cpu = 0; cpu < size(); ++cpu) {
            if (cpu != looker && m_cpus[cpu].size() >= 2 &&
                (!busiest || load(*busiest) < load(cpu))) {
                busiest = cpu;
            }
        }
        return busiest;
    }

    /// One look by |looker| while the |turn|-th thread of the victim runs and the others wait.
    /// True if it took any.
    auto look(usize const looker, usize const turn) -> bool {
        auto const victim = victim_of(looker);
        if (!victim) {
            return false;
        }
        i64 total = 0;
        for (usize cpu = 0; cpu < size(); ++cpu) {
            total += load(cpu);
        }
        auto const here = threads(load(looker));
        auto const there = threads(load(*victim));
        auto const mean = threads(total) / static_cast<i64>(size());
        PullBudget<Load> budget{pull_amount(here, there, mean), 4, false,
                                here < there ? there - here : Load{}};

        auto const running = turn % m_cpus[*victim].size();
        Cpu left;
        for (usize i = 0; i < m_cpus[*victim].size(); ++i) {
            auto const weight = m_cpus[*victim][i];
            auto const taken = i != running && budget.offer(threads(weight));
            (taken ? m_cpus[looker] : left).push_back(weight);
        }
        m_cpus[*victim] = std::move(left);
        return budget.taken() > 0;
    }

  private:
    std::vector<Cpu> m_cpus;
};

/// Every way for a CPU to hold one to three threads of a light, a middling and a heavy weight.
auto every_busy_cpu() -> std::vector<BusyCpus::Cpu> {
    constexpr std::array<i64, 3> WEIGHTS = {1, 3, 10};
    std::vector<BusyCpus::Cpu> cpus;
    for (auto const first: WEIGHTS) {
        cpus.push_back({first});
        for (auto const second: WEIGHTS) {
            if (second < first) {
                continue;
            }
            cpus.push_back({first, second});
            for (auto const third: WEIGHTS) {
                if (third >= second) {
                    cpus.push_back({first, second, third});
                }
            }
        }
    }
    return cpus;
}

TEST(PullBudget, UnequalThreadsEvenOutToAQuarterOverTheLightestOfTheBusiestCpu) {
    constexpr usize MOST_THREADS = 9;
    auto const choices = every_busy_cpu();
    for (auto const &a: choices) {
        for (auto const &b: choices) {
            for (auto const &c: choices) {
                BusyCpus cpus{{a, b, c}};
                auto moved = true;
                while (moved) {
                    moved = false;
                    for (usize looker = 0; looker < cpus.size(); ++looker) {
                        for (usize turn = 0; turn < MOST_THREADS; ++turn) {
                            auto const before = cpus.sum_of_squares();
                            if (cpus.look(looker, turn)) {
                                moved = true;
                                // Falls with every take, so no split comes back and this ends.
                                ASSERT_LT(cpus.sum_of_squares(), before);
                            }
                        }
                    }
                }
                for (usize looker = 0; looker < cpus.size(); ++looker) {
                    if (auto const victim = cpus.victim_of(looker)) {
                        auto const gap = cpus.load(*victim) - cpus.load(looker);
                        ASSERT_LT(4 * gap, 5 * cpus.lightest(*victim));
                    }
                }
            }
        }
    }
}
// NOLINTEND(modernize-use-trailing-return-type)

} // namespace
