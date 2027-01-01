/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_REPLY_NAME_HPP
#define OURS_OBJECT_REPLY_NAME_HPP 1

#include <ours/types.hpp>

#include <utility>

#include <ustl/option.hpp>

namespace ours::object {
/// The two low bits of every Uandle say which of two things it names.
///
///   0b11  a handle in the process's HandleTable (HANDLE_FIXED_BITS_MASK);
///   0b10  a call that an event ring of the process has still to answer (ReplyName).
///
/// A reply is no handle: it is used once, by the ring that got the call, and cannot be copied,
/// minted, moved or revoked. Every other value names nothing.
constexpr u32 UANDLE_KIND_BITS = 2;
constexpr u32 UANDLE_KIND_MASK = (u32{1} << UANDLE_KIND_BITS) - 1;
constexpr u32 UANDLE_KIND_REPLY = 0b10;

[[nodiscard]]
constexpr auto is_handle_uandle(ours::Uandle const value) noexcept -> bool {
    return (std::to_underlying(value) & UANDLE_KIND_MASK) == HANDLE_FIXED_BITS_MASK;
}

[[nodiscard]]
constexpr auto is_reply_uandle(ours::Uandle const value) noexcept -> bool {
    return (std::to_underlying(value) & UANDLE_KIND_MASK) == UANDLE_KIND_REPLY;
}

/// What a program answers a call by: the number of the ring that got it, and the call's serial on
/// that ring.
class ReplyName final {
  public:
    /// A ring has a handle while it lives, and no more handles than this fit the system
    /// (HANDLE_ARENA_SLOTS).
    static constexpr u32 RING_BITS = 12;
    static constexpr u32 SERIAL_BITS = 18;
    static constexpr u32 SERIAL_MASK = (u32{1} << SERIAL_BITS) - 1;
    static_assert(UANDLE_KIND_BITS + RING_BITS + SERIAL_BITS == 32);

    constexpr ReplyName(u32 const ring_number, u32 const serial)
        : m_ring_number(ring_number), m_serial(serial) {}

    /// The name |value| is, or none when it is a handle or nothing.
    [[nodiscard]]
    static constexpr auto from(ours::Uandle const value) noexcept -> ustl::Option<ReplyName> {
        if (!is_reply_uandle(value)) {
            return ustl::NONE;
        }
        auto const bits = std::to_underlying(value) >> UANDLE_KIND_BITS;
        return ReplyName{bits & ((u32{1} << RING_BITS) - 1), bits >> RING_BITS};
    }

    [[nodiscard]]
    constexpr auto value() const noexcept -> ours::Uandle {
        return static_cast<ours::Uandle>(
            (((m_serial << RING_BITS) | m_ring_number) << UANDLE_KIND_BITS) | UANDLE_KIND_REPLY);
    }

    [[nodiscard]]
    constexpr auto ring_number() const noexcept -> u32 {
        return m_ring_number;
    }

    [[nodiscard]]
    constexpr auto serial() const noexcept -> u32 {
        return m_serial;
    }

  private:
    u32 m_ring_number;
    u32 m_serial;
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_REPLY_NAME_HPP
