/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <vector>

#include "../server.hpp"
#include <fake_kernel.hpp>
#include <gtest/gtest.h>
#include <prot/io.hpp>
#include <wire/wire.hpp>

namespace {
using memfs::PAGE_SIZE;
using ours::Status;
using ours::Uandle;
using prot::io::Flags;

constexpr auto CAPACITY = 4 * PAGE_SIZE;
constexpr auto READ_WRITE = Flags::PermReadBytes | Flags::PermWriteBytes;
constexpr auto EVERYTHING = prot::io::PERM_READABLE | prot::io::PERM_WRITABLE;
constexpr auto TXID = u32{7};

/// The server on a real Loop over the fake kernel; the test is every client.
class ServerTest: public ::testing::Test {
  protected:
    ServerTest() {
        auto server_end = Uandle::Invalid;
        EXPECT_EQ(fake::kernel().channel_create(&m_outgoing, &server_end), Status::Ok);
        EXPECT_EQ(m_server.serve(server_end), Status::Ok);
        m_root = open(m_outgoing, "tmp", EVERYTHING);
    }

    static auto make_port() -> Uandle {
        fake::kernel().reset();
        auto port = Uandle::Invalid;
        EXPECT_EQ(fake::kernel().port_create(&port), Status::Ok);
        return port;
    }

    auto pump() -> void {
        EXPECT_EQ(m_loop.run(ours::Instant{0}), Status::TimeOut);
    }

    auto send(Uandle const channel, wire::Message const message) -> void {
        EXPECT_EQ(fake::kernel().channel_write(
                      channel, message.bytes.data(), static_cast<u32>(message.bytes.size()),
                      message.handles.data(), static_cast<u32>(message.handles.size())),
                  Status::Ok);
        pump();
    }

    /// The channel an Open of |path| on |directory| is answered on, whatever the answer.
    auto open(Uandle const directory, std::string_view const path, Flags const flags) -> Uandle {
        auto client = Uandle::Invalid;
        auto server_end = Uandle::Invalid;
        EXPECT_EQ(fake::kernel().channel_create(&client, &server_end), Status::Ok);
        auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
        auto handles = std::array<Uandle, 1>{};
        send(directory, prot::io::encode_open(bytes, handles,
                                              {.flags = flags, .path = path, .object = server_end})
                            .unwrap());
        return client;
    }

    /// The next message on |channel|, in m_reply.
    auto receive(Uandle const channel) -> wire::Message {
        auto num_bytes = u32{0};
        auto num_handles = u32{0};
        EXPECT_EQ(fake::kernel().channel_read(channel, m_reply.data(), nullptr,
                                              static_cast<u32>(m_reply.size()), 0, &num_bytes,
                                              &num_handles),
                  Status::Ok);
        return {.bytes = std::span{m_reply}.first(num_bytes), .handles = {}};
    }

    /// What an Open answered: Ok when the channel is served, the epitaph's status otherwise.
    auto answer(Uandle const channel) -> Status {
        if (!fake::kernel().peer_closed(channel)) {
            return Status::Ok;
        }
        if (fake::kernel().queued_messages(channel) == 0) {
            return Status::PeerClosed;
        }
        return wire::decode_epitaph(receive(channel)).unwrap();
    }

    auto try_open(Uandle const directory, std::string_view const path, Flags const flags)
        -> Status {
        auto const channel = open(directory, path, flags);
        auto const status = answer(channel);
        hang_up(channel);
        return status;
    }

    auto hang_up(Uandle const channel) -> void {
        EXPECT_EQ(fake::kernel().uandle_close(channel), Status::Ok);
        pump();
    }

    auto write(Uandle const file, std::string_view const text) -> prot::io::WriteReply {
        auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
        send(file, prot::io::encode_write(
                       bytes, {.txid = TXID,
                               .data = {reinterpret_cast<u8 const *>(text.data()), text.size()}})
                       .unwrap());
        return prot::io::decode_write_reply(receive(file), TXID).unwrap();
    }

    auto read(Uandle const file, u64 const count = prot::io::MAX_TRANSFER_SIZE)
        -> prot::io::ReadReply {
        auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
        send(file, prot::io::encode_read(bytes, {.txid = TXID, .count = count}).unwrap());
        return prot::io::decode_read_reply(receive(file), TXID).unwrap();
    }

    auto text(Uandle const file) -> std::string {
        auto const reply = read(file);
        EXPECT_EQ(reply.status, Status::Ok);
        return {reinterpret_cast<char const *>(reply.data.data()), reply.data.size()};
    }

    auto unlink(Uandle const directory, std::string_view const path) -> Status {
        auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
        send(directory, prot::io::encode_unlink(bytes, {.txid = TXID, .path = path}).unwrap());
        return wire::decode_reply_status(receive(directory), prot::io::UNLINK, TXID).unwrap();
    }

    auto dirents(Uandle const directory, u64 const max_bytes) -> prot::io::ReadDirentsReply {
        auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
        send(directory,
             prot::io::encode_read_dirents(bytes, {.txid = TXID, .max_bytes = max_bytes}).unwrap());
        return prot::io::decode_read_dirents_reply(receive(directory), TXID).unwrap();
    }

    /// Makes the file |path| holding |contents|.
    auto make_file(std::string_view const path, std::string_view const contents) -> void {
        auto const file = open(m_root, path, READ_WRITE | Flags::FlagMustCreate);
        EXPECT_EQ(write(file, contents).status, Status::Ok);
        hang_up(file);
    }

    auto make_directory(std::string_view const path) -> void {
        EXPECT_EQ(try_open(m_root, path, Flags::ProtocolDirectory | Flags::FlagMustCreate),
                  Status::Ok);
    }

    std::array<u8, wire::MAX_MESSAGE_BYTES> m_reply{};
    std::array<loop::Slot, memfs::Server::SLOTS> m_slots{};
    loop::Loop m_loop{make_port(), m_slots};
    memfs::Server m_server{m_loop, CAPACITY};
    Uandle m_outgoing = Uandle::Invalid;
    /// A connection to the exposed directory, with every right it is served with.
    Uandle m_root = Uandle::Invalid;
};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST_F(ServerTest, AFileIsMadeWrittenAndReadThroughAnotherConnection) {
    auto const file = open(m_root, "f", READ_WRITE | Flags::FlagMaybeCreate);
    EXPECT_EQ(write(file, "one ").actual, 4U);
    EXPECT_EQ(write(file, "two").actual, 3U);

    auto const reader = open(m_root, "f", Flags::PermReadBytes);
    EXPECT_EQ(read(reader, 4).data.size(), 4U);
    EXPECT_EQ(text(reader), "two");
    EXPECT_EQ(text(reader), "");
}

TEST_F(ServerTest, DirectoriesNest) {
    make_directory("a");
    make_directory("a/b");
    make_file("a/b/f", "deep");
    auto const inner = open(m_root, "a/b", EVERYTHING);
    EXPECT_EQ(text(open(inner, "f", Flags::PermReadBytes)), "deep");
    EXPECT_EQ(try_open(m_root, "a/b/f/x", Flags::PermReadBytes), Status::NotDir);
    EXPECT_EQ(try_open(m_root, "a/gone/f", READ_WRITE | Flags::FlagMaybeCreate), Status::NotFound);
}

TEST_F(ServerTest, CreatingSaysWhenTheNameIsTaken) {
    make_file("f", "kept");
    make_directory("d");
    EXPECT_EQ(try_open(m_root, "f", READ_WRITE | Flags::FlagMustCreate), Status::AlreadyExists);
    EXPECT_EQ(try_open(m_root, "d", Flags::FlagMustCreate), Status::AlreadyExists);
    EXPECT_EQ(try_open(m_root, ".", Flags::FlagMustCreate), Status::AlreadyExists);
    EXPECT_EQ(text(open(m_root, "f", READ_WRITE | Flags::FlagMaybeCreate)), "kept");
    EXPECT_EQ(try_open(m_root, "gone", Flags::PermReadBytes), Status::NotFound);
}

TEST_F(ServerTest, AFileNamedAsTheExposedDirectoryIsAFile) {
    make_file("tmp", "just a name");
    EXPECT_EQ(text(open(m_root, "tmp", Flags::PermReadBytes)), "just a name");
}

TEST_F(ServerTest, AnOpenThatNamesAnotherKindIsRefused) {
    make_file("f", "");
    make_directory("d");
    EXPECT_EQ(try_open(m_root, "f", Flags::ProtocolDirectory), Status::NotDir);
    EXPECT_EQ(try_open(m_root, "d", Flags::ProtocolFile), Status::NotFile);
    EXPECT_EQ(try_open(m_root, "d", Flags::ProtocolSymlink), Status::BadType);
    EXPECT_EQ(try_open(m_root, "f", Flags::ProtocolSymlink), Status::BadType);
}

TEST_F(ServerTest, WhatAnOpenAsksForAndIsNotServedIsRefused) {
    for (auto const flag: {Flags::ProtocolNode, Flags::FlagSendRepresentation, Flags::FileAppend,
                           Flags::FlagCreateAsUnnamedTemporary}) {
        EXPECT_EQ(try_open(m_root, "x", READ_WRITE | Flags::FlagMaybeCreate | flag),
                  Status::NotSupported);
    }
    EXPECT_EQ(try_open(m_root, "x", Flags::PermReadBytes), Status::NotFound);
    EXPECT_EQ(try_open(m_root, "../x", Flags::PermReadBytes), Status::BadPath);
}

TEST_F(ServerTest, ARefusedCreationMakesNothing) {
    EXPECT_EQ(try_open(m_root, "x",
                       READ_WRITE | Flags::ProtocolDirectory | Flags::FlagMaybeCreate |
                           Flags::FileTruncate),
              Status::InvArgs);
    EXPECT_EQ(try_open(m_root, "x", Flags::ProtocolSymlink | Flags::FlagMaybeCreate),
              Status::BadType);
    EXPECT_EQ(try_open(m_root, "x", Flags::PermReadBytes), Status::NotFound);
}

TEST_F(ServerTest, TruncatingEmptiesAFileAndNeedsTheRightToWrite) {
    make_file("f", "contents");
    EXPECT_EQ(try_open(m_root, "f", Flags::PermReadBytes | Flags::FileTruncate),
              Status::AccessDenied);
    EXPECT_EQ(try_open(m_root, ".", EVERYTHING | Flags::FileTruncate), Status::InvArgs);
    EXPECT_EQ(text(open(m_root, "f", Flags::PermReadBytes)), "contents");

    auto const emptied = open(m_root, "f", READ_WRITE | Flags::FileTruncate);
    EXPECT_EQ(text(emptied), "");
    EXPECT_EQ(try_open(m_root, "gone", READ_WRITE | Flags::FileTruncate), Status::NotFound);
}

TEST_F(ServerTest, AConnectionNeverOpensMoreThanItHolds) {
    make_file("f", "contents");
    auto const reader = open(m_root, ".", prot::io::PERM_READABLE);
    EXPECT_EQ(try_open(reader, "f", READ_WRITE), Status::AccessDenied);
    EXPECT_EQ(try_open(reader, "x", Flags::PermReadBytes | Flags::FlagMaybeCreate),
              Status::AccessDenied);
    EXPECT_EQ(try_open(reader, "f", Flags::PermExecute), Status::AccessDenied);
    auto const no_traverse = open(m_root, ".", Flags::PermReadBytes);
    EXPECT_EQ(try_open(no_traverse, "f", Flags::PermReadBytes), Status::AccessDenied);
    EXPECT_EQ(try_open(no_traverse, "gone", Flags::PermReadBytes), Status::AccessDenied);
    EXPECT_EQ(try_open(no_traverse, ".", Flags::PermReadBytes), Status::Ok);
}

TEST_F(ServerTest, ReadingAndWritingNeedTheirRights) {
    make_file("f", "contents");
    EXPECT_EQ(read(open(m_root, "f", Flags::PermWriteBytes)).status, Status::AccessDenied);
    EXPECT_EQ(write(open(m_root, "f", Flags::PermReadBytes), "x").status, Status::AccessDenied);
}

TEST_F(ServerTest, RemovingNeedsTheRightToModifyTheDirectory) {
    make_file("f", "contents");
    auto const reader = open(m_root, ".", prot::io::PERM_READABLE);
    EXPECT_EQ(unlink(reader, "f"), Status::AccessDenied);
    EXPECT_EQ(text(open(m_root, "f", Flags::PermReadBytes)), "contents");
    EXPECT_EQ(unlink(m_root, "f"), Status::Ok);
    EXPECT_EQ(unlink(m_root, "f"), Status::NotFound);
}

TEST_F(ServerTest, RemovingWalksItsPathAndSparesADirectoryWithEntries) {
    make_directory("d");
    make_file("d/f", "");
    EXPECT_EQ(unlink(m_root, "d"), Status::NotEmpty);
    EXPECT_EQ(unlink(m_root, "d/f"), Status::Ok);
    EXPECT_EQ(unlink(m_root, "d"), Status::Ok);
    EXPECT_EQ(unlink(m_root, "."), Status::BadPath);
    EXPECT_EQ(unlink(m_root, "../x"), Status::BadPath);
}

TEST_F(ServerTest, ARemovedFileIsStillTheOneItsConnectionOpened) {
    auto const old = open(m_root, "f", READ_WRITE | Flags::FlagMaybeCreate);
    write(old, "old");
    EXPECT_EQ(unlink(m_root, "f"), Status::Ok);
    make_file("f", "new");
    write(old, "er");
    EXPECT_EQ(text(open(m_root, "f", Flags::PermReadBytes)), "new");
    EXPECT_EQ(fake::kernel().open_vmos(), 2U);
    hang_up(old);
    EXPECT_EQ(fake::kernel().open_vmos(), 1U);
}

TEST_F(ServerTest, AWriteThatDoesNotFitIsCutThenRefused) {
    auto const file = open(m_root, "f", READ_WRITE | Flags::FlagMaybeCreate);
    auto const chunk = std::string(prot::io::MAX_TRANSFER_SIZE, 'x');
    auto written = u64{0};
    auto reply = write(file, chunk);
    while (reply.status == Status::Ok) {
        ASSERT_GT(reply.actual, 0U);
        written += reply.actual;
        reply = write(file, chunk);
    }
    EXPECT_EQ(reply.status, Status::NoSpace);
    EXPECT_EQ(written, CAPACITY);
}

TEST_F(ServerTest, AListingKeepsToTheBytesAskedForAndGoesOnWhereItStopped) {
    constexpr auto FILES = usize{40};
    for (auto i = usize{0}; i < FILES; ++i) {
        make_file(std::format("file-{}", i), "");
    }
    constexpr auto PAGE = u64{128};
    auto names = std::vector<std::string>{};
    auto const listing = open(m_root, ".", prot::io::PERM_READABLE);
    for (auto page = dirents(listing, PAGE); !page.dirents.empty(); page = dirents(listing, PAGE)) {
        ASSERT_LE(page.dirents.size(), PAGE);
        auto reader = prot::io::DirentReader(page.dirents);
        for (auto entry = reader.next().unwrap(); entry.is_some(); entry = reader.next().unwrap()) {
            names.emplace_back(entry->name);
        }
    }
    EXPECT_EQ(names.size(), FILES + 1);
    EXPECT_EQ(names.front(), ".");
    EXPECT_EQ(names.back(), std::format("file-{}", FILES - 1));

    // Too small for even the next entry, which is not the same as being done.
    EXPECT_EQ(dirents(open(m_root, ".", prot::io::PERM_READABLE), 4).status,
              Status::BufferTooSmall);
    EXPECT_EQ(dirents(open(m_root, ".", Flags::PermReadBytes), PAGE).status, Status::AccessDenied);
}

TEST_F(ServerTest, ACloneStartsAgainWithTheSameRights) {
    make_file("f", "contents");
    auto const reader = open(m_root, "f", Flags::PermReadBytes);
    EXPECT_EQ(text(reader), "contents");

    auto clone = Uandle::Invalid;
    auto server_end = Uandle::Invalid;
    ASSERT_EQ(fake::kernel().channel_create(&clone, &server_end), Status::Ok);
    auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
    auto handles = std::array<Uandle, 1>{};
    send(reader, prot::io::encode_clone(bytes, handles, {.request = server_end}).unwrap());
    EXPECT_EQ(text(clone), "contents");
    EXPECT_EQ(write(clone, "x").status, Status::AccessDenied);
}

TEST_F(ServerTest, CloseAnswersAndEndsTheConnection) {
    make_file("f", "");
    auto const file = open(m_root, "f", READ_WRITE);
    auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
    send(file, prot::io::encode_close(bytes, {.txid = TXID}).unwrap());
    EXPECT_EQ(prot::io::decode_close_reply(receive(file), TXID).unwrap().status, Status::Ok);
    EXPECT_TRUE(fake::kernel().peer_closed(file));
}

TEST_F(ServerTest, AFullTableRefusesAnOpenAndMakesNothing) {
    // The outgoing directory and m_root hold two of them.
    auto held = std::vector<Uandle>{};
    for (auto i = usize{2}; i < memfs::Server::MAX_CONNECTIONS; ++i) {
        held.push_back(open(m_root, ".", EVERYTHING));
        ASSERT_EQ(answer(held.back()), Status::Ok);
    }
    EXPECT_EQ(try_open(m_root, "x", READ_WRITE | Flags::FlagMaybeCreate), Status::NoResource);
    hang_up(held.back());
    EXPECT_EQ(try_open(m_root, "x", Flags::PermReadBytes), Status::NotFound);
    EXPECT_EQ(try_open(m_root, "x", READ_WRITE | Flags::FlagMaybeCreate), Status::Ok);
}

TEST_F(ServerTest, AFileIsNotEmptiedByAnOpenThatFails) {
    make_file("f", "contents");
    fake::kernel().fail_next_wait_async(Status::NoMemory);
    auto const refused = open(m_root, "f", READ_WRITE | Flags::FileTruncate);
    EXPECT_EQ(answer(refused), Status::NoMemory);
    EXPECT_EQ(text(open(m_root, "f", Flags::PermReadBytes)), "contents");
}

TEST_F(ServerTest, AConnectionTheLoopLosesLetsGoOfItsFile) {
    auto const file = open(m_root, "f", READ_WRITE | Flags::FlagMaybeCreate);
    write(file, "x");
    EXPECT_EQ(unlink(m_root, "f"), Status::Ok);
    EXPECT_EQ(fake::kernel().open_vmos(), 1U);

    // The wait for the message after this one is what fails.
    auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
    auto const message = prot::io::encode_read(bytes, {.txid = TXID, .count = 1}).unwrap();
    ASSERT_EQ(fake::kernel().channel_write(file, message.bytes.data(),
                                           static_cast<u32>(message.bytes.size()), nullptr, 0),
              Status::Ok);
    fake::kernel().fail_next_wait_async(Status::NoMemory);
    pump();
    EXPECT_TRUE(fake::kernel().peer_closed(file));
    EXPECT_EQ(fake::kernel().open_vmos(), 0U);
}

TEST_F(ServerTest, ARequestForTheOtherKindClosesTheConnectionAndWhatItCarried) {
    make_file("f", "");
    auto const file = open(m_root, "f", READ_WRITE);
    auto const inner = open(file, "x", Flags::PermReadBytes);
    EXPECT_TRUE(fake::kernel().peer_closed(file));
    EXPECT_TRUE(fake::kernel().peer_closed(inner));

    auto const directory = open(m_root, ".", EVERYTHING);
    auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
    send(directory, prot::io::encode_read(bytes, {.txid = TXID, .count = 1}).unwrap());
    EXPECT_TRUE(fake::kernel().peer_closed(directory));
}

TEST_F(ServerTest, NothingIsBackedByAVmoAClientMayHave) {
    make_file("f", "contents");
    auto const file = open(m_root, "f", READ_WRITE);
    auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
    send(file, prot::io::encode_get_backing_memory(
                   bytes, {.txid = TXID, .flags = prot::io::VmoFlags::Read})
                   .unwrap());
    EXPECT_EQ(prot::io::decode_get_backing_memory_reply(receive(file), TXID).unwrap().status,
              Status::NotSupported);
    EXPECT_EQ(text(file), "contents");
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
