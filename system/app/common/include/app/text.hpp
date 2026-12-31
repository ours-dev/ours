/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_TEXT_HPP
#define APP_TEXT_HPP 1

#include <ours/types.hpp>

#include <algorithm>
#include <array>
#include <string_view>

#include <ustl/option.hpp>

/// What the command-line programs of //system/app share: numbers in their arguments and their
/// output (this file), paths, whole files, trees of files, memory and threads. A program has no
/// heap and no printf, so everything here is held in place or in memory asked of the kernel.
namespace app {
/// At most |Capacity| characters, held in place.
///
/// A view of one that is not kept dies with the statement, which is long enough for a line:
/// `ort::debug_line({"read ", format_u64(size).view(), " bytes"})`.
template <usize Capacity>
class Text final {
  public:
    constexpr Text() = default;

    [[nodiscard]]
    constexpr auto view() const [[clang::lifetimebound]] -> std::string_view {
        return {m_chars.data(), m_size};
    }

    /// Puts |piece| after what is there.
    ///
    /// Pre:
    ///   - The two together are at most |Capacity| characters.
    constexpr auto append(std::string_view const piece) -> void {
        std::ranges::copy(piece, m_chars.data() + m_size);
        m_size += piece.size();
    }

  private:
    std::array<char, Capacity> m_chars{};
    usize m_size = 0;
};

/// The number |text| is, in decimal digits and nothing else.
///
/// Returns:
///   - NONE: |text| is empty, holds anything but digits, or is more than a u64.
[[nodiscard]]
auto parse_u64(std::string_view text) -> ustl::Option<u64>;

/// The number of bytes |text| says: a decimal number, alone or followed by K, M or G for 2^10, 2^20
/// or 2^30 of them.
///
/// Returns:
///   - NONE: |text| is anything else, or is more than a u64.
[[nodiscard]]
auto parse_byte_size(std::string_view text) -> ustl::Option<u64>;

/// Whether a terminal shows |text| rather than obeying it.
///
/// Behavior: a tab and a carriage return are text, and so is every byte above ASCII.
[[nodiscard]]
auto is_printable(std::string_view text) -> bool;

/// |value| in decimal.
[[nodiscard]]
auto format_u64(u64 value) -> Text<20>;

/// |bytes| in lower-case hexadecimal, two digits for each, the first byte first.
template <usize Size>
[[nodiscard]]
constexpr auto format_hex(std::array<u8, Size> const &bytes) -> Text<2 * Size> {
    constexpr auto DIGITS = std::string_view{"0123456789abcdef"};
    auto text = Text<2 * Size>{};
    for (auto const byte: bytes) {
        text.append(DIGITS.substr(byte >> 4, 1));
        text.append(DIGITS.substr(byte & 0xF, 1));
    }
    return text;
}

/// The most bytes format_rate() takes, 1 PiB.
inline constexpr auto MAX_RATED_BYTES = u64{1} << 50;

/// How fast |bytes| moved in |elapsed| nanoseconds, as "<n> KiB/s", rounded down.
///
/// Behavior: an |elapsed| under a microsecond counts as one.
///
/// Pre:
///   - |bytes| is at most MAX_RATED_BYTES.
[[nodiscard]]
auto format_rate(u64 bytes, ours::Instant elapsed) -> Text<26>;

/// What a program says at its end of |bytes| it moved in |elapsed| nanoseconds, such as "1048576
/// bytes in 36 ms, 28444 KiB/s".
///
/// Pre:
///   - |bytes| is at most MAX_RATED_BYTES.
[[nodiscard]]
auto format_transfer(u64 bytes, ours::Instant elapsed) -> Text<80>;
} // namespace app

#endif // #ifndef APP_TEXT_HPP
