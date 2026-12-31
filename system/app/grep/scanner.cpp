/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "scanner.hpp"

#include <algorithm>

namespace grep {
auto Scanner::feed(std::span<u8 const> const chunk) -> void {
    m_rest = {reinterpret_cast<char const *>(chunk.data()), chunk.size()};
    m_has_ended = chunk.empty();
}

auto Scanner::next() -> ustl::Option<Line> {
    while (!m_rest.empty()) {
        auto const end = m_rest.find('\n');
        auto const piece = m_rest.substr(0, end);
        m_found = m_pattern.advance(m_found, piece);
        if (end == std::string_view::npos) {
            keep(piece);
            m_rest = {};
            return ustl::NONE;
        }
        m_rest.remove_prefix(end + 1);
        if (auto const line = end_line(piece); line.is_some()) {
            return line;
        }
    }
    // A file that ends with '\n' has no empty line after it.
    if (m_has_ended && m_size_before != 0) {
        return end_line({});
    }
    return ustl::NONE;
}

auto Scanner::end_line(std::string_view const piece) -> ustl::Option<Line> {
    auto const is_found = m_pattern.is_whole(m_found);
    auto text = piece;
    if (m_size_before != 0) {
        keep(piece);
        text = {m_kept.data(), static_cast<usize>(std::min<u64>(m_size_before, MAX_SHOWN))};
    }
    auto const size = std::max<u64>(m_size_before, piece.size());
    m_lines_before += 1;
    m_found = 0;
    m_size_before = 0;
    if (!is_found) {
        return ustl::NONE;
    }
    return ustl::some(Line{
        .number = m_lines_before, .text = text.substr(0, MAX_SHOWN), .is_cut = size > MAX_SHOWN});
}

auto Scanner::keep(std::string_view const piece) -> void {
    if (m_size_before < MAX_SHOWN) {
        auto const at = static_cast<usize>(m_size_before);
        std::ranges::copy(piece.substr(0, MAX_SHOWN - at), m_kept.data() + at);
    }
    m_size_before += piece.size();
}
} // namespace grep
