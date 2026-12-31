/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "order.hpp"

#include <algorithm>

namespace sort {
namespace {
    /// The first bytes of |text| as a number that goes as they do. What is not there counts as the
    /// lowest byte, so a text and one that goes on after it with such bytes have the same.
    auto key_of(std::string_view const text) -> u64 {
        auto key = u64{0};
        for (auto index = usize{0}; index < sizeof(key); ++index) {
            auto const byte = index < text.size() ? static_cast<u8>(text[index]) : u8{0};
            key = key << 8 | byte;
        }
        return key;
    }

    /// The number a line starts with, as its digits, so that none is too long. Zeros that say
    /// nothing are left out, and 0 is not negative.
    class Number final {
      public:
        explicit Number(std::string_view const line) {
            auto rest = line;
            rest.remove_prefix(std::min(rest.find_first_not_of(" \t"), rest.size()));
            m_is_negative = rest.starts_with('-');
            if (m_is_negative) {
                rest.remove_prefix(1);
            }
            rest.remove_prefix(std::min(rest.find_first_not_of('0'), rest.size()));
            m_whole = digits_of(rest);
            rest.remove_prefix(m_whole.size());
            if (rest.starts_with('.')) {
                m_fraction = digits_of(rest.substr(1));
                m_fraction = m_fraction.substr(0, m_fraction.find_last_not_of('0') + 1);
            }
            if (m_whole.empty() && m_fraction.empty()) {
                m_is_negative = false;
            }
        }

        auto operator<=>(Number const &other) const -> std::strong_ordering {
            if (m_is_negative != other.m_is_negative) {
                return other.m_is_negative <=> m_is_negative;
            }
            if (m_is_negative) {
                return other.compare_size(*this);
            }
            return compare_size(other);
        }

        /// A number that goes as these do, but for those that differ only in what is after the '.'
        /// or have more digits than fit: they may have the same.
        [[nodiscard]]
        auto key() const -> u64 {
            constexpr auto ZERO = u64{1} << 63;
            constexpr auto MOST = ZERO - 1;
            constexpr auto MAX_DIGITS = usize{18};

            auto size = u64{0};
            if (m_whole.size() > MAX_DIGITS) {
                size = MOST;
            } else {
                for (auto const digit: m_whole) {
                    size = size * 10 + static_cast<u64>(digit - '0');
                }
            }
            if (m_is_negative) {
                return ZERO - size;
            }
            return ZERO + size;
        }

      private:
        static auto digits_of(std::string_view const text) -> std::string_view {
            return text.substr(0, text.find_first_not_of("0123456789"));
        }

        /// Compares the two without their signs.
        [[nodiscard]]
        auto compare_size(Number const &other) const -> std::strong_ordering {
            if (m_whole.size() != other.m_whole.size()) {
                return m_whole.size() <=> other.m_whole.size();
            }
            if (m_whole != other.m_whole) {
                return m_whole <=> other.m_whole;
            }
            return m_fraction <=> other.m_fraction;
        }

        std::string_view m_whole;
        std::string_view m_fraction;
        bool m_is_negative;
    };
} // namespace

auto Order::line_at(usize const offset, usize const size) const -> Line {
    auto const text = m_text.substr(offset, size);
    auto const key = m_rules.by_number ? Number{text}.key() : key_of(text);
    return {.key = m_rules.reversed ? ~key : key,
            .offset = static_cast<u32>(offset),
            .size = static_cast<u32>(size)};
}

auto Order::operator()(Line const &lhs, Line const &rhs) const -> bool {
    if (auto const order = compare(lhs, rhs); order != std::strong_ordering::equal) {
        return order == std::strong_ordering::less;
    }
    return lhs.offset < rhs.offset;
}

auto Order::are_same(Line const &lhs, Line const &rhs) const -> bool {
    return compare(lhs, rhs) == std::strong_ordering::equal;
}

auto Order::compare(Line const &lhs, Line const &rhs) const -> std::strong_ordering {
    if (lhs.key != rhs.key) {
        return lhs.key <=> rhs.key;
    }
    auto const first = text_of(m_rules.reversed ? rhs : lhs);
    auto const second = text_of(m_rules.reversed ? lhs : rhs);
    if (m_rules.by_number) {
        auto const order = Number{first} <=> Number{second};
        if (m_rules.unique || order != std::strong_ordering::equal) {
            return order;
        }
    }
    return first <=> second;
}
} // namespace sort
