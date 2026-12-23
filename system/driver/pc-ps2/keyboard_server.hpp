/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PC_PS2_KEYBOARD_SERVER_HPP
#define PC_PS2_KEYBOARD_SERVER_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>

#include "key_queue.hpp"
#include "keymap.hpp"
#include <ioservice/outgoing.hpp>
#include <loop/loop.hpp>
#include <prot/input.hpp>
#include <ustl/option.hpp>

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

    /// The Read |txid| of |client|'s.
    auto on_read(Client &client, u32 txid) -> loop::Action;

    /// Who holds the keyboard, the Read it waits on and the keys kept for it: one value, so that
    /// nothing is kept while nobody holds the keyboard.
    struct Holder {
        Client *client;
        /// The txid of its waiting Read; 0, which no Read carries, while none waits.
        u32 pending_txid;
        KeyQueue queue;
    };

    /// Whether |client| is the holder.
    [[nodiscard]]
    auto holds(Client const &client) const -> bool {
        return m_holder.is_some() && m_holder->client == &client;
    }

    /// Answers the holder's Read |txid| with what is kept. false when the reply could not be
    /// written.
    [[nodiscard]]
    auto reply(u32 txid) -> bool;

    /// Frees |client|'s entry, giving the keyboard up if it holds it.
    auto forget(Client &client) -> void;

    loop::Loop *m_loop;
    std::array<Client, MAX_CLIENTS> m_clients;
    ustl::Option<Holder> m_holder;
};
} // namespace pc_ps2

#endif // #ifndef PC_PS2_KEYBOARD_SERVER_HPP
