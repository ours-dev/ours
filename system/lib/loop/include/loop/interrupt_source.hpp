/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef LOOP_INTERRUPT_SOURCE_HPP
#define LOOP_INTERRUPT_SOURCE_HPP 1

#include <loop/source.hpp>

#include <ours/interrupt.hpp>

namespace loop {
/// An interrupt object: bound once, acked after each packet. The Loop's port must have been made
/// with PortCreateOptions::BindToInterrupt. The Waiter is told Signals::None.
class InterruptSource final {
  public:
    explicit InterruptSource(ours::Uandle const interrupt) : m_interrupt{interrupt} {}

    [[nodiscard]]
    auto arm(ours::Uandle const port, u64 const key) -> ours::Status {
        return ours::interrupt_bind(m_interrupt, port, key, ours::InterruptBindOptions::Bind);
    }

    [[nodiscard]]
    auto rearm(ours::Uandle /*port*/, u64 /*key*/) -> ours::Status {
        return ours::interrupt_ack(m_interrupt);
    }

    [[nodiscard]]
    auto accept(ours::PortPacket const &packet) -> ustl::Option<ours::Signals> {
        if (packet.type != ours::PacketType::Interrupt) {
            return ustl::NONE;
        }
        return ustl::some(ours::Signals::None);
    }

    auto disarm(ours::Uandle const port) -> void {
        // A binding belongs to the object, so closing one of two handles would leave it in place.
        // It is refused only for a line the kernel took away, which the close still releases.
        auto _ = ours::interrupt_bind(m_interrupt, port, 0, ours::InterruptBindOptions::Unbind);
        auto _ = ours::uandle_close(m_interrupt);
    }

  private:
    ours::Uandle m_interrupt;
};
} // namespace loop

#endif // #ifndef LOOP_INTERRUPT_SOURCE_HPP
