/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "frame.hpp"

#include <algorithm>

#include "codec.hpp"

namespace lz4 {
namespace {
    using Why = std::string_view;

    constexpr auto MAGIC = u32{0x184D2204};

    /// Where a header has what, and what the bits of its flags are.
    constexpr auto FLAGS_AT = usize{4};
    constexpr auto SIZES_AT = usize{5};
    constexpr auto OPTIONAL_AT = usize{6};
    constexpr auto VERSION = u8{0b0100'0000};
    constexpr auto VERSION_MASK = u8{0b1100'0000};
    constexpr auto INDEPENDENT_BLOCKS = u8{1} << 5;
    constexpr auto BLOCK_CHECKSUMS = u8{1} << 4;
    constexpr auto CONTENT_SIZE = u8{1} << 3;
    constexpr auto CONTENT_CHECKSUM = u8{1} << 2;
    constexpr auto RESERVED = u8{1} << 1;
    constexpr auto DICTIONARY = u8{1} << 0;

    /// What the last byte of a header is, when |fields| are the bytes from its flags to there.
    auto header_checksum(std::span<u8 const> const fields) -> u8 {
        return static_cast<u8>(Checksum::of(fields) >> 8);
    }
} // namespace

auto BlockSize::from_bytes(u64 const bytes) -> ustl::Option<BlockSize> {
    for (auto const code: {4U, 5U, 6U, 7U}) {
        if (BlockSize{code}.bytes() == bytes) {
            return ustl::some(BlockSize{code});
        }
    }
    return ustl::NONE;
}

auto BlockSize::from_code(u32 const code) -> ustl::Option<BlockSize> {
    if (code < 4 || code > 7) {
        return ustl::NONE;
    }
    return ustl::some(BlockSize{code});
}

auto Header::encode(BlockSize const block_size) -> std::array<u8, MIN_SIZE> {
    auto header = std::array<u8, MIN_SIZE>{};
    std::ranges::copy(encode_u32(MAGIC), header.begin());
    header[FLAGS_AT] = VERSION | INDEPENDENT_BLOCKS | CONTENT_CHECKSUM;
    header[SIZES_AT] = static_cast<u8>(block_size.code() << 4);
    header[OPTIONAL_AT] = header_checksum(std::span{header}.subspan(FLAGS_AT, 2));
    return header;
}

auto Header::whole_size(std::span<u8 const, MIN_SIZE> const start) -> usize {
    auto size = MIN_SIZE;
    if ((start[FLAGS_AT] & CONTENT_SIZE) != 0) {
        size += sizeof(u64);
    }
    if ((start[FLAGS_AT] & DICTIONARY) != 0) {
        size += sizeof(u32);
    }
    return size;
}

auto Header::parse(std::span<u8 const> const bytes) -> ustl::Result<Header, Why> {
    if (bytes.size() < sizeof(MAGIC) || decode_u32(bytes.first<sizeof(MAGIC)>()) != MAGIC) {
        return ustl::err(Why{"it is not an LZ4 frame"});
    }
    if (bytes.size() < MIN_SIZE || bytes.size() < whole_size(bytes.first<MIN_SIZE>())) {
        return ustl::err(Why{"it ends before its frame does"});
    }
    auto const header = bytes.first(whole_size(bytes.first<MIN_SIZE>()));
    if (header.back() != header_checksum(header.subspan(FLAGS_AT, header.size() - FLAGS_AT - 1))) {
        return ustl::err(Why{"the header of its frame is damaged"});
    }

    auto const flags = header[FLAGS_AT];
    auto const block_size = BlockSize::from_code(header[SIZES_AT] >> 4);
    if ((flags & VERSION_MASK) != VERSION || (flags & RESERVED) != 0 || block_size.is_none() ||
        (header[SIZES_AT] & 0xF) != 0) {
        return ustl::err(Why{"its frame is of a later format"});
    }
    if ((flags & INDEPENDENT_BLOCKS) == 0) {
        return ustl::err(Why{"its blocks depend on each other, which this lz4 cannot read"});
    }
    if ((flags & DICTIONARY) != 0) {
        return ustl::err(Why{"it needs a dictionary, which this lz4 cannot read"});
    }
    auto content_size = ustl::Option<u64>{};
    if ((flags & CONTENT_SIZE) != 0) {
        auto const low = decode_u32(header.subspan<OPTIONAL_AT, 4>());
        auto const high = decode_u32(header.subspan<OPTIONAL_AT + 4, 4>());
        content_size = ustl::some(u64{high} << 32 | low);
    }
    return ustl::ok(Header{.block_size = *block_size,
                           .has_block_checksums = (flags & BLOCK_CHECKSUMS) != 0,
                           .has_content_checksum = (flags & CONTENT_CHECKSUM) != 0,
                           .content_size = content_size});
}
} // namespace lz4
