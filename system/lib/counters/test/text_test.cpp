/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The text a client of the counters directory speaks: the path a counter's name is a file at, the
// text of a counter's file and of a group's, and the completions of a prefix.
#include <array>
#include <limits>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <counters/completions.hpp>
#include <counters/file_text.hpp>
#include <counters/group.hpp>
#include <counters/path.hpp>
#include <counters/text_table.hpp>
#include <gtest/gtest.h>

namespace {
using counters::Completions;

constexpr auto MOUNT = std::string_view{"/counters"};

auto as_string(ustl::Option<std::string_view> const &text) -> std::string {
    if (text.is_none()) {
        return "<none>";
    }
    return std::string{*text};
}

TEST(CounterPaths, ASlashForEachDotBelowTheMount) {
    std::array<char, 128> buffer{};
    EXPECT_EQ(as_string(counters::counter_path(MOUNT, "schedule.steals", buffer)),
              "/counters/schedule/steals");
    EXPECT_EQ(as_string(counters::counter_path(MOUNT, "dispatcher.vmo.create", buffer)),
              "/counters/dispatcher/vmo/create");
    EXPECT_EQ(as_string(counters::counter_path(MOUNT, "idle", buffer)), "/counters/idle");
}

TEST(CounterPaths, AGroupFileIsTheGroupsDirectoryAndTheNameOfTheFile) {
    std::array<char, 128> buffer{};
    EXPECT_EQ(as_string(counters::group_path(MOUNT, "", buffer)), "/counters/.group");
    EXPECT_EQ(as_string(counters::group_path(MOUNT, "schedule", buffer)),
              "/counters/schedule/.group");
    EXPECT_EQ(as_string(counters::group_path(MOUNT, "dispatcher.vmo", buffer)),
              "/counters/dispatcher/vmo/.group");
}

TEST(CounterPaths, ADirectoryIsTheMountOrTheGroupBelowIt) {
    std::array<char, 128> buffer{};
    EXPECT_EQ(as_string(counters::directory_path(MOUNT, "", buffer)), "/counters");
    EXPECT_EQ(as_string(counters::directory_path(MOUNT, "dispatcher.vmo", buffer)),
              "/counters/dispatcher/vmo");
}

TEST(CounterPaths, AMountMayEndInASlash) {
    std::array<char, 128> buffer{};
    EXPECT_EQ(as_string(counters::counter_path("/counters/", "idle.halts", buffer)),
              "/counters/idle/halts");
    EXPECT_EQ(as_string(counters::directory_path("/counters/", "", buffer)), "/counters");
}

TEST(CounterPaths, RefusesANameThatIsNotOne) {
    std::array<char, 128> buffer{};
    for (auto const name: {"", ".a", "a.", "a..b", "a/b", "a.b/c", "/a"}) {
        EXPECT_TRUE(counters::counter_path(MOUNT, name, buffer).is_none()) << name;
    }
    for (auto const name: {".a", "a.", "a..b", "a/b"}) {
        EXPECT_TRUE(counters::group_path(MOUNT, name, buffer).is_none()) << name;
        EXPECT_TRUE(counters::directory_path(MOUNT, name, buffer).is_none()) << name;
    }
}

TEST(CounterPaths, RefusesWhatDoesNotFit) {
    std::array<char, 25> exact{};
    EXPECT_EQ(as_string(counters::counter_path(MOUNT, "schedule.steals", exact)),
              "/counters/schedule/steals");
    std::array<char, 24> short_by_one{};
    EXPECT_TRUE(counters::counter_path(MOUNT, "schedule.steals", short_by_one).is_none());
}

TEST(CounterBytes, TheIoCallsTakeTheTextAsU8) {
    std::array<char, 3> text{'a', 'b', 'c'};
    auto const writable = counters::bytes_of(std::span<char>{text});
    ASSERT_EQ(writable.size(), 3u);
    EXPECT_EQ(static_cast<void *>(writable.data()), static_cast<void *>(text.data()));
    writable[1] = 'x';
    EXPECT_EQ(text[1], 'x');
    auto const readable = counters::bytes_of(std::string_view{"hi"});
    ASSERT_EQ(readable.size(), 2u);
    EXPECT_EQ(readable[0], u8{'h'});
}

/// What parse_counter_file() makes of |text|, as text.
auto value_of(std::string_view const text) -> std::string {
    auto const parsed = counters::parse_counter_file(text);
    if (parsed.is_none()) {
        return "<none>";
    }
    return std::to_string(*parsed);
}

TEST(CounterFile, ADecimalAndANewline) {
    EXPECT_EQ(value_of("15\n"), "15");
    EXPECT_EQ(value_of("-3\n"), "-3");
    EXPECT_EQ(value_of("0\n"), "0");
    for (auto const text:
         {"15", "15\n\n", "15 \n", "1x\n", "\n", "", "15\nmore", " 1\n", "+1\n", "-\n"}) {
        EXPECT_EQ(value_of(text), "<none>") << text;
    }
}

TEST(CounterFile, ReadsTheEndsOfTheRange) {
    EXPECT_EQ(value_of("9223372036854775807\n"), "9223372036854775807");
    EXPECT_EQ(value_of("-9223372036854775808\n"), "-9223372036854775808");
    // One past either end is no number.
    EXPECT_EQ(value_of("9223372036854775808\n"), "<none>");
    EXPECT_EQ(value_of("-9223372036854775809\n"), "<none>");
    EXPECT_EQ(value_of("99999999999999999999\n"), "<none>");
}

TEST(CounterFile, WritesWhatItReads) {
    auto write = [](i64 const value, usize const room = counters::RENDERED_VALUE_MAX + 1) {
        std::array<char, 64> buffer{};
        return as_string(counters::write_counter_file(value, std::span{buffer}.first(room)));
    };
    EXPECT_EQ(write(0), "0\n");
    EXPECT_EQ(write(1234), "1234\n");
    EXPECT_EQ(write(-5), "-5\n");
    EXPECT_EQ(write(std::numeric_limits<i64>::max()), "9223372036854775807\n");
    EXPECT_EQ(write(std::numeric_limits<i64>::min()), "-9223372036854775808\n");
    // The newline has to fit too, or nothing is written.
    EXPECT_EQ(write(1234, 5), "1234\n");
    EXPECT_EQ(write(1234, 4), "<none>");
    EXPECT_EQ(write(1234, 0), "<none>");
    for (auto const value: {i64{0}, i64{-1}, i64{42}, std::numeric_limits<i64>::min()}) {
        EXPECT_EQ(value_of(write(value)), std::to_string(value));
    }
}

auto lines_of(std::string_view const text) -> std::vector<std::pair<std::string, i64>> {
    auto const parsed = counters::GroupText::parse(text);
    EXPECT_TRUE(parsed.is_some()) << text;
    auto result = std::vector<std::pair<std::string, i64>>{};
    if (parsed.is_none()) {
        return result;
    }
    for (auto const line: parsed->lines()) {
        result.emplace_back(std::string{line.name}, line.value);
    }
    return result;
}

TEST(GroupText, OneLineACounterNamedFromTheGroup) {
    EXPECT_EQ(lines_of("steal_ns 99\nsteals 15\n"),
              (std::vector<std::pair<std::string, i64>>{{"steal_ns", 99}, {"steals", 15}}));
    EXPECT_EQ(lines_of("vmo.create 7\nvmo.destroy -1\n"),
              (std::vector<std::pair<std::string, i64>>{{"vmo.create", 7}, {"vmo.destroy", -1}}));
    EXPECT_TRUE(lines_of("").empty());
}

TEST(GroupText, KnowsHowManyLinesItHas) {
    auto count_of = [](std::string_view const text) {
        auto const parsed = counters::GroupText::parse(text);
        EXPECT_TRUE(parsed.is_some()) << text;
        if (parsed.is_none()) {
            return usize{0};
        }
        // The range and the count are the one answer.
        EXPECT_EQ(static_cast<usize>(std::ranges::distance(parsed->lines())), parsed->count());
        return parsed->count();
    };
    EXPECT_EQ(count_of(""), 0u);
    EXPECT_EQ(count_of("a 1\n"), 1u);
    EXPECT_EQ(count_of("a 1\nb 2\nc.d 3\n"), 3u);
}

TEST(GroupText, IsRefusedWholeForAnyLineThatIsNotOne) {
    for (auto const text:
         {"steals\n", "steals 1x\n", "steals  1\n", " 1\n", "steals 15", "a 1\nb\n", "a 1\nb 2",
          "\n", "a 1\n\nb 2\n", "a 1\n\n", "a 1 \n", "a\n1\n"}) {
        EXPECT_TRUE(counters::GroupText::parse(text).is_none()) << text;
    }
}

TEST(GroupText, WritesWhatItParses) {
    std::array<char, 64> buffer{};
    auto at = usize{0};
    for (auto const &[name, value]:
         {std::pair<std::string_view, i64>{"a.b", 1}, std::pair<std::string_view, i64>{"c", -20}}) {
        auto const line = counters::write_group_line(name, value, std::span{buffer}.subspan(at));
        ASSERT_TRUE(line.is_some());
        EXPECT_EQ(line->data(), buffer.data() + at);
        at += line->size();
    }
    EXPECT_EQ((std::string_view{buffer.data(), at}), "a.b 1\nc -20\n");
    EXPECT_EQ(lines_of({buffer.data(), at}),
              (std::vector<std::pair<std::string, i64>>{{"a.b", 1}, {"c", -20}}));
    // A line is whole or absent, and the newline is part of it.
    std::array<char, 6> room{};
    EXPECT_EQ(as_string(counters::write_group_line("a.b", 1, room)), "a.b 1\n");
    EXPECT_EQ(as_string(counters::write_group_line("a.b", 1, std::span{room}.first(5))), "<none>");
    EXPECT_EQ(as_string(counters::write_group_line("a.b", 1, std::span{room}.first(0))), "<none>");
}

auto offered(std::string_view const prefix, std::span<char> const out,
             std::initializer_list<std::pair<std::string_view, bool>> const entries)
    -> std::pair<std::string, bool> {
    auto completions = *Completions::of(prefix, out);
    for (auto const &[name, is_group]: entries) {
        completions.offer(name, is_group);
    }
    return {std::string{completions.text()}, completions.truncated()};
}

TEST(Completion, TheDirectorysChildrenThatBeginWithWhatWasTyped) {
    std::array<char, 256> out{};
    EXPECT_EQ(
        offered("schedule.st", out,
                {{"idle_past", false}, {"steal_ns", false}, {"steals", false}, {".group", false}}),
        (std::pair<std::string, bool>{"schedule.steal_ns\nschedule.steals\n", false}));
    EXPECT_EQ(offered("schedule.steals", out, {{"steal_ns", false}, {"steals", false}}),
              (std::pair<std::string, bool>{"schedule.steals\n", false}));
}

TEST(Completion, AGroupEndsInADotSoTheNextWordCanBeTyped) {
    std::array<char, 256> out{};
    EXPECT_EQ(offered("sch", out, {{"dispatcher", true}, {"schedule", true}, {"sync", true}}),
              (std::pair<std::string, bool>{"schedule.\n", false}));
    EXPECT_EQ(offered("dispatcher.vmo.c", out, {{"create", false}, {"destroy", false}}),
              (std::pair<std::string, bool>{"dispatcher.vmo.create\n", false}));
}

TEST(Completion, NothingTypedAfterTheLastDotIsEveryChild) {
    std::array<char, 256> out{};
    EXPECT_EQ(offered("schedule.", out, {{"steals", false}, {"sub", true}}),
              (std::pair<std::string, bool>{"schedule.steals\nschedule.sub.\n", false}));
    EXPECT_EQ(offered("", out, {{"dispatcher", true}, {"idle", true}}),
              (std::pair<std::string, bool>{"dispatcher.\nidle.\n", false}));
}

TEST(Completion, TheGroupFileAndTheDotAreNeverOffered) {
    std::array<char, 256> out{};
    EXPECT_EQ(offered("", out, {{".", true}, {".group", false}, {"idle", true}}),
              (std::pair<std::string, bool>{"idle.\n", false}));
    EXPECT_EQ(offered(".", out, {{".group", false}}), (std::pair<std::string, bool>{"", false}));
}

TEST(Completion, ALineIsWholeOrAbsent) {
    // "schedule.steals\n" is 16 bytes, so 20 holds one and the second is lost, and is said to be.
    std::array<char, 20> out{};
    EXPECT_EQ(offered("schedule.st", out, {{"steals", false}, {"steal_ns", false}}),
              (std::pair<std::string, bool>{"schedule.steals\n", true}));
    // Once one is lost no later one is taken, though it would fit: the list is in order.
    EXPECT_EQ(offered("schedule.st", out, {{"steal_ns_much_longer_than_it", false}, {"st", false}}),
              (std::pair<std::string, bool>{"", true}));
}

TEST(Completion, WhatIsOfferedBeforeTheTextIsReadIsUnaffected) {
    std::array<char, 64> out{};
    auto completions = *Completions::of("a.b", out);
    EXPECT_EQ(completions.text(), "");
    EXPECT_FALSE(completions.truncated());
    EXPECT_EQ(completions.count(), 0u);
    completions.offer("bc", false);
    completions.offer("bd", false);
    completions.offer("x", false);
    EXPECT_EQ(completions.count(), 2u);
}

TEST(Completion, KeepsItsPrefixAfterTheCallersIsGone) {
    std::array<char, 256> out{};
    auto made = [&] {
        // The string dies at the end of the call; what is typed must have been copied.
        auto const typed = std::string{"dispatcher.vmo.c"};
        return Completions::of(typed, out);
    }();
    ASSERT_TRUE(made.is_some());
    EXPECT_EQ(made->group(), "dispatcher.vmo");
    made->offer("create", false);
    made->offer("destroy", false);
    EXPECT_EQ(made->text(), "dispatcher.vmo.create\n");
}

TEST(Completion, NoNameIsLongerThanAPrefixCanBe) {
    std::array<char, 256> out{};
    EXPECT_TRUE(Completions::of(std::string(counters::MAX_NAME_BYTES, 'x'), out).is_some());
    EXPECT_TRUE(Completions::of(std::string(counters::MAX_NAME_BYTES + 1, 'x'), out).is_none());
}
} // namespace

namespace {
/// The common prefix of what |typed| completes to among |names|, a name ending in '.' a group.
auto common_of(std::string_view const typed, std::vector<std::string_view> const &names,
               usize const room = 256) -> std::string {
    auto out = std::vector<char>(room);
    auto completions = *Completions::of(typed, out);
    for (auto name: names) {
        auto const is_group = name.ends_with('.');
        if (is_group) {
            name.remove_suffix(1);
        }
        completions.offer(name, is_group);
    }
    return std::string{completions.common_prefix()};
}
} // namespace

TEST(CounterCompletions, OneNameIsCompletedWhole) {
    EXPECT_EQ(common_of("sch", {"schedule.", "sync."}), "schedule.");
}

TEST(CounterCompletions, SeveralNamesAreCompletedAsFarAsTheyAgree) {
    EXPECT_EQ(common_of("schedule.st", {"steals", "steal_ns", "steal_looks", "yield_past"}),
              "schedule.steal");
}

TEST(CounterCompletions, NamesThatDoNotAgreeAddNothing) {
    EXPECT_EQ(common_of("s", {"schedule.", "sync."}), "s");
}

TEST(CounterCompletions, NoNameAddsNothing) {
    EXPECT_EQ(common_of("zz", {"schedule."}), "zz");
}

TEST(CounterCompletions, AListCutShortAddsNothing) {
    // Room for the first line only, so what the others share with it is not known.
    EXPECT_EQ(common_of("a", {"abc", "axy"}, 5), "a");
}

namespace {
/// The lines write_table() makes of |text|, the file of the group |group|.
auto table_of(std::string_view const group, std::string_view const text) -> std::string {
    auto const parsed = counters::GroupText::parse(text);
    auto out = std::string{};
    counters::write_table(group, parsed.value(), [&](std::string_view const line) {
        out += line;
        out += "\n";
    });
    return out;
}
} // namespace

TEST(CounterTable, ARowACounterUnderItsWholeNameWithTheValuesOnTheRight) {
    EXPECT_EQ(table_of("", "port.observer.torn_down 8\nsteals 1234567\n"),
              "+-------------------------+---------+\n"
              "| counter                 |   value |\n"
              "+-------------------------+---------+\n"
              "| port.observer.torn_down |       8 |\n"
              "| steals                  | 1234567 |\n"
              "+-------------------------+---------+\n");
}

TEST(CounterTable, TheNamesOfAGroupBeginWithTheGroup) {
    EXPECT_EQ(table_of("pm.node", "local.hit 2\nlocal.miss 0\n"),
              "+--------------------+-------+\n"
              "| counter            | value |\n"
              "+--------------------+-------+\n"
              "| pm.node.local.hit  |     2 |\n"
              "| pm.node.local.miss |     0 |\n"
              "+--------------------+-------+\n");
}

TEST(CounterTable, AColumnIsAtLeastAsWideAsItsHeading) {
    EXPECT_EQ(table_of("", "a -1\n"), "+---------+-------+\n"
                                      "| counter | value |\n"
                                      "+---------+-------+\n"
                                      "| a       |    -1 |\n"
                                      "+---------+-------+\n");
}

TEST(CounterTable, OneCounterIsOneRow) {
    auto out = std::string{};
    counters::write_counter_table("pm.node.local.hit", 10949, [&](std::string_view const line) {
        out += line;
        out += "\n";
    });
    EXPECT_EQ(out, "+-------------------+-------+\n"
                   "| counter           | value |\n"
                   "+-------------------+-------+\n"
                   "| pm.node.local.hit | 10949 |\n"
                   "+-------------------+-------+\n");
}
