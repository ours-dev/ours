/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <app/arguments.hpp>
#include <app/text.hpp>

namespace app {
auto Arguments::next() -> ustl::Option<std::string_view> {
    if (m_rest.empty()) {
        return ustl::NONE;
    }
    auto const arg = m_rest.front();
    m_rest = m_rest.subspan(1);
    return ustl::some(arg);
}

auto Arguments::value(std::string_view const attached) -> ustl::Option<std::string_view> {
    if (attached.empty()) {
        return next();
    }
    return ustl::some(attached);
}

auto Arguments::number(std::string_view const attached, usize const most) -> ustl::Option<usize> {
    auto const text = value(attached);
    if (text.is_none()) {
        return ustl::NONE;
    }
    auto const number = parse_u64(*text);
    if (number.is_none() || *number == 0 || *number > most) {
        return ustl::NONE;
    }
    return ustl::some(static_cast<usize>(*number));
}
} // namespace app
