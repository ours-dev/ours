/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <array>
#include <limits>

#include <app/text.hpp>
#include <gtest/gtest.h>

namespace {
constexpr auto MAX = std::numeric_limits<u64>::max();
constexpr auto SECOND = ours::Instant{1'000'000'000};

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(ParseU64, TakesDecimalDigitsAndNothingElse) {
    EXPECT_EQ(*app::parse_u64("0"), 0U);
    EXPECT_EQ(*app::parse_u64("007"), 7U);
    EXPECT_EQ(*app::parse_u64("18446744073709551615"), MAX);
    for (auto const *const refused:
         {"", " 1", "1 ", "+1", "-1", "0x10", "1K", "a", "18446744073709551616"}) {
        EXPECT_TRUE(app::parse_u64(refused).is_none()) << '"' << refused << '"';
    }
}

TEST(ParseByteSize, CountsInUnitsOf1024) {
    EXPECT_EQ(*app::parse_byte_size("4096"), 4096U);
    EXPECT_EQ(*app::parse_byte_size("0K"), 0U);
    EXPECT_EQ(*app::parse_byte_size("4K"), 4096U);
    EXPECT_EQ(*app::parse_byte_size("1M"), u64{1} << 20);
    EXPECT_EQ(*app::parse_byte_size("3G"), u64{3} << 30);
}

TEST(ParseByteSize, RefusesWhatIsNoSizeAndWhatDoesNotFit) {
    for (auto const *const refused: {"", "K", "1k", "1KB", "1KK", "-1K", "1.5M", "1T"}) {
        EXPECT_TRUE(app::parse_byte_size(refused).is_none()) << '"' << refused << '"';
    }
    EXPECT_EQ(*app::parse_byte_size("17179869183G"), MAX - ((u64{1} << 30) - 1));
    EXPECT_TRUE(app::parse_byte_size("17179869184G").is_none());
}

TEST(IsPrintable, IsAboutWhatATerminalObeys) {
    EXPECT_TRUE(app::is_printable(""));
    EXPECT_TRUE(app::is_printable("a line\twith tabs, ~ and \xE4\xB8\xAD\r"));
    for (auto const *const text: {"\x1B[2J", "a\n", "\x01", "\x1F", "\x7F"}) {
        EXPECT_FALSE(app::is_printable(text));
    }
    EXPECT_FALSE(app::is_printable(std::string_view{"a\0b", 3}));
}

TEST(FormatU64, WritesEveryValueWhole) {
    EXPECT_EQ(app::format_u64(0).view(), "0");
    EXPECT_EQ(app::format_u64(1'048'576).view(), "1048576");
    EXPECT_EQ(app::format_u64(MAX).view(), "18446744073709551615");
}

TEST(FormatHex, WritesTwoDigitsForEachByte) {
    EXPECT_EQ(app::format_hex(std::array<u8, 4>{0x00, 0x0A, 0xBC, 0xFF}).view(), "000abcff");
}

TEST(FormatRate, IsInKibibytesASecond) {
    EXPECT_EQ(app::format_rate(0, SECOND).view(), "0 KiB/s");
    EXPECT_EQ(app::format_rate(u64{1} << 20, SECOND).view(), "1024 KiB/s");
    EXPECT_EQ(app::format_rate(u64{64} << 20, 2 * SECOND).view(), "32768 KiB/s");
    EXPECT_EQ(app::format_rate(1024, 3 * SECOND).view(), "0 KiB/s");
}

TEST(FormatRate, HoldsAtItsLimits) {
    // A clock that did not move between two reads is taken as one microsecond.
    EXPECT_EQ(app::format_rate(1024, 0).view(), "1000000 KiB/s");
    EXPECT_EQ(app::format_rate(app::MAX_RATED_BYTES, SECOND).view(), "1099511627776 KiB/s");
}

TEST(FormatTransfer, SaysHowMuchHowLongAndHowFast) {
    EXPECT_EQ(app::format_transfer(u64{1} << 20, SECOND / 1000 * 36).view(),
              "1048576 bytes in 36 ms, 28444 KiB/s");
    EXPECT_EQ(app::format_transfer(app::MAX_RATED_BYTES, 1).view(),
              "1125899906842624 bytes in 0 ms, 1099511627776000000 KiB/s");
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
