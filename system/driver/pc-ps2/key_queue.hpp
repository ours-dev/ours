/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PC_PS2_KEY_QUEUE_HPP
#define PC_PS2_KEY_QUEUE_HPP 1

#include <ours/types.hpp>

#include <array>
#include <span>

#include <prot/input.hpp>

namespace pc_ps2 {
/// The keys pressed and not yet read, as many as one reply carries, and whether any did not fit.
/// What does not fit is the newest, so that a loss is always after the keys kept.
class KeyQueue final {
  public:
    /// What became of a pushed key: kept, or lost, the first one lost since clear() told apart so
    /// that a loss is said once.
    enum class Push : u8 {
        Kept,
        FirstLost,
        Lost,
    };

    /// Keeps |event| if there is room.
    auto push(prot::input::KeyEvent const &event) -> Push {
        if (m_count < m_events.size()) {
            m_events[m_count++] = event;
            return Push::Kept;
        }
        auto const first = !m_lost;
        m_lost = true;
        return first ? Push::FirstLost : Push::Lost;
    }

    /// The keys kept, in the order pressed.
    [[nodiscard]]
    auto keys() const -> std::span<prot::input::KeyEvent const> {
        return std::span{m_events}.first(m_count);
    }

    /// Whether a key was lost after the last one kept.
    [[nodiscard]]
    auto lost() const -> bool {
        return m_lost;
    }

    /// Whether there is nothing to tell a reader: no key and no loss.
    [[nodiscard]]
    auto is_empty() const -> bool {
        return m_count == 0 && !m_lost;
    }

    /// Forgets the keys and the loss.
    auto clear() -> void {
        m_count = 0;
        m_lost = false;
    }

  private:
    std::array<prot::input::KeyEvent, prot::input::MAX_EVENTS> m_events{};
    usize m_count = 0;
    bool m_lost = false;
};
} // namespace pc_ps2

#endif // #ifndef PC_PS2_KEY_QUEUE_HPP
