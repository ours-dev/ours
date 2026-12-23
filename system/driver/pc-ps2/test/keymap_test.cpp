/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "../keymap.hpp"
#include <gtest/gtest.h>

namespace {
using pc_ps2::Decoder;
using prot::input::Modifiers;

// Scancode set 1: left control 0x1D, right control 0xE0 0x1D, left shift 0x2A, 'c' 0x2E; a release
// is the code with bit 7.
auto press(Decoder &decoder, u8 const code) -> void {
    auto _ = decoder.feed(code);
}

TEST(Keymap, ControlIsHeldFromItsMakeToItsBreak) {
    Decoder decoder;
    EXPECT_EQ(decoder.modifiers(), Modifiers::None);
    press(decoder, 0x1D);
    EXPECT_EQ(decoder.modifiers(), Modifiers::Control);
    press(decoder, 0x2E);
    EXPECT_EQ(decoder.modifiers(), Modifiers::Control);
    press(decoder, 0x9D);
    EXPECT_EQ(decoder.modifiers(), Modifiers::None);
}

TEST(Keymap, TheRightControlCountsOnItsOwn) {
    Decoder decoder;
    press(decoder, 0x1D);
    press(decoder, 0xE0);
    press(decoder, 0x1D);
    press(decoder, 0x9D);
    EXPECT_EQ(decoder.modifiers(), Modifiers::Control);
    press(decoder, 0xE0);
    press(decoder, 0x9D);
    EXPECT_EQ(decoder.modifiers(), Modifiers::None);
}

TEST(Keymap, ShiftAndControlTogether) {
    Decoder decoder;
    press(decoder, 0x2A);
    press(decoder, 0x1D);
    EXPECT_EQ(decoder.modifiers(), Modifiers::Shift | Modifiers::Control);
    auto const key = decoder.feed(0x2E);
    ASSERT_TRUE(key.is_some());
    EXPECT_EQ(key->code(), 'C');
}
} // namespace
