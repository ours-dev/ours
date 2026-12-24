/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KSHELL_LINE_BUFFER_HPP
#define KSHELL_LINE_BUFFER_HPP 1

#include <ours/types.hpp>

#include <ustl/option.hpp>

namespace kshell {
/// The line being typed at the console.
///
/// It counts what it cannot hold, and then gives no text at all: a line cut
/// short would run as a different command from the one typed, and could report
/// success for it.
class LineBuffer final {
  public:
    /// The longest line the shell takes. scripts/kshell_run.py reads this
    /// declaration, and refuses a longer command before it boots.
    static constexpr usize CAPACITY = 127;

    /// Types |c| at the end of the line.
    constexpr auto push(char const c) -> void {
        if (m_typed < CAPACITY) {
            m_text[m_typed] = c;
        }
        ++m_typed;
    }

    /// Erases the last character typed.
    ///
    /// Returns:
    ///   - false: the line was empty.
    [[nodiscard]]
    constexpr auto pop() -> bool {
        if (m_typed == 0) {
            return false;
        }
        --m_typed;
        return true;
    }

    /// The characters typed, those past CAPACITY included.
    [[nodiscard]]
    constexpr auto typed() const -> usize {
        return m_typed;
    }

    /// Ends the line and starts an empty one.
    ///
    /// Behavior: The text is NUL-terminated. The caller may write into it, and
    /// it lasts until the next push().
    ///
    /// Returns:
    ///   - the text: empty for an empty line.
    ///   - NONE: more than CAPACITY characters were typed.
    [[nodiscard]]
    constexpr auto take() -> ustl::Option<char *> {
        auto const length = m_typed;
        m_typed = 0;
        if (length > CAPACITY) {
            return ustl::NONE;
        }
        m_text[length] = '\0';
        return &m_text[0];
    }

  private:
    char m_text[CAPACITY + 1]{};
    usize m_typed{0};
};

} // namespace kshell

#endif // #ifndef KSHELL_LINE_BUFFER_HPP
