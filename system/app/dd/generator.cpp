/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "generator.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace dd {
namespace {
    /// Number |index| of the SplitMix64 sequence |seed| begins. The generator's state only counts up,
    /// so any number can be had without those before it.
    auto number_at(u64 const seed, u64 const index) -> u64 {
        auto mixed = seed + ((index + 1) * 0x9E37'79B9'7F4A'7C15U);
        mixed = (mixed ^ (mixed >> 30)) * 0xBF58'476D'1CE4'E5B9U;
        mixed = (mixed ^ (mixed >> 27)) * 0x94D0'49BB'1331'11EBU;
        return mixed ^ (mixed >> 31);
    }

    auto pattern_at(u64 const seed, u64 const index) -> std::array<u8, sizeof(u64)> {
        auto bytes = std::array<u8, sizeof(u64)>{};
        auto rest = number_at(seed, index);
        for (auto &byte: bytes) {
            byte = static_cast<u8>(rest);
            rest >>= 8;
        }
        return bytes;
    }

    constexpr auto KEY_DIGITS = usize{8};
    constexpr auto WORDS_PER_LINE = usize{5};
    constexpr auto WORDS = std::array<std::string_view, 16>{
        "background", "concurrent", "dispatcher", "experiment", "filesystem", "generation",
        "historical", "impossible", "journalist", "laboratory", "management", "navigation",
        "occupation", "percentage", "reasonable", "subsequent",
    };
    // A line is so long whichever words it gets.
    static_assert(std::ranges::all_of(WORDS, [](std::string_view const word) {
        return KEY_DIGITS + (WORDS_PER_LINE * (1 + word.size())) + 1 == Generator::LINE_SIZE;
    }));

    /// Line |index|: one number gives all of it, a digit and a word taking 4 bits each.
    auto line_at(u64 const seed, u64 const index) -> std::array<u8, Generator::LINE_SIZE> {
        constexpr auto DIGITS = std::string_view{"0123456789abcdef"};
        auto line = std::array<u8, Generator::LINE_SIZE>{};
        auto rest = number_at(seed, index);
        auto const next = [&rest] {
            auto const taken = rest & 0xF;
            rest >>= 4;
            return taken;
        };
        auto *to = line.data();
        for (auto digit = usize{0}; digit < KEY_DIGITS; ++digit) {
            *to++ = static_cast<u8>(DIGITS[next()]);
        }
        for (auto word = usize{0}; word < WORDS_PER_LINE; ++word) {
            *to++ = ' ';
            to = std::ranges::copy(WORDS[next()], to).out;
        }
        *to = '\n';
        return line;
    }

    /// Fills |out| with what lies from |position| on in the pieces |piece_at| gives by their index,
    /// all of one size.
    template <typename PieceAt>
    auto fill_with(PieceAt const &piece_at, u64 const position, std::span<u8> const out) -> void {
        auto index = position / piece_at(0).size();
        auto skipped = static_cast<usize>(position % piece_at(0).size());
        auto rest = out;
        while (!rest.empty()) {
            auto const piece = piece_at(index);
            auto const from = std::span{piece}.subspan(skipped);
            auto const size = std::min(from.size(), rest.size());
            std::ranges::copy(from.first(size), rest.begin());
            rest = rest.subspan(size);
            index += 1;
            skipped = 0;
        }
    }
} // namespace

auto Generator::fill(u64 const position, std::span<u8> const out) const -> void {
    switch (m_kind) {
        case Kind::Zero:
            std::ranges::fill(out, u8{0});
            return;
        case Kind::Pattern:
            fill_with([this](u64 const index) { return pattern_at(m_seed, index); }, position, out);
            return;
        case Kind::Lines:
            fill_with([this](u64 const index) { return line_at(m_seed, index); }, position, out);
            return;
    }
}
} // namespace dd
