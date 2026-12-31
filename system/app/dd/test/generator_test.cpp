/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "../generator.hpp"
#include <gtest/gtest.h>

namespace {
using dd::Generator;
using Kind = dd::Generator::Kind;

auto bytes_of(Generator const &generator, u64 const position, usize const size) -> std::vector<u8> {
    // Not zero, so that a byte left out shows in the zeroes too.
    auto bytes = std::vector<u8>(size, 0xEE);
    generator.fill(position, bytes);
    return bytes;
}

auto text_of(Generator const &generator, usize const lines) -> std::string {
    auto const bytes = bytes_of(generator, 0, lines * Generator::LINE_SIZE);
    return {bytes.begin(), bytes.end()};
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Generator, MakesZeroes) {
    EXPECT_EQ(bytes_of({Kind::Zero, 7}, 5, 100), std::vector<u8>(100, 0));
}

TEST(Generator, MakesThePublishedNumbersOfSplitMix64) {
    // The first five for this seed, as the algorithm's reference code prints them.
    auto const numbers = std::vector<u64>{6'457'827'717'110'365'317U, 3'203'168'211'198'807'973U,
                                          9'817'491'932'198'370'423U, 4'593'380'528'125'082'431U,
                                          16'408'922'859'458'223'821U};
    auto expected = std::vector<u8>{};
    for (auto const number: numbers) {
        for (auto shift = 0U; shift < 64; shift += 8) {
            expected.push_back(static_cast<u8>(number >> shift));
        }
    }
    EXPECT_EQ(bytes_of({Kind::Pattern, 1'234'567}, 0, expected.size()), expected);
}

TEST(Generator, MakesLinesOfAKeyAndWords) {
    constexpr auto LINES = usize{200};
    auto const text = text_of({Kind::Lines, 0}, LINES);
    auto keys = std::vector<std::string>{};
    auto with_word = usize{0};
    for (auto at = usize{0}; at < text.size(); at += Generator::LINE_SIZE) {
        auto const line = text.substr(at, Generator::LINE_SIZE);
        EXPECT_EQ(line.find('\n'), Generator::LINE_SIZE - 1);
        keys.push_back(line.substr(0, 8));
        EXPECT_EQ(keys.back().find_first_not_of("0123456789abcdef"), std::string::npos) << line;
        EXPECT_EQ(line[8], ' ');
        EXPECT_EQ(std::ranges::count(line, ' '), 5) << line;
        if (line.contains("filesystem")) {
            with_word += 1;
        }
    }
    std::ranges::sort(keys);
    EXPECT_EQ(std::ranges::adjacent_find(keys), keys.end());
    // Each word is one of sixteen, so 1 - (15/16)^5 = 28% of the lines hold a given one.
    EXPECT_GT(with_word, LINES * 15 / 100);
    EXPECT_LT(with_word, LINES * 41 / 100);
}

TEST(Generator, MakesTheSameBytesInWhateverPieces) {
    for (auto const kind: {Kind::Zero, Kind::Pattern, Kind::Lines}) {
        auto const generator = Generator{kind, 42};
        auto const whole = bytes_of(generator, 0, 1000);
        for (auto const piece: {1U, 7U, 8U, 63U, 64U, 65U, 512U}) {
            auto pieces = std::vector<u8>{};
            while (pieces.size() < whole.size()) {
                auto const size = std::min<usize>(piece, whole.size() - pieces.size());
                pieces.append_range(bytes_of(generator, pieces.size(), size));
            }
            EXPECT_EQ(pieces, whole) << "in pieces of " << piece;
        }
    }
}

TEST(Generator, MakesOtherBytesForAnotherSeed) {
    for (auto const kind: {Kind::Pattern, Kind::Lines}) {
        EXPECT_NE(bytes_of({kind, 1}, 0, 64), bytes_of({kind, 2}, 0, 64));
        EXPECT_EQ(bytes_of({kind, 1}, 0, 64), bytes_of({kind, 1}, 0, 64));
    }
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
