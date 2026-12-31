/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef DD_GENERATOR_HPP
#define DD_GENERATOR_HPP 1

#include <ours/types.hpp>

#include <span>

namespace dd {
/// Data made up on the spot, without an end: the same bytes for the same kind and seed, whatever
/// pieces it is asked for in.
class Generator final {
  public:
    enum class Kind : u8 {
        /// Zero bytes, whatever the seed.
        Zero,
        /// Bytes without a pattern, which nothing compresses: SplitMix64's numbers, the low byte
        /// first.
        Pattern,
        /// Lines of LINE_SIZE bytes: 8 hexadecimal digits without a pattern to sort by, then words
        /// that repeat, to compress and to search for.
        Lines,
    };

    /// A line and its newline.
    static constexpr auto LINE_SIZE = usize{64};

    constexpr Generator(Kind const kind, u64 const seed) : m_kind(kind), m_seed(seed) {}

    /// Fills |out| with the bytes from |position| on.
    auto fill(u64 position, std::span<u8> out) const -> void;

  private:
    Kind m_kind;
    u64 m_seed;
};
} // namespace dd

#endif // #ifndef DD_GENERATOR_HPP
