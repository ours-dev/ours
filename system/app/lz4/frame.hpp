/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef LZ4_FRAME_HPP
#define LZ4_FRAME_HPP 1

#include <ours/types.hpp>

#include <array>
#include <span>
#include <string_view>

#include <ustl/option.hpp>
#include <ustl/result.hpp>

/// The LZ4 frame format (vendor/lz4/doc/lz4_Frame_format.md, 1.6.4), as far as this program reads
/// and writes it:
///
///     header | block | block | ... | end mark | content checksum
///
/// where a block is a word that says how long it is, its data, and a checksum of that if the header
/// says so. A frame other systems' lz4 writes can be read here and the other way round, but for one
/// whose blocks depend on each other: such a frame is one chain, with nothing for several threads.
namespace lz4 {
/// |value| as a frame has every number, the least significant byte first.
constexpr auto encode_u32(u32 const value) -> std::array<u8, 4> {
    return {static_cast<u8>(value), static_cast<u8>(value >> 8), static_cast<u8>(value >> 16),
            static_cast<u8>(value >> 24)};
}

/// The number encode_u32() makes |bytes| of.
constexpr auto decode_u32(std::span<u8 const, 4> const bytes) -> u32 {
    return u32{bytes[0]} | u32{bytes[1]} << 8 | u32{bytes[2]} << 16 | u32{bytes[3]} << 24;
}

/// The most content one block of a frame has, one of the four sizes the format knows.
class BlockSize final {
  public:
    /// 256 KiB, for a frame nobody asks another of: a file of 1 MiB is work for four threads then.
    static BlockSize const DEFAULT;

    /// The size of |bytes| bytes.
    ///
    /// Returns:
    ///   - NONE: |bytes| is none of 64 KiB, 256 KiB, 1 MiB and 4 MiB.
    [[nodiscard]]
    static auto from_bytes(u64 bytes) -> ustl::Option<BlockSize>;

    /// The size a header has |code| for.
    ///
    /// Returns:
    ///   - NONE: the format gives |code| no size.
    [[nodiscard]]
    static auto from_code(u32 code) -> ustl::Option<BlockSize>;

    [[nodiscard]]
    constexpr auto bytes() const -> usize {
        return usize{1} << (8 + 2 * m_code);
    }

    [[nodiscard]]
    constexpr auto code() const -> u32 {
        return m_code;
    }

  private:
    explicit constexpr BlockSize(u32 const code) : m_code(code) {}

    /// From 4 to 7.
    u32 m_code;
};

inline constexpr auto BlockSize::DEFAULT = BlockSize{5};

/// What a frame begins with.
struct Header {
    /// Every header has as much as this, and says there how much more it has.
    static constexpr auto MIN_SIZE = usize{7};
    static constexpr auto MAX_SIZE = usize{19};

    BlockSize block_size;

    /// Whether a checksum follows the data of each block.
    bool has_block_checksums;

    /// Whether a checksum of the content follows the end mark.
    bool has_content_checksum;

    /// How many bytes the content is, when the frame says so.
    ustl::Option<u64> content_size;

    /// The header of the frames this program writes: blocks of |block_size|, and a checksum of the
    /// content.
    [[nodiscard]]
    static auto encode(BlockSize block_size) -> std::array<u8, MIN_SIZE>;

    /// How long the header is that begins with |start|, if it is one: up to MAX_SIZE.
    [[nodiscard]]
    static auto whole_size(std::span<u8 const, MIN_SIZE> start) -> usize;

    /// The header |bytes| are, as many as whole_size() says or all the file has.
    ///
    /// Returns:
    ///   - What is wrong with it, as words for the user.
    [[nodiscard]]
    static auto parse(std::span<u8 const> bytes) -> ustl::Result<Header, std::string_view>;
};

/// What comes before the data of a block, and in place of a block after the last.
struct BlockWord {
    static constexpr auto SIZE = usize{4};

    /// Of the data.
    usize size;

    /// Whether the data is the content itself, for content that compressing does not make shorter.
    bool is_stored;

    /// The word there is after the last block.
    [[nodiscard]]
    static constexpr auto end() -> BlockWord {
        return {.size = 0, .is_stored = false};
    }

    [[nodiscard]]
    constexpr auto is_end() const -> bool {
        return size == 0 && !is_stored;
    }

    /// The word as a frame has it.
    ///
    /// Pre:
    ///   - |size| is below 2^31.
    [[nodiscard]]
    constexpr auto encode() const -> std::array<u8, SIZE> {
        return encode_u32(static_cast<u32>(size) | u32{is_stored} << 31);
    }

    [[nodiscard]]
    static constexpr auto decode(std::span<u8 const, SIZE> const bytes) -> BlockWord {
        auto const word = decode_u32(bytes);
        return {.size = word & 0x7FFF'FFFF, .is_stored = word >> 31 != 0};
    }
};
} // namespace lz4

#endif // #ifndef LZ4_FRAME_HPP
