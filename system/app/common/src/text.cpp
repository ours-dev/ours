/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <charconv>
#include <limits>
#include <system_error>

#include <app/text.hpp>

namespace app {
auto parse_u64(std::string_view const text) -> ustl::Option<u64> {
    auto value = u64{0};
    auto const *const end = text.data() + text.size();
    auto const [stopped, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || stopped != end) {
        return ustl::NONE;
    }
    return ustl::some(value);
}

auto parse_byte_size(std::string_view const text) -> ustl::Option<u64> {
    struct Unit {
        char suffix;
        u32 shift;
    };
    constexpr auto UNITS = std::array{
        Unit{.suffix = 'K', .shift = 10},
        Unit{.suffix = 'M', .shift = 20},
        Unit{.suffix = 'G', .shift = 30},
    };
    auto const unit =
        std::ranges::find_if(UNITS, [&](Unit const &one) { return text.ends_with(one.suffix); });
    if (unit == UNITS.end()) {
        return parse_u64(text);
    }
    auto const count = parse_u64(text.substr(0, text.size() - 1));
    if (count.is_none() || *count > std::numeric_limits<u64>::max() >> unit->shift) {
        return ustl::NONE;
    }
    return ustl::some(*count << unit->shift);
}

auto is_printable(std::string_view const text) -> bool {
    return std::ranges::none_of(text, [](char const character) {
        auto const byte = static_cast<u8>(character);
        return (byte < 0x20 && character != '\t' && character != '\r') || byte == 0x7F;
    });
}

auto format_u64(u64 const value) -> Text<20> {
    static_assert(std::numeric_limits<u64>::digits10 + 1 == 20);
    auto digits = std::array<char, 20>{};
    // Every u64 fits, so this does not fail.
    auto const written = std::to_chars(digits.data(), digits.data() + digits.size(), value);
    auto text = Text<20>{};
    text.append({digits.data(), written.ptr});
    return text;
}

auto format_rate(u64 const bytes, ours::Instant const elapsed) -> Text<26> {
    // bytes * 10^6 / 2^10 a microsecond, the fraction reduced so that the product fits a u64.
    static_assert(MAX_RATED_BYTES <= std::numeric_limits<u64>::max() / 15'625);
    auto const microseconds = static_cast<u64>(std::max(elapsed / 1000, ours::Instant{1}));
    auto text = Text<26>{};
    text.append(format_u64(bytes * 15'625 / 16 / microseconds).view());
    text.append(" KiB/s");
    return text;
}

auto format_transfer(u64 const bytes, ours::Instant const elapsed) -> Text<80> {
    auto text = Text<80>{};
    text.append(format_u64(bytes).view());
    text.append(" bytes in ");
    text.append(format_u64(static_cast<u64>(elapsed) / 1'000'000).view());
    text.append(" ms, ");
    text.append(format_rate(bytes, elapsed).view());
    return text;
}
} // namespace app
