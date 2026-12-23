/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The counters library: the trie of dotted names (typed lookup, the counters a group covers), the
// fold of the per-CPU counts into a value, the table that describes the kernel's VMOs, and the
// CounterSet that pairs the names with the counts.
#include <ours/counters.hpp>

#include <algorithm>
#include <array>
#include <concepts>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <cstring>

#include <counters/counter_set.hpp>
#include <counters/ids.hpp>
#include <counters/index.hpp>
#include <counters/reader.hpp>
#include <counters/table.hpp>
#include <gtest/gtest.h>

namespace {
using counters::Index;
using counters::Reader;
using ours::CounterDescriptor;
using ours::CounterType;
using ours::Status;

auto descriptor(std::string_view const name, CounterType const type = CounterType::Sum)
    -> CounterDescriptor {
    CounterDescriptor result{};
    std::memcpy(result.name, name.data(), std::min(name.size(), sizeof(result.name)));
    result.type = type;
    return result;
}

auto descriptors(std::initializer_list<std::string_view> const names)
    -> std::vector<CounterDescriptor> {
    auto result = std::vector<CounterDescriptor>{};
    for (auto const name: names) {
        result.push_back(descriptor(name));
    }
    return result;
}

/// The five counters most cases build a tree of, in the order the kernel happens to keep them:
/// the index of a counter is its place here, and not its place in the tree.
auto standard() -> std::vector<CounterDescriptor> {
    return descriptors({"schedule.steals", "schedule.steal_ns", "dispatcher.vmo.create",
                        "dispatcher.vmo.destroy", "idle.halts"});
}

auto counter_of(Index const &index, std::string_view const name) -> ustl::Option<Index::Counter> {
    auto const entry = index.find(name);
    if (entry.is_none()) {
        return ustl::none();
    }
    return entry->as_counter();
}

auto group_of(Index const &index, std::string_view const name) -> ustl::Option<Index::Group> {
    auto const entry = index.find(name);
    if (entry.is_none()) {
        return ustl::none();
    }
    return entry->as_group();
}

/// What a writer of text wrote, or "<none>" when it had no room.
auto text_of(ustl::Option<std::string_view> const &written) -> std::string {
    if (written.is_none()) {
        return "<none>";
    }
    return std::string{*written};
}

// What the views and the index must be for the code that uses them: a group's children and its
// counters are views and read as forward ranges, so they compose with <ranges>; an index holds
// views into itself and its nodes, so it is not copied.
static_assert(std::ranges::view<Index::Children>);
static_assert(std::ranges::forward_range<Index::Children>);
static_assert(std::ranges::view<Index::Counters>);
static_assert(std::ranges::forward_range<Index::Counters>);
static_assert(std::same_as<std::ranges::range_value_t<Index::Children>, Index::Entry>);
static_assert(std::same_as<std::ranges::range_value_t<Index::Counters>, Index::Counter>);
static_assert(!std::is_copy_constructible_v<Index>);
static_assert(!std::is_copy_constructible_v<counters::CounterSet>);

// The fold is arithmetic on a range of counts, so it is checked where it is compiled.
static_assert(Reader::fold(CounterType::Sum, std::array<i64, 3>{10, 5, 99}) == 114);
static_assert(Reader::fold(CounterType::Sum,
                           std::array<i64, 2>{std::numeric_limits<i64>::max(), 1}) ==
              std::numeric_limits<i64>::min());
static_assert(Reader::fold(CounterType::Max, std::array<i64, 3>{-5, -2, -9}) == -2);
static_assert(Reader::fold(CounterType::Min, std::array<i64, 4>{0, 7, 0, 3}) == 3);
static_assert(Reader::fold(CounterType::Min, std::array<i64, 2>{0, 0}) == 0);
static_assert(Reader::fold(CounterType::Sum, std::array<i64, 0>{}) == 0);
static_assert(Reader::fold(CounterType::Max, std::array<i64, 0>{}) == 0);
static_assert(Reader::fold(CounterType::Min, std::array<i64, 0>{}) == 0);

/// The names the children of |group| have, in the order the index lists them.
auto children_of(Index::Group const group) -> std::vector<std::string> {
    return std::ranges::to<std::vector<std::string>>(group.children() |
                                                     std::views::transform(&Index::Entry::segment));
}

/// The names the counters at or below |group| have from it, and the places of their counts, in the
/// order of the tree.
auto counters_of(Index::Group const group) -> std::vector<std::pair<std::string, u32>> {
    auto result = std::vector<std::pair<std::string, u32>>{};
    for (auto const counter: group.counters()) {
        std::array<char, 64> name{};
        auto const written = group.relative_name(counter, name);
        EXPECT_TRUE(written.is_some());
        if (written.is_some()) {
            result.emplace_back(std::string{*written}, counter.index());
        }
    }
    return result;
}

/// What build() refused with, or Ok and the number of descriptors.
auto outcome(std::vector<CounterDescriptor> const &names) -> std::pair<Status, usize> {
    Index index;
    auto const built = index.build(names);
    if (built.is_ok()) {
        return {Status::Ok, names.size()};
    }
    return {built.unwrap_err().status, built.unwrap_err().descriptor};
}

TEST(CounterIndex, BuildsATrieOfTheDottedNames) {
    auto const names = standard();
    Index index;
    ASSERT_TRUE(index.build(names).is_ok());
    EXPECT_EQ(index.counter_count(), 5u);
    // The root, three groups, one more group (dispatcher.vmo), five counters.
    EXPECT_EQ(index.node_count(), 10u);

    auto const create = counter_of(index, "dispatcher.vmo.create");
    ASSERT_TRUE(create.is_some());
    EXPECT_EQ(create->index(), 2u);
    EXPECT_EQ(create->type(), CounterType::Sum);
    EXPECT_EQ(create->segment(), "create");
    EXPECT_TRUE(group_of(index, "dispatcher.vmo").is_some());
    // A name is a group or a counter, and asking for the other is not an answer.
    EXPECT_TRUE(counter_of(index, "dispatcher.vmo").is_none());
    EXPECT_TRUE(group_of(index, "dispatcher.vmo.create").is_none());
    EXPECT_EQ(index.find("")->id(), index.root().id());
    EXPECT_EQ(index.entry(create->id()), *index.find("dispatcher.vmo.create"));
}

TEST(CounterIndex, KeepsTheTypeOfEachCounter) {
    auto names = descriptors({"a.sum", "a.min", "a.max"});
    names[1].type = CounterType::Min;
    names[2].type = CounterType::Max;
    Index index;
    ASSERT_TRUE(index.build(names).is_ok());
    EXPECT_EQ(counter_of(index, "a.sum")->type(), CounterType::Sum);
    EXPECT_EQ(counter_of(index, "a.min")->type(), CounterType::Min);
    EXPECT_EQ(counter_of(index, "a.max")->type(), CounterType::Max);
}

TEST(CounterIndex, FindRefusesWhatIsNotAName) {
    auto const names = standard();
    Index index;
    ASSERT_TRUE(index.build(names).is_ok());
    EXPECT_TRUE(index.find("dispatcher.nope").is_none());
    EXPECT_TRUE(index.find("nope").is_none());
    EXPECT_TRUE(index.find(".idle").is_none());
    EXPECT_TRUE(index.find("idle.").is_none());
    EXPECT_TRUE(index.find("dispatcher..vmo").is_none());
    // Below a counter there is nothing.
    EXPECT_TRUE(index.find("idle.halts.more").is_none());
    // A group is not a prefix of characters but of segments.
    EXPECT_TRUE(index.find("sched").is_none());
}

TEST(CounterIndex, ListsSiblingsInNameOrder) {
    auto const names = standard();
    Index index;
    ASSERT_TRUE(index.build(names).is_ok());
    EXPECT_EQ(children_of(index.root()),
              (std::vector<std::string>{"dispatcher", "idle", "schedule"}));
    // '_' sorts before 's'.
    EXPECT_EQ(children_of(*group_of(index, "schedule")),
              (std::vector<std::string>{"steal_ns", "steals"}));
    // Groups and counters are told apart as they are listed.
    auto const dispatcher = *group_of(index, "dispatcher");
    auto const vmo = dispatcher.child("vmo");
    ASSERT_TRUE(vmo.is_some());
    EXPECT_TRUE(vmo->as_group().is_some());
    EXPECT_TRUE(vmo->as_counter().is_none());
    // The children are a range like any other.
    EXPECT_EQ(std::ranges::distance(index.root().children()), 3);
    EXPECT_TRUE(std::ranges::forward_range<Index::Children>);
}

TEST(CounterIndex, NumbersTheCountersDepthFirst) {
    auto const names = standard();
    Index index;
    ASSERT_TRUE(index.build(names).is_ok());

    // The place of a counter's count is the place of its descriptor, and the tree's own order is
    // by name.
    using Counters = std::vector<std::pair<std::string, u32>>;
    EXPECT_EQ(counters_of(index.root()), (Counters{{"dispatcher.vmo.create", 2},
                                                   {"dispatcher.vmo.destroy", 3},
                                                   {"idle.halts", 4},
                                                   {"schedule.steal_ns", 1},
                                                   {"schedule.steals", 0}}));
    // A group's counters are the run of its own.
    EXPECT_EQ(counters_of(*group_of(index, "dispatcher")),
              (Counters{{"vmo.create", 2}, {"vmo.destroy", 3}}));
    EXPECT_EQ(counters_of(*group_of(index, "schedule")),
              (Counters{{"steal_ns", 1}, {"steals", 0}}));
    EXPECT_EQ(counters_of(*group_of(index, "idle")), (Counters{{"halts", 4}}));
}

TEST(CounterIndex, WritesNamesRelativeToAGroup) {
    auto const names = standard();
    Index index;
    ASSERT_TRUE(index.build(names).is_ok());
    auto const create = *counter_of(index, "dispatcher.vmo.create");

    auto write = [&](Index::Group const group, usize const room = 64) {
        std::array<char, 64> buffer{};
        return text_of(group.relative_name(create, std::span{buffer}.first(room)));
    };
    EXPECT_EQ(write(index.root()), "dispatcher.vmo.create");
    EXPECT_EQ(write(*group_of(index, "dispatcher")), "vmo.create");
    EXPECT_EQ(write(*group_of(index, "dispatcher.vmo")), "create");
    // Not below it: nothing is written.
    EXPECT_EQ(write(*group_of(index, "schedule")), "<none>");
    // A buffer that cannot hold the whole name gets none of it.
    EXPECT_EQ(write(index.root(), 20), "<none>");
    EXPECT_EQ(write(index.root(), 21), "dispatcher.vmo.create");
}

TEST(CounterIndex, RefusesWhatCannotBeATree) {
    using Outcome = std::pair<Status, usize>;
    EXPECT_EQ(outcome(descriptors({"a.b", "a.b"})), (Outcome{Status::AlreadyExists, 1}));
    // The one that could not be added: the second of two the same, and the one that came second
    // of a counter and a group of its name.
    EXPECT_EQ(outcome(descriptors({"c.d", "a.b", "a.b"})), (Outcome{Status::AlreadyExists, 2}));
    EXPECT_EQ(outcome(descriptors({"a", "x.y", "a.b"})), (Outcome{Status::AlreadyExists, 2}));
    EXPECT_EQ(outcome(descriptors({"a.b", "x.y", "a"})), (Outcome{Status::AlreadyExists, 2}));
    EXPECT_EQ(outcome(descriptors({"a.b", ".x"})), (Outcome{Status::InvArgs, 1}));
    // A name that is a counter and the front of another name.
    EXPECT_EQ(outcome(descriptors({"a", "a.b"})).first, Status::AlreadyExists);
    EXPECT_EQ(outcome(descriptors({"a.b", "a"})).first, Status::AlreadyExists);
    EXPECT_EQ(outcome(descriptors({"a.b.c", "a.b"})).first, Status::AlreadyExists);
    EXPECT_EQ(outcome(descriptors({""})).first, Status::InvArgs);
    EXPECT_EQ(outcome(descriptors({".a"})).first, Status::InvArgs);
    EXPECT_EQ(outcome(descriptors({"a."})).first, Status::InvArgs);
    EXPECT_EQ(outcome(descriptors({"a..b"})).first, Status::InvArgs);
    // A '/' would name a path, and a counter must not.
    EXPECT_EQ(outcome(descriptors({"a/b"})).first, Status::InvArgs);

    // A name that fills the 61 bytes and has no NUL is no string.
    auto unterminated = std::vector<CounterDescriptor>{descriptor(std::string(61, 'x'))};
    EXPECT_EQ(outcome(unterminated).first, Status::InvArgs);
    auto longest = std::vector<CounterDescriptor>{descriptor(std::string(60, 'x'))};
    EXPECT_EQ(outcome(longest).first, Status::Ok);

    // A counter that fits, then one too many.
    auto many = std::vector<CounterDescriptor>{};
    for (auto number = usize{0}; number <= counters::MAX_COUNTERS; ++number) {
        many.push_back(descriptor("c." + std::to_string(number)));
    }
    EXPECT_EQ(outcome(many), (Outcome{Status::NoResource, many.size()}));
    many.pop_back();
    EXPECT_EQ(outcome(many).first, Status::Ok);

    // Few counters, but a node for each of them and one more: 128 groups of one counter.
    auto spread = std::vector<CounterDescriptor>{};
    for (auto number = usize{0}; number < counters::MAX_COUNTERS; ++number) {
        spread.push_back(descriptor("d" + std::to_string(number) + ".x"));
    }
    EXPECT_EQ(outcome(spread).first, Status::NoResource);
}

TEST(CounterIndex, ClearForgetsEverythingButTheRoot) {
    auto const names = standard();
    Index index;
    ASSERT_TRUE(index.build(names).is_ok());
    index.clear();
    EXPECT_EQ(index.counter_count(), 0u);
    EXPECT_EQ(index.node_count(), 1u);
    EXPECT_TRUE(index.find("idle.halts").is_none());
    EXPECT_TRUE(children_of(index.root()).empty());
    // And it builds again.
    EXPECT_TRUE(index.build(names).is_ok());
    EXPECT_EQ(index.counter_count(), 5u);
}

TEST(CounterIndex, ChildrenComposeWithRanges) {
    auto const names = standard();
    Index index;
    ASSERT_TRUE(index.build(names).is_ok());
    // A group's children are a view, so a pipeline takes them straight from the call.
    auto const groups = std::ranges::to<std::vector<std::string>>(
        index.root().children() |
        std::views::filter([](Index::Entry const entry) { return entry.as_group().is_some(); }) |
        std::views::transform(&Index::Entry::segment));
    EXPECT_EQ(groups, (std::vector<std::string>{"dispatcher", "idle", "schedule"}));
    EXPECT_EQ(std::ranges::count_if(
                  index.root().counters(),
                  [](Index::Counter const counter) { return counter.type() == CounterType::Sum; }),
              5);
}

TEST(CounterIndex, BuildStartsOver) {
    auto const first = descriptors({"a.b"});
    auto const second = descriptors({"c.d", "c.e"});
    Index index;
    ASSERT_TRUE(index.build(first).is_ok());
    ASSERT_TRUE(index.build(second).is_ok());
    EXPECT_TRUE(index.find("a.b").is_none());
    EXPECT_EQ(index.counter_count(), 2u);
}

TEST(CounterIndex, ARefusedBuildLeavesTheTreeEmpty) {
    auto const good = descriptors({"a.b", "c.d"});
    Index index;
    ASSERT_TRUE(index.build(good).is_ok());
    auto const bad = descriptors({"x.y", "x.y"});
    EXPECT_TRUE(index.build(bad).is_err());
    EXPECT_EQ(index.counter_count(), 0u);
    EXPECT_TRUE(index.find("a.b").is_none());
    EXPECT_TRUE(index.find("x.y").is_none());
    EXPECT_TRUE(children_of(index.root()).empty());
    EXPECT_TRUE(counters_of(index.root()).empty());
}

/// The counts of three CPUs, five counters each, 40 bytes apart: the layout of <ours/counters.hpp>
/// with a stride of five counts, which is what the five counters of standard() need.
struct Counts {
    static constexpr auto CPUS = u32{3};
    static constexpr auto SLOTS = u32{5};
    std::array<i64, CPUS * SLOTS> words{};

    auto set(u32 const cpu, u32 const counter, i64 const value) -> void {
        words[(cpu * SLOTS) + counter] = value;
    }

    [[nodiscard]]
    auto reader() const -> counters::Reader {
        return counters::Reader(std::as_bytes(std::span{words}), CPUS, SLOTS * sizeof(i64));
    }
};

TEST(CounterReader, FoldsEachTypeItsOwnWay) {
    Counts counts;
    counts.set(0, 0, 5);
    counts.set(1, 0, 7);
    counts.set(2, 0, 11);
    counts.set(0, 1, 0);
    counts.set(1, 1, 9);
    counts.set(2, 1, 4);
    counts.set(0, 2, 3);
    counts.set(1, 2, 0);
    counts.set(2, 2, 8);
    auto const reader = counts.reader();
    EXPECT_EQ(reader.value(0, CounterType::Sum), 23);
    // A CPU that never touched a Min reads 0, which is not the least.
    EXPECT_EQ(reader.value(1, CounterType::Min), 4);
    EXPECT_EQ(reader.value(2, CounterType::Max), 8);
    // Nothing touched it anywhere.
    EXPECT_EQ(reader.value(3, CounterType::Min), 0);
    EXPECT_EQ(reader.value(3, CounterType::Max), 0);
    EXPECT_EQ(reader.value(3, CounterType::Sum), 0);
}

TEST(CounterReader, SumsSignedAndWrapsInsteadOfOverflowing) {
    Counts counts;
    counts.set(0, 0, 5);
    counts.set(1, 0, -7);
    EXPECT_EQ(counts.reader().value(0, CounterType::Sum), -2);
    counts.set(0, 1, std::numeric_limits<i64>::max());
    counts.set(1, 1, 1);
    EXPECT_EQ(counts.reader().value(1, CounterType::Sum), std::numeric_limits<i64>::min());
}

TEST(CounterReader, ReadsTheCurrentCounts) {
    Counts counts;
    auto const reader = counts.reader();
    EXPECT_EQ(reader.value(0, CounterType::Sum), 0);
    counts.set(1, 0, 42);
    EXPECT_EQ(reader.value(0, CounterType::Sum), 42);
}

/// The layout of |counts| for the five counters of standard(), as read_layout() would hand it over.
auto layout_of(std::vector<CounterDescriptor> const &names) -> counters::Layout {
    return counters::Layout{
        .table = {.magic = ours::COUNTER_TABLE_MAGIC,
                  .version = ours::COUNTER_TABLE_VERSION,
                  .cpu_count = Counts::CPUS,
                  .counter_count = static_cast<u32>(names.size()),
                  .stride_bytes = Counts::SLOTS * sizeof(i64),
                  .descriptors_offset = sizeof(ours::CounterTable)},
        .descriptors = names,
    };
}

TEST(CounterSet, ValuesAreTheFoldOfTheCountersOfItsOwnTree) {
    auto names = standard();
    names[1].type = CounterType::Max;
    Counts counts;
    counts.set(0, 0, 10);
    counts.set(1, 0, 5);
    counts.set(0, 1, 99);
    counts.set(2, 1, 120);
    counters::CounterSet set;
    ASSERT_TRUE(set.build(layout_of(names), std::as_bytes(std::span{counts.words})).is_ok());

    // The counter's own place and kind are what the fold uses: steals sums, steal_ns is a Max.
    EXPECT_EQ(set.value(*counter_of(set.index(), "schedule.steals")), 15);
    EXPECT_EQ(set.value(*counter_of(set.index(), "schedule.steal_ns")), 120);
    EXPECT_EQ(set.value(*counter_of(set.index(), "idle.halts")), 0);
    counts.set(1, 0, 1);
    EXPECT_EQ(set.value(*counter_of(set.index(), "schedule.steals")), 11);
}

TEST(CounterSet, WritesTheFileOfACounterAndOfAGroup) {
    auto const names = standard();
    Counts counts;
    // Counters 0 and 1 are schedule.steals and schedule.steal_ns, 2 and 3 the dispatcher's two.
    counts.set(0, 0, 10);
    counts.set(1, 0, 5);
    counts.set(0, 1, 99);
    counts.set(2, 2, 7);
    counters::CounterSet set;
    ASSERT_TRUE(set.build(layout_of(names), std::as_bytes(std::span{counts.words})).is_ok());

    auto counter_file = [&](std::string_view const name) {
        std::array<char, 32> buffer{};
        return text_of(set.write_counter_file(*counter_of(set.index(), name), buffer));
    };
    EXPECT_EQ(counter_file("schedule.steals"), "15\n");
    EXPECT_EQ(counter_file("dispatcher.vmo.create"), "7\n");
    // No room for the digits and the newline.
    std::array<char, 2> small{};
    EXPECT_TRUE(
        set.write_counter_file(*counter_of(set.index(), "schedule.steals"), small).is_none());

    auto group_file = [&](std::string_view const group, usize const room = 1024) {
        std::array<char, 1024> buffer{};
        return std::string{
            set.write_group_file(*group_of(set.index(), group), std::span{buffer}.first(room))};
    };
    EXPECT_EQ(group_file("schedule"), "steal_ns 99\nsteals 15\n");
    EXPECT_EQ(group_file("dispatcher.vmo"), "create 7\ndestroy 0\n");
    // Named from the group it is read as, however deep it sits below.
    EXPECT_EQ(group_file("dispatcher"), "vmo.create 7\nvmo.destroy 0\n");
    // A line is whole or absent: a buffer short by a byte drops the last.
    EXPECT_EQ(group_file("schedule", 22), "steal_ns 99\nsteals 15\n");
    EXPECT_EQ(group_file("schedule", 21), "steal_ns 99\n");
    EXPECT_EQ(group_file("schedule", 11), "");
}

TEST(CounterSet, WillNotReadACounterOfAnotherTree) {
    auto const names = standard();
    Counts counts;
    counters::CounterSet set;
    ASSERT_TRUE(set.build(layout_of(names), std::as_bytes(std::span{counts.words})).is_ok());
    // The same names, and the same index, in a tree of its own: its counter is not this set's.
    Index other;
    ASSERT_TRUE(other.build(names).is_ok());
    auto const foreign = *counter_of(other, "schedule.steals");
    EXPECT_FALSE(counter_of(set.index(), "schedule.steals")->is_of(other));
    EXPECT_TRUE(foreign.is_of(other));
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(set.value(foreign)), "");
    std::array<char, 64> room{};
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(set.write_group_file(other.root(), room)), "");
}

TEST(CounterSet, RefusesCountsThatAreNotWhatTheTableSays) {
    auto const names = standard();
    Counts counts;
    auto build = [&](counters::Layout const &layout, usize const bytes) {
        counters::CounterSet set;
        auto const built = set.build(layout, std::as_bytes(std::span{counts.words}).first(bytes));
        return std::pair<Status, usize>{built.is_ok() ? Status::Ok : built.unwrap_err().status,
                                        set.index().counter_count()};
    };
    auto const whole = sizeof(i64) * counts.words.size();
    EXPECT_EQ(build(layout_of(names), whole), (std::pair<Status, usize>{Status::Ok, 5}));
    // Not a stride a CPU, or a stride that holds fewer counts than there are counters.
    EXPECT_EQ(build(layout_of(names), whole - 1), (std::pair<Status, usize>{Status::InvArgs, 0}));
    auto narrow = layout_of(names);
    narrow.table.stride_bytes = 4 * sizeof(i64);
    EXPECT_EQ(build(narrow, 3 * 4 * sizeof(i64)), (std::pair<Status, usize>{Status::InvArgs, 0}));
    // A table that counts other descriptors than it was given.
    auto lying = layout_of(names);
    lying.table.counter_count = 4;
    EXPECT_EQ(build(lying, whole), (std::pair<Status, usize>{Status::InvArgs, 0}));
}

TEST(CounterSet, RefusesNamesThatAreNotATreeAsTheIndexDoes) {
    auto const names = descriptors({"a.b", "a.b"});
    Counts counts;
    counters::CounterSet set;
    auto const built = set.build(layout_of(names), std::as_bytes(std::span{counts.words}));
    ASSERT_TRUE(built.is_err());
    EXPECT_EQ(built.unwrap_err().status, Status::AlreadyExists);
    EXPECT_EQ(built.unwrap_err().descriptor, 1u);
    EXPECT_EQ(set.index().counter_count(), 0u);
}

TEST(CounterTable, AcceptsTheKernelsLayout) {
    ours::CounterTable table{
        .magic = ours::COUNTER_TABLE_MAGIC,
        .version = ours::COUNTER_TABLE_VERSION,
        .cpu_count = 16,
        .counter_count = 49,
        .stride_bytes = 4096,
        .descriptors_offset = sizeof(ours::CounterTable),
    };
    auto const names_size = u64{4096};
    auto const counts_size = u64{16} * 4096;
    EXPECT_EQ(counters::check_table(table, names_size, counts_size), Status::Ok);

    auto refused = [&](auto const &change, u64 const names = names_size,
                       u64 const counts = counts_size) {
        auto broken = table;
        change(broken);
        return counters::check_table(broken, names, counts);
    };
    EXPECT_EQ(refused([](auto &t) { t.magic = 0; }), Status::InvArgs);
    EXPECT_EQ(refused([](auto &t) { t.version = 1; }), Status::InvArgs);
    EXPECT_EQ(refused([](auto &t) { t.cpu_count = 0; }), Status::InvArgs);
    EXPECT_EQ(refused([](auto &t) { t.counter_count = 0; }), Status::InvArgs);
    EXPECT_EQ(refused([](auto &t) { t.counter_count = counters::MAX_COUNTERS + 1; }),
              Status::InvArgs);
    EXPECT_EQ(refused([](auto &t) { t.stride_bytes = 0; }), Status::InvArgs);
    // The counts of a CPU must fit its stride.
    EXPECT_EQ(refused([](auto &t) { t.stride_bytes = 48 * 8; }, names_size, 16 * 48 * 8),
              Status::InvArgs);
    EXPECT_EQ(refused([](auto &t) { t.descriptors_offset = 0; }), Status::InvArgs);
    // The descriptors must lie inside the names' VMO, and the counts' VMO must be a stride a CPU.
    EXPECT_EQ(refused([](auto &) {}, sizeof(table) + (49 * 64) - 1), Status::InvArgs);
    EXPECT_EQ(refused([](auto &) {}, names_size, counts_size - 1), Status::InvArgs);
    EXPECT_EQ(refused([](auto &) {}, names_size, counts_size + 4096), Status::InvArgs);
}

/// The two VMOs of the kernel's layout as bytes: the table and |names| after it, and a stride a CPU.
struct Vmos {
    std::vector<std::byte> names;
    std::vector<std::byte> counts;

    explicit Vmos(std::vector<CounterDescriptor> const &descriptors, u32 const cpus = 2,
                  u32 const stride = 4096) {
        auto const table = ours::CounterTable{
            .magic = ours::COUNTER_TABLE_MAGIC,
            .version = ours::COUNTER_TABLE_VERSION,
            .cpu_count = cpus,
            .counter_count = static_cast<u32>(descriptors.size()),
            .stride_bytes = stride,
            .descriptors_offset = sizeof(ours::CounterTable),
        };
        names.resize(sizeof(table) + (descriptors.size() * sizeof(CounterDescriptor)));
        std::ranges::copy(std::as_bytes(std::span{&table, 1}), names.begin());
        std::ranges::copy(std::as_bytes(std::span{descriptors}), names.begin() + sizeof(table));
        counts.resize(usize{cpus} * stride);
    }
};

TEST(CounterLayout, ReadsTheTableAndTheDescriptorsFromTheTwoVmos) {
    auto const descriptors = standard();
    Vmos vmos(descriptors);
    auto const layout = counters::read_layout(vmos.names, vmos.counts);
    ASSERT_TRUE(layout.is_ok());
    EXPECT_EQ(layout.unwrap().table.cpu_count, 2u);
    EXPECT_EQ(layout.unwrap().table.counter_count, descriptors.size());
    ASSERT_EQ(layout.unwrap().descriptors.size(), descriptors.size());
    EXPECT_EQ(std::string_view{layout.unwrap().descriptors[2].name}, "dispatcher.vmo.create");
    EXPECT_EQ(layout.unwrap().descriptors[4].type, descriptors[4].type);

    // What it hands back builds the tree the descriptors do.
    Index index;
    EXPECT_TRUE(index.build(layout.unwrap().descriptors).is_ok());
    EXPECT_EQ(index.counter_count(), descriptors.size());
}

TEST(CounterLayout, RefusesWhatTheTableDoesNotHold) {
    auto const descriptors = standard();
    auto refusal = [&](auto const &change) {
        Vmos vmos(descriptors);
        change(vmos);
        return counters::read_layout(vmos.names, vmos.counts);
    };
    auto status = [](auto const &result) {
        if (result.is_ok()) {
            return Status::Ok;
        }
        return result.unwrap_err();
    };
    // No room for the table, a table that is wrong, and a counts' VMO that is not a stride a CPU.
    EXPECT_EQ(status(refusal([](Vmos &v) { v.names.resize(sizeof(ours::CounterTable) - 1); })),
              Status::InvArgs);
    EXPECT_EQ(status(refusal([](Vmos &v) { v.names[0] ^= std::byte{0xFF}; })), Status::InvArgs);
    EXPECT_EQ(status(refusal([](Vmos &v) { v.counts.pop_back(); })), Status::InvArgs);
    // The descriptors the table counts must all be there.
    EXPECT_EQ(status(refusal([](Vmos &v) { v.names.pop_back(); })), Status::InvArgs);
}

/// The descriptors the generated enum describes, in its order.
auto generated_descriptors() -> std::vector<CounterDescriptor> {
    auto result = std::vector<CounterDescriptor>{};
    for (auto const &counter: counters::COUNTER_INFOS) {
        result.push_back(descriptor(counter.name, counter.type));
    }
    return result;
}

TEST(CounterIds, EveryEnumeratorIsACounterOfTheTree) {
    auto const names = generated_descriptors();
    Index index;
    // The generator already refused names that cannot be a tree; this is the library agreeing.
    ASSERT_TRUE(index.build(names).is_ok());
    EXPECT_EQ(index.counter_count(), counters::COUNTER_COUNT);

    for (auto const number: std::views::iota(u32{0}, counters::COUNTER_COUNT)) {
        auto const &info = counters::info(static_cast<counters::Counter>(number));
        auto const counter = counter_of(index, info.name);
        ASSERT_TRUE(counter.is_some()) << info.name;
        EXPECT_EQ(counter->type(), info.type) << info.name;
        // The descriptors above are in the enumerators' order, so the counter is the enumerator.
        EXPECT_EQ(counter->index(), number) << info.name;
    }

    // The tree numbers its counters in that order too, which is what lets the generator sort by
    // segment and a group be a run of enumerators.
    auto rank = u32{0};
    for (auto const counter: index.root().counters()) {
        EXPECT_EQ(counter.index(), rank);
        rank += 1;
    }
    EXPECT_EQ(rank, counters::COUNTER_COUNT);
}

TEST(CounterIds, TheKernelsCountersAreThere) {
    EXPECT_EQ(counters::info(counters::Counter::DispatcherVmoCreate).name, "dispatcher.vmo.create");
    EXPECT_EQ(counters::info(counters::Counter::ScheduleSteals).name, "schedule.steals");
    EXPECT_EQ(counters::info(counters::Counter::ScheduleStealMaxNs).type, CounterType::Max);
}
} // namespace
