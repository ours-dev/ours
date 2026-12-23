/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PC_PS2_KEYBOARD_SERVER_HPP
#define PC_PS2_KEYBOARD_SERVER_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>

#include "keymap.hpp"
#include <ioservice/outgoing.hpp>
#include <loop/loop.hpp>
#include <prot/input.hpp>

namespace pc_ps2 {
/// The keyboard as the driver serves it, ours.input.Keyboard (<prot/input.hpp>), on one Loop: the
/// connections ioservice::Outgoing hands it and the keys kept for whichever holds the keyboard. It
/// knows nothing of the hardware: keys come in through deliver().
///
/// One holder at a time: the keys typed are one program's input, not a broadcast. While nobody holds
/// the keyboard, each key is logged as `pc-ps2: key a`; a held one is never logged, since it is the
/// holder's, passwords included.
///
/// Invariant: a Read waits only while no key is kept and none was lost. The Read that takes the
/// keyboard never waits.
class KeyboardServer final: public ioservice::Handler {
  public:
    /// Connections held at once.
    static constexpr auto MAX_CLIENTS = usize{4};

    /// The Loop slots this server takes.
    static constexpr auto SLOTS = MAX_CLIENTS;

    /// |loop| must outlive the server.
    explicit KeyboardServer(loop::Loop &loop);

    KeyboardServer(KeyboardServer const &) = delete;
    auto operator=(KeyboardServer const &) -> KeyboardServer & = delete;

    /// Hands on one key pressed with |modifiers| held, without blocking.
    ///
    /// Behavior: answers the holder's waiting Read with it, or keeps it for the next one. While nobody
    /// holds the keyboard it is logged.
    auto deliver(Key key, Modifiers modifiers) -> void;

  private:
    class Client final: public loop::Waiter {
      public:
        KeyboardServer *server = nullptr;
        /// The slot's; Invalid while the entry is free.
        ours::Uandle channel = ours::Uandle::Invalid;
        /// A reply to it could not be written, so it lost keys it cannot be told of. The Loop alone
        /// closes a slot, from the slot's own callback: this one closes at its next message.
        bool failed = false;

      private:
        auto on_signals(ours::Signals observed) -> loop::Action override;
        auto on_rearm_failed(ours::Status cause) -> void override;
    };

    auto connect(ours::Uandle channel) -> void override;

    /// One message of |client|'s, a Read, or its peer gone.
    auto serve(Client &client, ours::Signals observed) -> loop::Action;

    /// The Read |txid| of the connection that holds the keyboard.
    auto read(Client &client, u32 txid) -> loop::Action;

    /// Answers the Read |txid| with what is kept. false when the reply could not be written.
    [[nodiscard]]
    auto reply(Client &client, u32 txid) -> bool;

    /// Frees |client|'s entry, giving the keyboard up if it holds it.
    auto forget(Client &client) -> void;

    /// Gives the keyboard up, dropping the waiting Read and what was kept.
    auto release() -> void;

    loop::Loop *m_loop;
    std::array<Client, MAX_CLIENTS> m_clients;
    /// Who holds the keyboard; null while nobody does. The four below are empty then.
    Client *m_holder = nullptr;
    /// The txid of the holder's waiting Read; 0, which no Read carries, while none waits.
    u32 m_waiting = 0;
    std::array<prot::input::KeyEvent, prot::input::MAX_EVENTS> m_events{};
    usize m_count = 0;
    bool m_lost = false;
};
} // namespace pc_ps2

#endif // #ifndef PC_PS2_KEYBOARD_SERVER_HPP
