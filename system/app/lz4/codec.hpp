/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef LZ4_CODEC_HPP
#define LZ4_CODEC_HPP 1

#include <ours/types.hpp>

#include <span>

#include <xxhash.h>

#include <ustl/option.hpp>

/// What this program has of //vendor/lz4, over spans.
namespace lz4 {
/// The checksum a frame has of its header, its blocks and its content: XXH32 with seed 0, over
/// bytes that come in pieces of any size.
class Checksum final {
  public:
    Checksum();

    auto update(std::span<u8 const> bytes) -> void;

    /// The checksum of the bytes so far, which can go on after.
    [[nodiscard]]
    auto finish() const -> u32;

    /// The checksum of |bytes| alone.
    [[nodiscard]]
    static auto of(std::span<u8 const> bytes) -> u32;

  private:
    XXH32_state_t m_state{};
};

/// How hard to look for what repeats, from 1, the fastest, to 12, the smallest result.
struct Level {
    static constexpr auto MAX = usize{12};

    usize value = 1;

    /// How much memory compressing a block at this level works in.
    [[nodiscard]]
    auto state_size() const -> usize;

    /// Compresses |content| into |out| and returns how many bytes that made.
    ///
    /// Behavior: it uses |state| for its tables, whatever is there before, and from level 10 on 64
    /// KiB of stack.
    ///
    /// Returns:
    ///   - NONE: |out| has no room for it.
    ///
    /// Pre:
    ///   - |state| has state_size() bytes and begins at a multiple of 8.
    ///   - |content| is not empty and has at most 4 MiB.
    [[nodiscard]]
    auto compress(std::span<u8 const> content, std::span<u8> state, std::span<u8> out) const
        -> ustl::Option<usize>;
};

/// Puts the content that |data| was compressed from into |out| and returns how many bytes that is.
///
/// Behavior: |data| can be anything. Nothing is written outside |out|.
///
/// Returns:
///   - NONE: |data| is no compressed block, or its content is longer than |out|.
///
/// Pre:
///   - |data| and |out| have at most 4 MiB.
[[nodiscard]]
auto decompress(std::span<u8 const> data, std::span<u8> out) -> ustl::Option<usize>;
} // namespace lz4

#endif // #ifndef LZ4_CODEC_HPP
