/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>

#include "appender.hpp"
#include <counters/completions.hpp>

namespace counters {
auto Completions::of(std::string_view const prefix, std::span<char> const out)
    -> ustl::Option<Completions> {
    if (prefix.size() > MAX_NAME_BYTES) {
        return ustl::none();
    }
    return ustl::some(Completions(prefix, out));
}

Completions::Completions(std::string_view const prefix, std::span<char> const out)
    : m_prefix_size(prefix.size()), m_out(out) {
    std::ranges::copy(prefix, m_prefix.begin());
    // The group is what is before the last dot, and the word what is after it.
    auto const dot = prefix.rfind('.');
    if (dot == std::string_view::npos) {
        return;
    }
    m_group_size = dot;
    m_word_start = dot + 1;
}

auto Completions::offer(std::string_view const name, bool const is_group) -> void {
    if (m_truncated || name.starts_with('.') || !name.starts_with(word())) {
        return;
    }
    // The line is built where it goes and kept only if it all fits.
    Appender line(m_out, m_size);
    if (m_group_size != 0) {
        line.add(group()).add(".");
    }
    line.add(name);
    if (is_group) {
        line.add(".");
    }
    line.add("\n");
    if (!line.fits()) {
        m_truncated = true;
        return;
    }
    m_size = line.size();
    m_count += 1;
}

auto Completions::common_prefix() const -> std::string_view {
    if (m_count == 0 || m_truncated) {
        return {m_prefix.data(), m_prefix_size};
    }
    auto rest = text();
    auto common = rest.substr(0, rest.find('\n'));
    while (!rest.empty()) {
        auto const line = rest.substr(0, rest.find('\n'));
        auto const differ = std::ranges::mismatch(common, line);
        common = common.substr(0, static_cast<usize>(differ.in1 - common.begin()));
        rest.remove_prefix(line.size() + 1);
    }
    return common;
}
} // namespace counters
