/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "../shell_jobs.hpp"
#include <fake_kernel.hpp>
#include <gtest/gtest.h>

namespace {
using ours::Status;
using ours::Uandle;
using shell::Command;
using shell::JobTable;

using Words = std::vector<std::string_view>;
using Lines = std::vector<std::string>;

/// What |words| say: "bg" or "fg" and the arguments, or "refused".
auto parsed(Words words) -> Words {
    auto const command = Command::parse(words);
    if (command.is_none()) {
        return {"refused"};
    }
    auto said = Words{"fg"};
    if (command->in_background) {
        said = {"bg"};
    }
    said.insert(said.end(), command->args.begin(), command->args.end());
    return said;
}

class JobTableTest: public ::testing::Test {
  protected:
    JobTableTest() {
        fake::kernel().reset();
    }

    /// A process started by "dd |argument|", on the table.
    auto start(std::string_view const argument) -> Uandle {
        EXPECT_TRUE(m_jobs.make_room());
        auto const process = fake::kernel().make_process();
        auto const args = std::array{std::string_view{"dd"}, argument};
        EXPECT_TRUE(m_jobs.add(process, args).is_ok());
        return process;
    }

    /// What has been printed since this was last asked.
    auto said() -> Lines {
        auto const &writes = fake::kernel().debug_writes();
        auto const since = m_said;
        m_said = writes.size();
        return {writes.begin() + static_cast<std::ptrdiff_t>(since), writes.end()};
    }

    JobTable m_jobs;
    usize m_said = 0;
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Command, RunsInTheBackgroundWhenItsLineEndsInAnAmpersand) {
    EXPECT_EQ(parsed({}), (Words{"fg"}));
    EXPECT_EQ(parsed({"dd", "bs=1"}), (Words{"fg", "dd", "bs=1"}));
    EXPECT_EQ(parsed({"dd", "bs=1", "&"}), (Words{"bg", "dd", "bs=1"}));
    EXPECT_EQ(parsed({"dd", "bs=1&"}), (Words{"bg", "dd", "bs=1"}));
    EXPECT_EQ(parsed({"dd&"}), (Words{"bg", "dd"}));
}

TEST(Command, RefusesAnAmpersandThatEndsNoLine) {
    EXPECT_EQ(parsed({"&"}), Words{"refused"});
    EXPECT_EQ(parsed({"&", "dd"}), Words{"refused"});
    EXPECT_EQ(parsed({"dd", "&", "cp"}), Words{"refused"});
    EXPECT_EQ(parsed({"dd&", "cp"}), Words{"refused"});
    EXPECT_EQ(parsed({"dd", "&&"}), Words{"refused"});
    EXPECT_EQ(parsed({"dd", "&", "&"}), Words{"refused"});
    // Inside a word it is a character like any other.
    EXPECT_EQ(parsed({"echo", "a&b"}), (Words{"fg", "echo", "a&b"}));
}

TEST_F(JobTableTest, SaysOnceHowAJobEnded) {
    auto const process = start("in=zero");
    m_jobs.report_ended();
    EXPECT_EQ(said(), Lines{});

    fake::kernel().end_process(process, 3);
    m_jobs.report_ended();
    EXPECT_EQ(said(), Lines{"[1] done dd in=zero (exit=3)\n"});
    EXPECT_FALSE(fake::kernel().is_open(process));

    m_jobs.report_ended();
    EXPECT_EQ(said(), Lines{});
}

TEST_F(JobTableTest, SaysHowAJobTheKernelKilledEnded) {
    fake::kernel().end_process(start("in=zero"), ours::TASK_RETCODE_EXCEPTION_KILL);
    m_jobs.report_ended();
    EXPECT_EQ(said(), Lines{"[1] done dd in=zero (exit=-1028)\n"});
}

TEST_F(JobTableTest, TakesAProcessThatHasEndedAlready) {
    auto const process = fake::kernel().make_process();
    fake::kernel().end_process(process, 0);
    auto const args = std::array{std::string_view{"true"}};
    EXPECT_EQ(*m_jobs.add(process, args), 1U);
    m_jobs.report_ended();
    EXPECT_EQ(said(), Lines{"[1] done true (exit=0)\n"});
}

TEST_F(JobTableTest, ReportsInTheOrderTheyEnd) {
    auto const first = start("1");
    auto const second = start("2");
    fake::kernel().end_process(second, 0);
    fake::kernel().end_process(first, 0);
    m_jobs.report_ended();
    EXPECT_EQ(said(), (Lines{"[2] done dd 2 (exit=0)\n", "[1] done dd 1 (exit=0)\n"}));
}

TEST_F(JobTableTest, GivesTheLowestNumberThatIsFree) {
    auto const first = start("1");
    auto _ = start("2");
    fake::kernel().end_process(first, 0);
    m_jobs.report_ended();
    auto _ = start("3");
    auto _ = start("4");
    auto _ = said();
    m_jobs.show_running();
    EXPECT_EQ(said(), (Lines{"[1] running dd 3\n", "[2] running dd 2\n", "[3] running dd 4\n"}));
}

TEST_F(JobTableTest, HoldsSoManyAndMakesRoomFromThoseThatEnded) {
    auto last = Uandle::Invalid;
    for (auto count = usize{0}; count < JobTable::MAX_JOBS; ++count) {
        last = start("x");
    }
    EXPECT_FALSE(m_jobs.make_room());
    EXPECT_EQ(said(), Lines{});
    m_jobs.show_running();
    auto const listed = said();
    ASSERT_EQ(listed.size(), JobTable::MAX_JOBS);
    EXPECT_EQ(listed.back(), "[16] running dd x\n");

    fake::kernel().end_process(last, 0);
    EXPECT_TRUE(m_jobs.make_room());
    EXPECT_EQ(said(), Lines{"[16] done dd x (exit=0)\n"});
    auto _ = start("y");
    EXPECT_FALSE(m_jobs.make_room());
}

TEST_F(JobTableTest, WaitsForOneAndReportsTheOthersThatEndMeanwhile) {
    auto const first = start("1");
    auto const second = start("2");
    auto const third = start("3");
    fake::kernel().end_process(third, 0);
    fake::kernel().end_process(first, 0);
    fake::kernel().end_process(second, 0);
    m_jobs.wait_for(1);
    EXPECT_EQ(said(), (Lines{"[3] done dd 3 (exit=0)\n", "[1] done dd 1 (exit=0)\n"}));
    m_jobs.show_running();
    EXPECT_EQ(said(), Lines{"[2] running dd 2\n"});
}

TEST_F(JobTableTest, SaysThereIsNoSuchJob) {
    fake::kernel().end_process(start("1"), 0);
    m_jobs.report_ended();
    auto _ = said();
    for (auto const number: {usize{0}, usize{1}, JobTable::MAX_JOBS + 1}) {
        m_jobs.wait_for(number);
        EXPECT_EQ(said(), Lines{"shell: no job " + std::to_string(number) + "\n"});
    }
}

TEST_F(JobTableTest, WaitsForAll) {
    m_jobs.wait_for_all();
    EXPECT_EQ(said(), Lines{});

    auto const first = start("1");
    fake::kernel().end_process(start("2"), 7);
    fake::kernel().end_process(first, 0);
    m_jobs.wait_for_all();
    EXPECT_EQ(said(), (Lines{"[2] done dd 2 (exit=7)\n", "[1] done dd 1 (exit=0)\n"}));
    EXPECT_EQ(m_jobs.next_ended(ours::INSTANT_INFINITE).unwrap_err(), Status::NotFound);
}

TEST_F(JobTableTest, StopsWaitingWhenItCannotWait) {
    // The fake kernel answers BadState where the real one would wait for ever.
    auto _ = start("1");
    m_jobs.wait_for_all();
    EXPECT_EQ(said(), Lines{"shell: waiting for a job = BadState\n"});
    m_jobs.wait_for(1);
    EXPECT_EQ(said(), Lines{"shell: waiting for a job = BadState\n"});
}

TEST_F(JobTableTest, ForgetsAProcessItCannotWatch) {
    fake::kernel().fail_next_wait_async(Status::NoMemory);
    auto const process = fake::kernel().make_process();
    auto const args = std::array{std::string_view{"dd"}};
    EXPECT_EQ(m_jobs.add(process, args).unwrap_err(), Status::NoMemory);
    EXPECT_FALSE(fake::kernel().is_open(process));
    m_jobs.show_running();
    EXPECT_EQ(said(), Lines{});
    EXPECT_EQ(*m_jobs.add(fake::kernel().make_process(), args), 1U);
}

TEST_F(JobTableTest, KeepsALineOfTheLongestLength) {
    auto const argument = std::string(shell::MAX_LINE_SIZE - 3, 'x');
    auto _ = start(argument);
    m_jobs.show_running();
    EXPECT_EQ(said(), Lines{"[1] running dd " + argument + "\n"});
}

TEST(JobTable, LetsGoOfEverythingWhenItGoes) {
    fake::kernel().reset();
    auto const args = std::array{std::string_view{"dd"}};
    auto const processes = std::array{fake::kernel().make_process(), fake::kernel().make_process()};
    {
        auto jobs = JobTable{};
        for (auto const process: processes) {
            EXPECT_TRUE(jobs.add(process, args).is_ok());
        }
    }
    EXPECT_FALSE(std::ranges::any_of(
        processes, [](Uandle const process) { return fake::kernel().is_open(process); }));
    // The two processes and the port.
    EXPECT_EQ(fake::kernel().closed().size(), 3U);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
