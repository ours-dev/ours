/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "pattern.hpp"

#include <algorithm>
#include <limits>

namespace grep {
auto Pattern::make(std::string_view const text, bool const ignore_case) -> ustl::Option<Pattern> {
    static_assert(MAX_SIZE <= std::numeric_limits<u8>::max());
    if (text.empty() || text.size() > MAX_SIZE) {
        return ustl::NONE;
    }
    auto pattern = Pattern{};
    pattern.m_ignore_case = ignore_case;
    std::ranges::transform(text, pattern.m_text.begin(),
                           [&](char const character) { return pattern.fold(character); });
    // The pattern is searched for in itself, from its second character on. That never asks for an
    // entry which is not there yet, nor finds the whole of it.
    pattern.m_size = text.size();
    auto found = usize{0};
    for (auto at = usize{1}; at < text.size(); ++at) {
        found = pattern.advance(found, text.substr(at, 1));
        pattern.m_shorter[at] = static_cast<u8>(found);
    }
    return ustl::some(pattern);
}

auto Pattern::advance(usize found, std::string_view const piece) const -> usize {
    for (auto const character: piece) {
        if (is_whole(found)) {
            break;
        }
        auto const next = fold(character);
        while (found != 0 && m_text[found] != next) {
            found = m_shorter[found - 1];
        }
        if (m_text[found] == next) {
            found += 1;
        }
    }
    return found;
}

auto Pattern::fold(char const character) const -> char {
    if (m_ignore_case && character >= 'A' && character <= 'Z') {
        return static_cast<char>(character - 'A' + 'a');
    }
    return character;
}
} // namespace grep
