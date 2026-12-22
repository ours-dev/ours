/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The counters directory's content: what an Open walks to, what a Read of a counter and of a
// group says, and how a directory lists. The handler is called as the Server calls it, without
// the Server, since the Server's own checks have tests of their own.
#include <ours/counters.hpp>

#include <array>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <cstring>

#include <counters/counter_set.hpp>
#include <counters/table.hpp>
#include <counters_service/handler.hpp>
#include <gtest/gtest.h>
#include <ioservice/server.hpp>
#include <prot/io.hpp>

namespace {
using counters_service::Handler;
using ioservice::ObjectKind;
using ours::CounterDescriptor;
using ours::CounterType;
using ours::Status;
using prot::io::DirentType;
using prot::io::Flags;

constexpr auto READ_ONLY = Flags::PermConnect | Flags::PermReadBytes | Flags::PermEnumerate |
                           Flags::PermTraverse | Flags::PermGetAttributes;

auto descriptor(std::string_view const name, CounterType const type) -> CounterDescriptor {
    CounterDescriptor result{};
    std::memcpy(result.name, name.data(), name.size());
    result.type = type;
    return result;
}

/// What a call that answered at once said; the call fails the test when it did not answer at once.
template <typename Result>
auto done(ioservice::Answer<Result> const &answer) -> Result {
    EXPECT_TRUE(std::holds_alternative<ioservice::Done<Result>>(answer));
    return std::get<ioservice::Done<Result>>(answer).result;
}

class HandlerTest: public ::testing::Test {
  protected:
    static constexpr auto CPUS = u32{3};
    static constexpr auto SLOTS = u32{5};

    // Counter 0 schedule.steals, 1 schedule.steal_ns, 2 dispatcher.vmo.create,
    // 3 dispatcher.vmo.destroy, 4 idle.halts.
    HandlerTest()
        : m_descriptors{descriptor("schedule.steals", CounterType::Sum),
                        descriptor("schedule.steal_ns", CounterType::Sum),
                        descriptor("dispatcher.vmo.create", CounterType::Sum),
                        descriptor("dispatcher.vmo.destroy", CounterType::Sum),
                        descriptor("idle.halts", CounterType::Sum)}
        , m_handler(m_counters) {
        auto const layout = counters::Layout{
            .table = {.magic = ours::COUNTER_TABLE_MAGIC,
                      .version = ours::COUNTER_TABLE_VERSION,
                      .cpu_count = CPUS,
                      .counter_count = static_cast<u32>(m_descriptors.size()),
                      .stride_bytes = SLOTS * sizeof(i64),
                      .descriptors_offset = sizeof(ours::CounterTable)},
            .descriptors = m_descriptors,
        };
        EXPECT_TRUE(m_counters.build(layout, std::as_bytes(std::span{m_words})).is_ok());
    }

    auto set(u32 const cpu, u32 const counter, i64 const value) -> void {
        m_words[(cpu * SLOTS) + counter] = value;
    }

    auto open(ustl::Option<u64> const directory, std::string_view const path,
              Flags const flags = READ_ONLY) -> ioservice::OpenResult {
        return done(m_handler.open(0, directory, path, flags, TICKET));
    }

    /// The cookie of the object |path| names from the root, which must open as |kind|.
    auto cookie_of(std::string_view const path, ObjectKind const kind) -> u64 {
        auto const opened = open(ustl::none(), path);
        EXPECT_TRUE(opened.is_ok()) << path;
        if (opened.is_err()) {
            return 0;
        }
        EXPECT_EQ(opened.unwrap().kind, kind) << path;
        return opened.unwrap().cookie;
    }

    auto read(u64 const cookie, u64 const offset = 0, u64 const count = 4096) -> std::string {
        auto const result = done(m_handler.read(0, cookie, offset, count, TICKET));
        EXPECT_TRUE(result.is_ok());
        if (result.is_err()) {
            return "<error>";
        }
        auto const bytes = result.unwrap();
        return std::string{reinterpret_cast<char const *>(bytes.data()), bytes.size()};
    }

    struct Listed {
        std::vector<std::pair<std::string, DirentType>> entries;
        u64 next;
    };

    /// The entries one ReadDirents of |max_bytes| from |cursor| lists.
    auto list(u64 const cookie, u64 const cursor, u64 const max_bytes = 4096)
        -> ustl::Result<Listed, Status> {
        auto const result = done(m_handler.read_dirents(0, cookie, cursor, max_bytes, TICKET));
        if (result.is_err()) {
            return ustl::err(result.unwrap_err());
        }
        auto listed = Listed{.entries = {}, .next = result.unwrap().next};
        EXPECT_LE(result.unwrap().dirents.size(), max_bytes);
        prot::io::DirentReader reader(result.unwrap().dirents);
        while (true) {
            auto const entry = reader.next();
            EXPECT_TRUE(entry.is_ok());
            if (entry.is_err() || entry.unwrap().is_none()) {
                break;
            }
            listed.entries.emplace_back(std::string{entry.unwrap()->name}, entry.unwrap()->type);
        }
        return ustl::ok(std::move(listed));
    }

    static constexpr auto TICKET = ioservice::Ticket{.connection = {}, .serial = 1};

    std::array<i64, CPUS * SLOTS> m_words{};
    std::array<CounterDescriptor, 5> m_descriptors;
    counters::CounterSet m_counters;
    Handler m_handler;
};

using Entry = std::pair<std::string, DirentType>;

TEST_F(HandlerTest, OpensTheDirectoryItIsAddedAt) {
    auto const opened = open(ustl::none(), ".");
    ASSERT_TRUE(opened.is_ok());
    EXPECT_EQ(opened.unwrap().kind, ObjectKind::Directory);
}

TEST_F(HandlerTest, WalksAPathToAGroupAndToACounter) {
    auto const group = cookie_of("schedule", ObjectKind::Directory);
    auto const counter = cookie_of("schedule/steals", ObjectKind::File);
    auto const deep = cookie_of("dispatcher/vmo/create", ObjectKind::File);
    EXPECT_NE(group, counter);
    EXPECT_NE(counter, deep);

    // From a directory opened earlier the path is walked from there.
    auto const relative = open(ustl::some(group), "steals");
    ASSERT_TRUE(relative.is_ok());
    EXPECT_EQ(relative.unwrap().cookie, counter);
    auto const vmo = cookie_of("dispatcher/vmo", ObjectKind::Directory);
    auto const below = open(ustl::some(vmo), "create");
    ASSERT_TRUE(below.is_ok());
    EXPECT_EQ(below.unwrap().cookie, deep);
    auto const aside =
        open(ustl::some(cookie_of("dispatcher", ObjectKind::Directory)), "vmo/create");
    ASSERT_TRUE(aside.is_ok());
    EXPECT_EQ(aside.unwrap().cookie, deep);
}

TEST_F(HandlerTest, OpensTheFileThatReadsAGroup) {
    cookie_of(".group", ObjectKind::File);
    cookie_of("schedule/.group", ObjectKind::File);
    cookie_of("dispatcher/vmo/.group", ObjectKind::File);
    // It is a file of its own and not the directory's cookie.
    EXPECT_NE(cookie_of("schedule/.group", ObjectKind::File),
              cookie_of("schedule", ObjectKind::Directory));
    auto const group = cookie_of("schedule", ObjectKind::Directory);
    auto const from = open(ustl::some(group), ".group");
    ASSERT_TRUE(from.is_ok());
    EXPECT_EQ(from.unwrap().kind, ObjectKind::File);
}

TEST_F(HandlerTest, RefusesWhatIsNotThere) {
    auto refused = [&](std::string_view const path, Status const status) {
        auto const opened = open(ustl::none(), path);
        ASSERT_TRUE(opened.is_err()) << path;
        EXPECT_EQ(opened.unwrap_err(), status) << path;
    };
    refused("nope", Status::NotFound);
    refused("schedule/nope", Status::NotFound);
    // The names of a counter are the tree's, and a prefix of characters is not one.
    refused("sched", Status::NotFound);
    // Below a counter, or a group file, there is nothing.
    refused("idle/halts/more", Status::NotDir);
    refused("idle/halts/.group", Status::NotDir);
    refused("schedule/.group/x", Status::NotDir);
    // The dotted spelling is the kernel's name, and in a path a dot is part of one segment.
    refused("schedule.steals", Status::NotFound);
}

TEST_F(HandlerTest, RefusesAnythingButReading) {
    for (auto const flags: {Flags::PermWriteBytes, Flags::PermExecute, Flags::PermUpdateAttributes,
                            Flags::PermModifyDirectory}) {
        for (auto const path: {".", "schedule", "schedule/steals", ".group"}) {
            auto const opened = open(ustl::none(), path, READ_ONLY | flags);
            ASSERT_TRUE(opened.is_err()) << path;
            EXPECT_EQ(opened.unwrap_err(), Status::AccessDenied) << path;
        }
    }
}

TEST_F(HandlerTest, WillNotWalkFromAFile) {
    auto const file = cookie_of("schedule/steals", ObjectKind::File);
    auto const opened = open(ustl::some(file), ".");
    ASSERT_TRUE(opened.is_err());
    EXPECT_EQ(opened.unwrap_err(), Status::NotDir);
}

TEST_F(HandlerTest, ReadsTheCurrentValueOfACounter) {
    auto const steals = cookie_of("schedule/steals", ObjectKind::File);
    EXPECT_EQ(read(steals), "0\n");
    set(0, 0, 10);
    set(2, 0, 5);
    EXPECT_EQ(read(steals), "15\n");
    set(1, 0, -3);
    EXPECT_EQ(read(steals), "12\n");
}

TEST_F(HandlerTest, ReadsFromAnOffsetAndStopsAtTheEnd) {
    set(0, 0, 1234);
    auto const steals = cookie_of("schedule/steals", ObjectKind::File);
    EXPECT_EQ(read(steals, 0, 3), "123");
    EXPECT_EQ(read(steals, 3, 100), "4\n");
    EXPECT_EQ(read(steals, 5, 100), "");
    EXPECT_EQ(read(steals, 999, 100), "");
    EXPECT_EQ(read(steals, 0, 0), "");
}

TEST_F(HandlerTest, ReadsAGroupAsOneLinePerCounterNamedFromTheGroup) {
    set(0, 1, 99);
    set(0, 0, 10);
    set(1, 0, 5);
    set(2, 2, 7);
    EXPECT_EQ(read(cookie_of("schedule/.group", ObjectKind::File)), "steal_ns 99\nsteals 15\n");
    EXPECT_EQ(read(cookie_of("dispatcher/.group", ObjectKind::File)),
              "vmo.create 7\nvmo.destroy 0\n");
    EXPECT_EQ(read(cookie_of("dispatcher/vmo/.group", ObjectKind::File)), "create 7\ndestroy 0\n");
    EXPECT_EQ(read(cookie_of(".group", ObjectKind::File)),
              "dispatcher.vmo.create 7\ndispatcher.vmo.destroy 0\nidle.halts 0\n"
              "schedule.steal_ns 99\nschedule.steals 15\n");
}

TEST_F(HandlerTest, ReadsAGroupFromAnOffset) {
    set(0, 0, 15);
    auto const group = cookie_of("schedule/.group", ObjectKind::File);
    // "steal_ns 0\n" is 11 bytes, so the second line starts at 11.
    EXPECT_EQ(read(group, 11, 100), "steals 15\n");
    EXPECT_EQ(read(group, 0, 5), "steal");
}

TEST_F(HandlerTest, ListsAGroupsChildrenAndItsGroupFile) {
    auto const listed = list(cookie_of(".", ObjectKind::Directory), 0);
    ASSERT_TRUE(listed.is_ok());
    EXPECT_EQ(listed.unwrap().entries, (std::vector<Entry>{{"dispatcher", DirentType::Directory},
                                                           {"idle", DirentType::Directory},
                                                           {"schedule", DirentType::Directory},
                                                           {".group", DirentType::File}}));
    EXPECT_EQ(listed.unwrap().next, 4u);

    auto const schedule = list(cookie_of("schedule", ObjectKind::Directory), 0);
    ASSERT_TRUE(schedule.is_ok());
    EXPECT_EQ(schedule.unwrap().entries, (std::vector<Entry>{{"steal_ns", DirentType::File},
                                                             {"steals", DirentType::File},
                                                             {".group", DirentType::File}}));
}

TEST_F(HandlerTest, ContinuesAListingWhereItStopped) {
    auto const root = cookie_of(".", ObjectKind::Directory);
    // One dirent of "dispatcher" is 10 + 10 bytes, "idle" 14: room for the first and not the
    // second, then for the second and the third.
    auto const first = list(root, 0, 24);
    ASSERT_TRUE(first.is_ok());
    EXPECT_EQ(first.unwrap().entries, (std::vector<Entry>{{"dispatcher", DirentType::Directory}}));
    EXPECT_EQ(first.unwrap().next, 1u);

    auto const second = list(root, first.unwrap().next, 100);
    ASSERT_TRUE(second.is_ok());
    EXPECT_EQ(second.unwrap().entries, (std::vector<Entry>{{"idle", DirentType::Directory},
                                                           {"schedule", DirentType::Directory},
                                                           {".group", DirentType::File}}));
    EXPECT_EQ(second.unwrap().next, 4u);

    // Past the last entry the listing is done, and says nothing.
    auto const end = list(root, second.unwrap().next);
    ASSERT_TRUE(end.is_ok());
    EXPECT_TRUE(end.unwrap().entries.empty());
    EXPECT_EQ(end.unwrap().next, 4u);
}

TEST_F(HandlerTest, WillNotListWhatDoesNotFitEvenOnce) {
    auto const root = cookie_of(".", ObjectKind::Directory);
    auto const listed = list(root, 0, 19);
    ASSERT_TRUE(listed.is_err());
    EXPECT_EQ(listed.unwrap_err(), Status::BufferTooSmall);
}

TEST_F(HandlerTest, KeepsReadingAndListingToTheirOwnKinds) {
    auto const file = cookie_of("schedule/steals", ObjectKind::File);
    auto const group_file = cookie_of("schedule/.group", ObjectKind::File);
    auto const directory = cookie_of("schedule", ObjectKind::Directory);

    auto const listed = list(file, 0);
    ASSERT_TRUE(listed.is_err());
    EXPECT_EQ(listed.unwrap_err(), Status::NotDir);
    auto const listed_group = list(group_file, 0);
    ASSERT_TRUE(listed_group.is_err());
    EXPECT_EQ(listed_group.unwrap_err(), Status::NotDir);

    auto const read_directory = done(m_handler.read(0, directory, 0, 10, TICKET));
    ASSERT_TRUE(read_directory.is_err());
    EXPECT_EQ(read_directory.unwrap_err(), Status::NotFile);
}

TEST_F(HandlerTest, HasNoMemoryToLendAndClonesToTheSameObject) {
    auto const file = cookie_of("schedule/steals", ObjectKind::File);
    auto const vmo = done(m_handler.get_backing_memory(0, file, prot::io::VmoFlags{}, TICKET));
    ASSERT_TRUE(vmo.is_err());
    EXPECT_EQ(vmo.unwrap_err(), Status::NotSupported);

    auto const cloned = m_handler.clone(0, file);
    ASSERT_TRUE(cloned.is_ok());
    EXPECT_EQ(cloned.unwrap(), file);
    m_handler.release(0, file);
    // A cookie holds nothing, so one that was released reads like any other.
    EXPECT_EQ(read(file), "0\n");
}
} // namespace
