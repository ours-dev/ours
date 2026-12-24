/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KSHELL_COMMAND_WORDS_HPP
#define KSHELL_COMMAND_WORDS_HPP 1

#include <ours/types.hpp>

#include <gktl/options.hpp>
#include <ustl/option.hpp>

namespace kshell {
/// The words of a command line: the command's name, then its arguments.
///
/// It holds every word of the line or does not exist: a command run on some of
/// its arguments could report success for less than was asked.
class CommandWords final {
  public:
    /// The most words a line has: the name, and as many arguments as a command
    /// takes.
    static constexpr usize CAPACITY = 1 + gktl::MAX_OPTIONS;

    /// Cuts |line| into words at its spaces and tabs.
    ///
    /// Behavior: Writes NULs into |line|, which the words point into. A blank
    /// line gives no words.
    ///
    /// Returns:
    ///   - the words.
    ///   - NONE: the line has more than CAPACITY words.
    [[nodiscard]]
    static constexpr auto split(char *const line) -> ustl::Option<CommandWords> {
        CommandWords words;
        auto in_word = false;
        for (auto *cursor = line; *cursor != '\0'; ++cursor) {
            if (*cursor == ' ' || *cursor == '\t') {
                *cursor = '\0';
                in_word = false;
                continue;
            }
            if (in_word) {
                continue;
            }
            if (words.m_count == CAPACITY) {
                return ustl::NONE;
            }
            words.m_words[words.m_count] = cursor;
            ++words.m_count;
            in_word = true;
        }
        return words;
    }

    [[nodiscard]]
    constexpr auto count() const -> usize {
        return m_count;
    }

    /// The words as gktl::run_command() takes them.
    [[nodiscard]]
    constexpr auto argv() -> char ** {
        return &m_words[0];
    }

  private:
    char *m_words[CAPACITY]{};
    usize m_count{0};
};

} // namespace kshell

#endif // #ifndef KSHELL_COMMAND_WORDS_HPP
