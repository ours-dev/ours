/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "../codec.hpp"
#include "../frame.hpp"
#include <gtest/gtest.h>

namespace {
using lz4::BlockSize;
using lz4::BlockWord;
using lz4::Checksum;
using lz4::Header;
using Bytes = std::vector<u8>;

auto bytes_of(std::string_view const text) -> Bytes {
    return {text.begin(), text.end()};
}

/// A header with |flags| and |sizes|, then |rest|, whose own checksum is right.
auto header_of(u8 const flags, u8 const sizes, Bytes const &rest = {}) -> Bytes {
    auto header = Bytes{0x04, 0x22, 0x4D, 0x18, flags, sizes};
    header.insert(header.end(), rest.begin(), rest.end());
    header.push_back(static_cast<u8>(Checksum::of(std::span{header}.subspan(4)) >> 8));
    return header;
}

/// What parse() finds wrong with |bytes|, empty when nothing is.
auto wrong_with(Bytes const &bytes) -> std::string {
    auto const header = Header::parse(bytes);
    if (header.is_ok()) {
        return {};
    }
    return std::string{header.unwrap_err()};
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Checksum, IsXxh32) {
    EXPECT_EQ(Checksum::of({}), 0x02CC5D05U);
    EXPECT_EQ(Checksum::of(bytes_of("abc")), 0x32D153FFU);
}

TEST(Checksum, TakesPiecesOfAnySize) {
    auto const bytes = bytes_of("Nobody inspects the spammish repetition, or so they say.");
    for (auto size = usize{1}; size <= bytes.size(); ++size) {
        auto checksum = Checksum{};
        for (auto rest = std::span{bytes}; !rest.empty();) {
            auto const piece = rest.first(std::min(size, rest.size()));
            checksum.update(piece);
            rest = rest.subspan(piece.size());
        }
        EXPECT_EQ(checksum.finish(), Checksum::of(bytes)) << size;
        EXPECT_EQ(checksum.finish(), Checksum::of(bytes)) << size;
    }
}

TEST(BlockSize, IsOneOfFour) {
    for (auto const code: {4U, 5U, 6U, 7U}) {
        auto const size = BlockSize::from_code(code);
        EXPECT_EQ(size->code(), code);
        EXPECT_EQ(BlockSize::from_bytes(size->bytes())->code(), code);
    }
    EXPECT_EQ(BlockSize::from_code(4)->bytes(), 64U << 10);
    EXPECT_EQ(BlockSize::DEFAULT.bytes(), 256U << 10);
    EXPECT_EQ(BlockSize::from_code(7)->bytes(), 4U << 20);
    EXPECT_TRUE(BlockSize::from_code(3).is_none());
    EXPECT_TRUE(BlockSize::from_code(8).is_none());
    EXPECT_TRUE(BlockSize::from_bytes(0).is_none());
    EXPECT_TRUE(BlockSize::from_bytes((64 << 10) + 1).is_none());
    EXPECT_TRUE(BlockSize::from_bytes(16 << 20).is_none());
}

TEST(Header, IsTheOneOtherSystemsWrite) {
    // Those lz4 1.10.0 writes for -B4 to -B7.
    struct Case {
        u32 code;
        u8 sizes;
        u8 checksum;
    };
    for (auto const &[code, sizes, checksum]:
         {Case{4, 0x40, 0xA7}, Case{5, 0x50, 0x08}, Case{6, 0x60, 0x85}, Case{7, 0x70, 0xB9}}) {
        auto const written = Header::encode(*BlockSize::from_code(code));
        auto const bytes = Bytes{written.begin(), written.end()};
        EXPECT_EQ(bytes, (Bytes{0x04, 0x22, 0x4D, 0x18, 0x64, sizes, checksum}));
        EXPECT_EQ(Header::whole_size(written), bytes.size());

        auto const header = Header::parse(bytes).unwrap();
        EXPECT_EQ(header.block_size.code(), code);
        EXPECT_FALSE(header.has_block_checksums);
        EXPECT_TRUE(header.has_content_checksum);
        EXPECT_TRUE(header.content_size.is_none());
    }
}

TEST(Header, SaysWhatElseTheFrameHas) {
    auto const plain = Header::parse(header_of(0x60, 0x40)).unwrap();
    EXPECT_FALSE(plain.has_block_checksums);
    EXPECT_FALSE(plain.has_content_checksum);

    auto const full = header_of(0x7C, 0x70, {8, 7, 6, 5, 4, 3, 2, 1});
    EXPECT_EQ(Header::whole_size(std::span{full}.first<Header::MIN_SIZE>()), full.size());
    auto const header = Header::parse(full).unwrap();
    EXPECT_TRUE(header.has_block_checksums);
    EXPECT_TRUE(header.has_content_checksum);
    EXPECT_EQ(*header.content_size, 0x0102030405060708U);
}

TEST(Header, SaysWhyItCannotBeRead) {
    constexpr auto NO_FRAME = "it is not an LZ4 frame";
    constexpr auto SHORT = "it ends before its frame does";
    constexpr auto DAMAGED = "the header of its frame is damaged";
    constexpr auto LATER = "its frame is of a later format";
    auto const right = header_of(0x6C, 0x40, Bytes(8, 0));
    for (auto size = usize{0}; size < right.size(); ++size) {
        auto const cut = Bytes{right.begin(), right.begin() + static_cast<isize>(size)};
        EXPECT_EQ(wrong_with(cut), size < 4 ? NO_FRAME : SHORT) << size;
    }
    for (auto at = usize{0}; at < right.size(); ++at) {
        auto wrong = right;
        wrong[at] ^= 0x10;
        // The bit in the flags is of the block checksums, so the header is as long as before.
        EXPECT_EQ(wrong_with(wrong), at < 4 ? NO_FRAME : DAMAGED) << at;
    }
    EXPECT_EQ(wrong_with(bytes_of("some text")), NO_FRAME);
    for (auto const flags: {0xA0, 0x20, 0x62}) {
        EXPECT_EQ(wrong_with(header_of(static_cast<u8>(flags), 0x40)), LATER) << flags;
    }
    for (auto const sizes: {0xC0, 0x41, 0x30}) {
        EXPECT_EQ(wrong_with(header_of(0x60, static_cast<u8>(sizes))), LATER) << sizes;
    }
    EXPECT_EQ(wrong_with(header_of(0x44, 0x40)),
              "its blocks depend on each other, which this lz4 cannot read");
    auto const with_dictionary = header_of(0x69, 0x40, Bytes(12, 1));
    EXPECT_EQ(Header::whole_size(std::span{with_dictionary}.first<Header::MIN_SIZE>()),
              Header::MAX_SIZE);
    EXPECT_EQ(wrong_with(with_dictionary), "it needs a dictionary, which this lz4 cannot read");
}

TEST(BlockWord, SaysHowLongABlockIsAndWhetherItIsStored) {
    EXPECT_EQ((BlockWord{.size = 0x012345, .is_stored = false}.encode()),
              (std::array<u8, 4>{0x45, 0x23, 0x01, 0x00}));
    EXPECT_EQ((BlockWord{.size = 3, .is_stored = true}.encode()),
              (std::array<u8, 4>{0x03, 0x00, 0x00, 0x80}));
    auto const word = BlockWord::decode(std::array<u8, 4>{0x45, 0x23, 0x01, 0x80});
    EXPECT_EQ(word.size, 0x012345U);
    EXPECT_TRUE(word.is_stored);
}

TEST(BlockWord, TellsTheEndFromAStoredBlockOfNothing) {
    EXPECT_EQ(BlockWord::end().encode(), (std::array<u8, 4>{}));
    EXPECT_TRUE(BlockWord::decode(std::array<u8, 4>{}).is_end());
    EXPECT_FALSE(BlockWord::decode(std::array<u8, 4>{0, 0, 0, 0x80}).is_end());
    EXPECT_FALSE(BlockWord::decode(std::array<u8, 4>{1, 0, 0, 0}).is_end());
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
