/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_COMPLETIONS_HPP
#define COUNTERS_COMPLETIONS_HPP 1

#include <ours/types.hpp>

#include <array>
#include <span>
#include <string_view>

#include <counters/group.hpp>
#include <ustl/option.hpp>

namespace counters {
/// What a prefix completes to, as a list of names in a buffer, one a line: "schedule.steals\n". A
/// name that is a group ends in a dot, so what follows it can be typed next. The prefix is split at
/// its last dot into the group, whose directory the caller lists, and the word being typed; the
/// entries of that directory are offered in listing order and those that begin the word are kept.
///
/// A line is whole or absent. The first that does not fit ends the list, so the text is a prefix of
/// the full list, which truncated() says it is not.
class Completions final {
  public:
    /// Completions of |prefix|, with their text to be written into |out|, which must outlive the
    /// object. The prefix is copied, so it need not. None for a prefix longer than any name, which
    /// completes to nothing.
    [[nodiscard]]
    static auto of(std::string_view prefix, std::span<char> out) -> ustl::Option<Completions>;

    /// The group the prefix names, "" for the mount: the directory to list. A view of the object.
    [[nodiscard]]
    constexpr auto group() const -> std::string_view {
        return {m_prefix.data(), m_group_size};
    }

    /// Offers the entry |name| of that directory, |is_group| when it is a directory itself. The "."
    /// of a listing and the group file, and any name that begins with a dot, are not counters and
    /// are passed over.
    auto offer(std::string_view name, bool is_group) -> void;

    [[nodiscard]]
    auto text() const -> std::string_view {
        return {m_out.data(), m_size};
    }

    /// What every completion begins with: how far the prefix can be typed for the user. The prefix
    /// itself when there is no completion, and when the list is truncated, since what a lost name
    /// shares with the others is not known. A view of the object or of its text.
    [[nodiscard]]
    auto common_prefix() const -> std::string_view;

    /// How many completions the text holds.
    [[nodiscard]]
    constexpr auto count() const -> usize {
        return m_count;
    }

    /// Whether a completion was lost for want of room.
    [[nodiscard]]
    constexpr auto truncated() const -> bool {
        return m_truncated;
    }

  private:
    Completions(std::string_view prefix, std::span<char> out);

    /// What was typed after the last dot.
    [[nodiscard]]
    constexpr auto word() const -> std::string_view {
        return {m_prefix.data() + m_word_start, m_prefix_size - m_word_start};
    }

    std::array<char, MAX_NAME_BYTES> m_prefix{};
    usize m_prefix_size = 0;
    usize m_group_size = 0;
    usize m_word_start = 0;
    std::span<char> m_out;
    usize m_size = 0;
    usize m_count = 0;
    bool m_truncated = false;
};
} // namespace counters

#endif // #ifndef COUNTERS_COMPLETIONS_HPP
