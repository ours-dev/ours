/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SORT_SORTED_LINES_HPP
#define SORT_SORTED_LINES_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>
#include <string_view>
#include <utility>

#include "order.hpp"
#include <app/mapped_buffer.hpp>
#include <ustl/result.hpp>

namespace sort {
/// The lines of a text, in order. Move-only.
class SortedLines final {
  public:
    /// Finds the lines of |text| and sorts them as |order|, made for it, has them, on up to
    /// |threads| threads.
    ///
    /// Behavior: a line is what is before each '\n', and what is after the last one unless that is
    /// nothing. Each line takes twice sizeof(Line) of memory beside the text. |vma| is this
    /// process's root region (HandleType::VmaRoot).
    ///
    /// Returns:
    ///   - What the kernel answers when it has no memory for them.
    [[nodiscard]]
    static auto create(std::string_view text, Order const &order, usize threads, ours::Uandle vma)
        -> ustl::Result<SortedLines, ours::Status>;

    /// The lines, with Rules::unique the first of each that are the same.
    [[nodiscard]]
    auto lines() const [[clang::lifetimebound]] -> std::span<Line const> {
        return m_lines;
    }

    /// How many lines the text has.
    [[nodiscard]]
    auto num_found() const -> usize {
        return m_num_found;
    }

    /// The most threads that worked at once.
    [[nodiscard]]
    auto threads() const -> usize {
        return m_threads;
    }

  private:
    SortedLines(app::MappedBuffer memory, std::span<Line const> const lines, usize const num_found,
                usize const threads)
        : m_memory(std::move(memory)), m_lines(lines), m_num_found(num_found), m_threads(threads) {}

    app::MappedBuffer m_memory;
    std::span<Line const> m_lines;
    usize m_num_found;
    usize m_threads;
};
} // namespace sort

#endif // #ifndef SORT_SORTED_LINES_HPP
