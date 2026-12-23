/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "shell_input.hpp"

#include <ours/debug.hpp>
#include <ours/port.hpp>
#include <ours/signals.hpp>
#include <ours/syscall.hpp>
#include <ours/vdso.hpp>

#include <array>
#include <string_view>
#include <utility>

#include <ort/debug.hpp>
#include <ort/startup.hpp>
#include <prot/input.hpp>
#include <prot/input_client.hpp>
#include <ustl/option.hpp>

namespace shell {
namespace {
    using ours::Signals;
    using ours::Status;
    using ours::Uandle;

    constexpr auto SERIAL_PACKET = u64{1};
    constexpr auto KEYS_PACKET = u64{2};
    constexpr auto STACK_SIZE = u64{4 * 4096};

    /// What the reader reads into, outside its stack. The reader alone touches it.
    char SERIAL_BYTES[ours::MAX_DEBUG_READ];

    auto handle_of(usize const word) -> Uandle {
        return static_cast<Uandle>(static_cast<u32>(word));
    }

    /// The second thread: for each byte asked on |channel_word|, one debug_read, written back. It
    /// ends when the channel or the console fails, which the other end sees as PeerClosed.
    [[noreturn]]
    auto read_serial(usize const channel_word, usize const debug_word) -> void {
        auto const channel = handle_of(channel_word);
        auto const debug_resource = handle_of(debug_word);
        for (;;) {
            auto seen = Signals::None;
            auto asked = u8{0};
            auto taken = u32{0};
            auto handles = u32{0};
            auto actual = usize{0};
            if (ours::object_wait_one(channel, Signals::Readable | Signals::PeerClosed,
                                      ours::INSTANT_INFINITE, &seen) != Status::Ok ||
                ours::channel_read(channel, ours::ChannelReadOptions::None, &asked, nullptr,
                                   sizeof(asked), 0, &taken, &handles) != Status::Ok ||
                ours::debug_read(debug_resource, SERIAL_BYTES, sizeof(SERIAL_BYTES), &actual) !=
                    Status::Ok ||
                ours::channel_write(channel, ours::ChannelWriteOptions::None, SERIAL_BYTES,
                                    static_cast<u32>(actual), nullptr, 0) != Status::Ok) {
                break;
            }
        }
        auto _ = ours::handle_close(channel);
        ours::thread_exit();
    }

    /// The byte a serial terminal would send for |event|; NONE for a key that types nothing.
    auto terminal_byte(prot::input::KeyEvent const &event) -> ustl::Option<char> {
        using prot::input::NamedKey;

        constexpr auto CONTROL_C = char{3};
        constexpr auto DELETE = char{127};

        if (event.key < std::to_underlying(NamedKey::Enter)) {
            auto const typed = static_cast<char>(event.key);
            if (!!(event.modifiers & prot::input::Modifiers::Control)) {
                if (typed == 'c' || typed == 'C') {
                    return ustl::some(CONTROL_C);
                }
                return ustl::NONE;
            }
            return ustl::some(typed);
        }
        switch (static_cast<NamedKey>(event.key)) {
            case NamedKey::Enter:
            case NamedKey::KeypadEnter:
                return ustl::some('\n');
            case NamedKey::Backspace:
                return ustl::some(DELETE);
            case NamedKey::Tab:
                return ustl::some('\t');
            default:
                return ustl::NONE;
        }
    }
} // namespace

auto Input::open_keyboard(Uandle const vma) -> bool {
    auto const keys = prot::input::connect();
    if (keys.is_err()) {
        return false;
    }
    m_keys = keys.unwrap();
    if (vma == Uandle::Invalid || prot::input::send_read(m_keys) != Status::Ok ||
        start_reader(vma) != Status::Ok) {
        auto _ = ours::handle_close(m_keys);
        m_keys = Uandle::Invalid;
        return false;
    }
    return true;
}

auto Input::wait_on(Uandle const channel, u64 const key) -> Status {
    return ours::object_wait_async(channel, m_port, key, Signals::Readable | Signals::PeerClosed,
                                   ours::WaitAsyncOptions::None);
}

/// Each handle made here stays open on success for as long as the shell runs, and on failure until
/// it exits, which follows nothing but a serial console that goes on working without them.
auto Input::start_reader(Uandle const vma) -> Status {
    auto theirs = Uandle::Invalid;
    auto thread = Uandle::Invalid;
    auto stack = Uandle::Invalid;
    ours::VirtAddr stack_at{};
    if (auto const status = ours::port_create(ours::PortCreateOptions::None, &m_port);
        status != Status::Ok) {
        return status;
    }
    if (auto const status =
            ours::channel_create(ours::ChannelCreateOptions::None, &m_serial, &theirs);
        status != Status::Ok) {
        return status;
    }
    if (auto const status = wait_on(m_serial, SERIAL_PACKET); status != Status::Ok) {
        return status;
    }
    if (auto const status = wait_on(m_keys, KEYS_PACKET); status != Status::Ok) {
        return status;
    }
    constexpr auto NAME = std::string_view{"serial"};
    if (auto const status = ours::thread_create(ort::process_self(), NAME.data(), NAME.size(),
                                                ours::ThreadCreateOptions::None, &thread);
        status != Status::Ok) {
        return status;
    }
    if (auto const status = ours::vmo_create(STACK_SIZE, ours::VmoOptions::None, &stack);
        status != Status::Ok) {
        return status;
    }
    auto const mapped = ours::vma_map(vma, ours::VmOptions::PermRead | ours::VmOptions::PermWrite,
                                      0, stack, 0, STACK_SIZE, &stack_at);
    // The mapping keeps the memory.
    auto _ = ours::handle_close(stack);
    if (mapped != Status::Ok) {
        return mapped;
    }
    // As a launcher sets a first thread's: 16-byte aligned, less the return address a call would
    // have pushed (SysV).
    auto const sp = ours::VirtAddr{std::to_underlying(stack_at + STACK_SIZE) & ~15_usize} - 8;
    auto const status =
        ours::thread_start(thread, ours::VirtAddr{reinterpret_cast<usize>(&read_serial)}, sp,
                           static_cast<usize>(static_cast<u32>(theirs)),
                           static_cast<usize>(static_cast<u32>(m_debug_resource)));
    // A started thread runs without its handle.
    auto _ = ours::handle_close(thread);
    return status;
}

auto Input::read(std::span<char> const bytes) -> ustl::Result<usize, Status> {
    for (;;) {
        if (m_port == Uandle::Invalid || (m_keys == Uandle::Invalid && !m_asked)) {
            // One source: the call that blocks on it is enough. The reader, if one was started,
            // is waiting to be asked and reads nothing by itself.
            auto actual = usize{0};
            if (auto const status =
                    ours::debug_read(m_debug_resource, bytes.data(), bytes.size(), &actual);
                status != Status::Ok) {
                return ustl::err(status);
            }
            return ustl::ok(actual);
        }
        if (!m_asked) {
            auto const request = u8{0};
            if (auto const status = ours::channel_write(m_serial, ours::ChannelWriteOptions::None,
                                                        &request, sizeof(request), nullptr, 0);
                status != Status::Ok) {
                return ustl::err(status);
            }
            m_asked = true;
        }
        ours::PortPacket packet{};
        if (auto const status = ours::port_wait(m_port, ours::INSTANT_INFINITE, &packet);
            status != Status::Ok) {
            return ustl::err(status);
        }
        if (packet.key == KEYS_PACKET) {
            return read_keys(bytes);
        }
        auto taken = u32{0};
        auto handles = u32{0};
        if (auto const status =
                ours::channel_read(m_serial, ours::ChannelReadOptions::None, bytes.data(), nullptr,
                                   static_cast<u32>(bytes.size()), 0, &taken, &handles);
            status != Status::Ok) {
            return ustl::err(status);
        }
        m_asked = false;
        if (auto const status = wait_on(m_serial, SERIAL_PACKET); status != Status::Ok) {
            return ustl::err(status);
        }
        return ustl::ok(usize{taken});
    }
}

auto Input::drop_keyboard(Status const why) -> void {
    auto _ = ort::debug_line({"shell: keyboard lost: ", ours::to_string(why)});
    auto _ = ours::handle_close(m_keys);
    m_keys = Uandle::Invalid;
    m_held = false;
}

auto Input::read_keys(std::span<char> const bytes) -> ustl::Result<usize, Status> {
    auto const reply = prot::input::take_reply(m_keys);
    if (reply.is_err()) {
        drop_keyboard(reply.unwrap_err());
        return ustl::ok(usize{0});
    }
    // AlreadyBound: another program holds the keyboard.
    if (reply->status != Status::Ok) {
        drop_keyboard(reply->status);
        return ustl::ok(usize{0});
    }
    static_assert(prot::input::MAX_EVENTS <= ours::MAX_DEBUG_READ, "a key types at most one byte");
    auto typed = usize{0};
    for (auto const &event: reply->keys()) {
        if (auto const byte = terminal_byte(event); byte.is_some()) {
            bytes[typed++] = *byte;
        }
    }
    // The next Read is asked at once, so that one is always out: with none, no reply ever comes. A
    // driver gone once it is sent shows as PeerClosed on the wait.
    if (auto const status = prot::input::send_read(m_keys); status != Status::Ok) {
        drop_keyboard(status);
        return ustl::ok(typed);
    }
    m_held = true;
    if (auto const status = wait_on(m_keys, KEYS_PACKET); status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(typed);
}
} // namespace shell
