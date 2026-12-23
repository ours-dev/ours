/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_SRC_APPENDER_HPP
#define COUNTERS_SRC_APPENDER_HPP 1

#include <ours/types.hpp>

#include <algorithm>
#include <span>
#include <string_view>

#include <cstddef>

namespace counters {
/// Pieces put one after the other into a buffer. A piece that does not fit leaves everything
/// already put in place, makes this say so and stops it taking any more, so a caller adds all it
/// has and asks once.
class Appender final {
  public:
    /// Appends after the first |size| bytes of |out|.
    explicit Appender(std::span<char> const out, usize const size = 0) : m_out(out), m_size(size) {}

    auto add(std::string_view const piece) -> Appender & {
        if (m_fits && piece.size() <= m_out.size() - m_size) {
            std::ranges::copy(piece, m_out.begin() + static_cast<std::ptrdiff_t>(m_size));
            m_size += piece.size();
        } else {
            m_fits = false;
        }
        return *this;
    }

    [[nodiscard]]
    auto fits() const -> bool {
        return m_fits;
    }

    [[nodiscard]]
    auto size() const -> usize {
        return m_size;
    }

    /// What was put, from the front of the buffer.
    [[nodiscard]]
    auto text() const -> std::string_view {
        return {m_out.data(), m_size};
    }

  private:
    std::span<char> m_out;
    usize m_size;
    bool m_fits = true;
};
} // namespace counters

#endif // #ifndef COUNTERS_SRC_APPENDER_HPP
