/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/debug.hpp>
#include <ours/object.hpp>
#include <ours/port.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>
#include <ours/vmo.hpp>

#include <array>
#include <string_view>

#include <cstring>

#include <contract/syscall_contract.hpp>

namespace contract {
namespace {
    using ours::ChannelCreateOptions;
    using ours::ChannelReadOptions;
    using ours::ChannelWriteOptions;
    using ours::PacketType;
    using ours::PortCreateOptions;
    using ours::PortPacket;
    using ours::Signals;
    using ours::Status;
    using ours::Uandle;
    using ours::WaitAsyncOptions;

    class CaseRunner final {
      public:
        CaseRunner(Reporter const &reporter, std::string_view const name)
            : m_reporter(reporter), m_name(name) {}

        auto check(bool const condition, std::string_view const detail) -> bool {
            if (condition) {
                return true;
            }
            m_failed = true;
            if (m_reporter.on_fail != nullptr) {
                m_reporter.on_fail(m_reporter.ctx, m_name, detail);
            }
            return false;
        }

        auto expect_status(std::string_view const step, Status const got, Status const expected)
            -> bool {
            if (got == expected) {
                return true;
            }
            m_failed = true;
            if (m_reporter.on_status_mismatch != nullptr) {
                m_reporter.on_status_mismatch(m_reporter.ctx, m_name, step, got, expected);
            }
            return false;
        }

        [[nodiscard]]
        auto ok() const -> bool {
            return !m_failed;
        }

      private:
        Reporter m_reporter;
        std::string_view m_name;
        bool m_failed = false;
    };

    auto close_if_valid(Uandle &handle) -> void {
        if (handle != Uandle::Invalid) {
            auto _ = ours::uandle_close(handle); // cleanup in test teardown
            handle = Uandle::Invalid;
        }
    }

    auto test_channel_fifo_and_partial_buffers(CaseRunner &r) -> void {
        auto end0 = Uandle::Invalid;
        auto end1 = Uandle::Invalid;
        if (!r.expect_status("channel_create",
                             ours::channel_create(ChannelCreateOptions::None, &end0, &end1),
                             Status::Ok)) {
            return;
        }

        // Reading an empty channel with an open peer must return ShouldWait.
        auto empty_buf = std::array<u8, 8>{};
        auto actual_bytes = u32{99};
        auto actual_handles = u32{99};
        r.expect_status("empty read",
                        ours::channel_read(end1, ChannelReadOptions::None, empty_buf.data(),
                                           nullptr, static_cast<u32>(empty_buf.size()), 0,
                                           &actual_bytes, &actual_handles),
                        Status::ShouldWait);

        constexpr auto FIRST = std::array<u8, 5>{'h', 'e', 'l', 'l', 'o'};
        constexpr auto SECOND = std::array<u8, 3>{'b', 'y', 'e'};
        r.expect_status("write first",
                        ours::channel_write(end0, ChannelWriteOptions::None, FIRST.data(),
                                            static_cast<u32>(FIRST.size()), nullptr, 0),
                        Status::Ok);
        r.expect_status("write second",
                        ours::channel_write(end0, ChannelWriteOptions::None, SECOND.data(),
                                            static_cast<u32>(SECOND.size()), nullptr, 0),
                        Status::Ok);

        // A too-small read buffer must report exact sizes and leave the message queued.
        auto tiny = std::array<u8, 2>{};
        actual_bytes = 0;
        actual_handles = 99;
        r.expect_status("short read returns BufferTooSmall",
                        ours::channel_read(end1, ChannelReadOptions::None, tiny.data(), nullptr,
                                           static_cast<u32>(tiny.size()), 0, &actual_bytes,
                                           &actual_handles),
                        Status::BufferTooSmall);
        r.check(actual_bytes == FIRST.size(), "short read actual_bytes mismatch");
        r.check(actual_handles == 0, "short read actual_handles mismatch");

        auto buf = std::array<u8, 16>{};
        r.expect_status("read first after BufferTooSmall",
                        ours::channel_read(end1, ChannelReadOptions::None, buf.data(), nullptr,
                                           static_cast<u32>(buf.size()), 0, &actual_bytes,
                                           &actual_handles),
                        Status::Ok);
        r.check(actual_bytes == FIRST.size() &&
                    std::memcmp(buf.data(), FIRST.data(), FIRST.size()) == 0,
                "first message payload mismatch");

        r.expect_status("read second FIFO",
                        ours::channel_read(end1, ChannelReadOptions::None, buf.data(), nullptr,
                                           static_cast<u32>(buf.size()), 0, &actual_bytes,
                                           &actual_handles),
                        Status::Ok);
        r.check(actual_bytes == SECOND.size() &&
                    std::memcmp(buf.data(), SECOND.data(), SECOND.size()) == 0,
                "second message payload mismatch");

        close_if_valid(end0);
        close_if_valid(end1);
    }

    auto test_channel_peer_closed_drains_then_reports(CaseRunner &r) -> void {
        auto end0 = Uandle::Invalid;
        auto end1 = Uandle::Invalid;
        if (!r.expect_status("channel_create",
                             ours::channel_create(ChannelCreateOptions::None, &end0, &end1),
                             Status::Ok)) {
            return;
        }

        constexpr auto PAYLOAD = std::array<u8, 4>{0x11, 0x22, 0x33, 0x44};
        r.expect_status("write before close",
                        ours::channel_write(end0, ChannelWriteOptions::None, PAYLOAD.data(),
                                            static_cast<u32>(PAYLOAD.size()), nullptr, 0),
                        Status::Ok);
        r.expect_status("close writer", ours::uandle_close(end0), Status::Ok);
        end0 = Uandle::Invalid;

        // Queued message must still be readable after peer closes.
        auto buf = std::array<u8, 8>{};
        auto actual_bytes = u32{0};
        auto actual_handles = u32{0};
        r.expect_status("drain queued message after peer close",
                        ours::channel_read(end1, ChannelReadOptions::None, buf.data(), nullptr,
                                           static_cast<u32>(buf.size()), 0, &actual_bytes,
                                           &actual_handles),
                        Status::Ok);
        r.check(actual_bytes == PAYLOAD.size() &&
                    std::memcmp(buf.data(), PAYLOAD.data(), PAYLOAD.size()) == 0,
                "drained payload mismatch");

        // Next read after queue drains must return PeerClosed.
        r.expect_status("read after drain returns PeerClosed",
                        ours::channel_read(end1, ChannelReadOptions::None, buf.data(), nullptr,
                                           static_cast<u32>(buf.size()), 0, &actual_bytes,
                                           &actual_handles),
                        Status::PeerClosed);

        // Writing to a peer-closed channel must return PeerClosed and consume
        // any passed handles so the caller cannot close them again.
        auto carried0 = Uandle::Invalid;
        auto carried1 = Uandle::Invalid;
        if (r.expect_status("create carried channel",
                            ours::channel_create(ChannelCreateOptions::None, &carried0, &carried1),
                            Status::Ok)) {
            r.expect_status("write to closed peer returns PeerClosed",
                            ours::channel_write(end1, ChannelWriteOptions::None, PAYLOAD.data(),
                                                static_cast<u32>(PAYLOAD.size()), &carried0, 1),
                            Status::PeerClosed);
            r.expect_status("consumed handle is already closed", ours::uandle_close(carried0),
                            Status::BadHandle);
            close_if_valid(carried1);
        }

        close_if_valid(end1);
    }

    auto test_port_wait_async_immediate_and_one_shot(CaseRunner &r) -> void {
        auto port = Uandle::Invalid;
        auto end0 = Uandle::Invalid;
        auto end1 = Uandle::Invalid;
        if (!r.expect_status("port_create", ours::port_create(PortCreateOptions::None, &port),
                             Status::Ok) ||
            !r.expect_status("channel_create",
                             ours::channel_create(ChannelCreateOptions::None, &end0, &end1),
                             Status::Ok)) {
            close_if_valid(port);
            return;
        }

        // Empty port with zero deadline must answer TimeOut immediately.
        auto packet = PortPacket{};
        r.expect_status("empty port_wait(0)", ours::port_wait(port, 0, &packet), Status::TimeOut);

        constexpr auto BYTE = u8{0xAB};
        r.expect_status("write before arm",
                        ours::channel_write(end0, ChannelWriteOptions::None, &BYTE, 1, nullptr, 0),
                        Status::Ok);

        constexpr auto KEY = u64{0x4242};
        r.expect_status(
            "arm on already-readable channel",
            ours::object_wait_async(end1, port, KEY, Signals::Readable, WaitAsyncOptions::None),
            Status::Ok);

        r.expect_status("port_wait receives immediate packet", ours::port_wait(port, 0, &packet),
                        Status::Ok);
        r.check(packet.key == KEY, "immediate packet key mismatch");
        r.check(packet.type == PacketType::SignalOne, "immediate packet type mismatch");
        r.check((packet.signal.observed & Signals::Readable) != Signals::None,
                "immediate packet missing Readable signal");

        // One-shot: even though the message was not read, no second packet is queued.
        r.expect_status("one-shot produces no duplicate packet", ours::port_wait(port, 0, &packet),
                        Status::TimeOut);

        close_if_valid(end0);
        close_if_valid(end1);
        close_if_valid(port);
    }

    auto test_port_wait_async_deferred_fifo_order(CaseRunner &r) -> void {
        auto port = Uandle::Invalid;
        auto a0 = Uandle::Invalid;
        auto a1 = Uandle::Invalid;
        auto b0 = Uandle::Invalid;
        auto b1 = Uandle::Invalid;
        if (!r.expect_status("port_create", ours::port_create(PortCreateOptions::None, &port),
                             Status::Ok) ||
            !r.expect_status("channel_create A",
                             ours::channel_create(ChannelCreateOptions::None, &a0, &a1),
                             Status::Ok) ||
            !r.expect_status("channel_create B",
                             ours::channel_create(ChannelCreateOptions::None, &b0, &b1),
                             Status::Ok)) {
            close_if_valid(a0);
            close_if_valid(a1);
            close_if_valid(port);
            return;
        }

        constexpr auto KEY_A = u64{0x101};
        constexpr auto KEY_B = u64{0x202};
        r.expect_status(
            "arm A",
            ours::object_wait_async(a1, port, KEY_A, Signals::Readable, WaitAsyncOptions::None),
            Status::Ok);
        r.expect_status(
            "arm B",
            ours::object_wait_async(b1, port, KEY_B, Signals::Readable, WaitAsyncOptions::None),
            Status::Ok);

        // Trigger B first, then A; packets must arrive B then A.
        constexpr auto BYTE = u8{1};
        r.expect_status("write B",
                        ours::channel_write(b0, ChannelWriteOptions::None, &BYTE, 1, nullptr, 0),
                        Status::Ok);
        r.expect_status("write A",
                        ours::channel_write(a0, ChannelWriteOptions::None, &BYTE, 1, nullptr, 0),
                        Status::Ok);

        auto first = PortPacket{};
        auto second = PortPacket{};
        r.expect_status("dequeue first packet", ours::port_wait(port, 0, &first), Status::Ok);
        r.expect_status("dequeue second packet", ours::port_wait(port, 0, &second), Status::Ok);
        r.check(first.key == KEY_B, "first packet should be B");
        r.check(second.key == KEY_A, "second packet should be A");

        close_if_valid(b0);
        close_if_valid(b1);
        close_if_valid(a0);
        close_if_valid(a1);
        close_if_valid(port);
    }

    auto test_port_wait_async_cancel_on_close_and_peer_closed_signal(CaseRunner &r) -> void {
        auto port = Uandle::Invalid;
        auto end0 = Uandle::Invalid;
        auto end1 = Uandle::Invalid;
        if (!r.expect_status("port_create", ours::port_create(PortCreateOptions::None, &port),
                             Status::Ok) ||
            !r.expect_status("channel_create",
                             ours::channel_create(ChannelCreateOptions::None, &end0, &end1),
                             Status::Ok)) {
            close_if_valid(port);
            return;
        }

        constexpr auto CANCELLED_KEY = u64{0x777};
        constexpr auto PEER_KEY = u64{0x888};
        r.expect_status("arm on end0",
                        ours::object_wait_async(end0, port, CANCELLED_KEY,
                                                Signals::Readable | Signals::PeerClosed,
                                                WaitAsyncOptions::None),
                        Status::Ok);
        r.expect_status("arm on end1",
                        ours::object_wait_async(end1, port, PEER_KEY, Signals::PeerClosed,
                                                WaitAsyncOptions::None),
                        Status::Ok);

        // Closing end0 must cancel end0's armed wait silently and trigger
        // PeerClosed on end1.
        r.expect_status("close end0", ours::uandle_close(end0), Status::Ok);
        end0 = Uandle::Invalid;

        auto packet = PortPacket{};
        r.expect_status("receive PeerClosed for end1", ours::port_wait(port, 0, &packet),
                        Status::Ok);
        r.check(packet.key == PEER_KEY, "expected end1 PeerClosed packet");
        r.check((packet.signal.observed & Signals::PeerClosed) != Signals::None,
                "PeerClosed signal bit missing");

        // No packet for the closed handle's own wait.
        r.expect_status("no packet for cancelled wait", ours::port_wait(port, 0, &packet),
                        Status::TimeOut);

        close_if_valid(end1);
        close_if_valid(port);
    }

    auto test_handle_close_invalid_and_double_close(CaseRunner &r) -> void {
        // Closing Uandle::Invalid is a defined no-op returning Ok.
        r.expect_status("close Invalid", ours::uandle_close(Uandle::Invalid), Status::Ok);

        auto port = Uandle::Invalid;
        if (!r.expect_status("port_create", ours::port_create(PortCreateOptions::None, &port),
                             Status::Ok)) {
            return;
        }
        r.expect_status("first close", ours::uandle_close(port), Status::Ok);
        r.expect_status("double close returns BadHandle", ours::uandle_close(port),
                        Status::BadHandle);
    }

    auto test_vmo_reads_zero_until_written_and_keeps_its_bounds(CaseRunner &r) -> void {
        // Far more than is touched: a VMO takes memory only where it is written.
        constexpr auto SIZE = u64{64} << 20;
        constexpr auto MARK = std::array<u8, 4>{0xDE, 0xAD, 0xBE, 0xEF};
        constexpr auto ZEROS = std::array<u8, 4>{};
        auto vmo = Uandle::Invalid;
        if (!r.expect_status("vmo_create", ours::vmo_create(SIZE, ours::VmoOptions::None, &vmo),
                             Status::Ok)) {
            return;
        }
        auto back = MARK;
        r.expect_status("read unwritten",
                        ours::vmo_read(vmo, back.data(), SIZE - back.size(), back.size()),
                        Status::Ok);
        r.check(back == ZEROS, "bytes nobody wrote are not zero");

        // Across a page boundary, so that both pages are made.
        constexpr auto ACROSS = u64{4094};
        r.expect_status("write", ours::vmo_write(vmo, MARK.data(), ACROSS, MARK.size()),
                        Status::Ok);
        r.expect_status("read back", ours::vmo_read(vmo, back.data(), ACROSS, back.size()),
                        Status::Ok);
        r.check(back == MARK, "bytes do not read back");

        r.expect_status("write across the end",
                        ours::vmo_write(vmo, MARK.data(), SIZE - 1, MARK.size()),
                        Status::OutOfRange);
        r.expect_status("read of the last byte", ours::vmo_read(vmo, back.data(), SIZE - 1, 1),
                        Status::Ok);
        r.check(back[0] == 0, "a refused write wrote something");
        r.expect_status("read past the end", ours::vmo_read(vmo, back.data(), SIZE, 1),
                        Status::OutOfRange);
        close_if_valid(vmo);
    }

    auto test_debug_write_rejects_oversized_buffer(CaseRunner &r) -> void {
        auto oversized = std::array<char, ours::MAX_DEBUG_WRITE + 1>{};
        oversized.fill('x');
        r.expect_status("debug_write > MAX_DEBUG_WRITE",
                        ours::debug_write(oversized.data(), oversized.size()), Status::OutOfRange);
    }

    struct CaseEntry final {
        std::string_view name;
        auto (*fn)(CaseRunner &) -> void;
    };

    constexpr auto CASES = std::array<CaseEntry, 8>{
        CaseEntry{"ChannelFifoAndPartialBuffers", test_channel_fifo_and_partial_buffers},
        CaseEntry{"ChannelPeerClosedDrainsThenReports",
                  test_channel_peer_closed_drains_then_reports},
        CaseEntry{"PortWaitAsyncImmediateAndOneShot", test_port_wait_async_immediate_and_one_shot},
        CaseEntry{"PortWaitAsyncDeferredFifoOrder", test_port_wait_async_deferred_fifo_order},
        CaseEntry{"PortWaitAsyncCancelOnCloseAndPeerClosed",
                  test_port_wait_async_cancel_on_close_and_peer_closed_signal},
        CaseEntry{"HandleCloseInvalidAndDoubleClose", test_handle_close_invalid_and_double_close},
        CaseEntry{"VmoReadsZeroUntilWrittenAndKeepsItsBounds",
                  test_vmo_reads_zero_until_written_and_keeps_its_bounds},
        CaseEntry{"DebugWriteRejectsOversizedBuffer", test_debug_write_rejects_oversized_buffer},
    };
} // namespace

auto run_all(Reporter const &reporter) -> Summary {
    auto summary = Summary{};
    for (auto const &entry: CASES) {
        auto runner = CaseRunner(reporter, entry.name);
        entry.fn(runner);
        if (runner.ok()) {
            summary.passed += 1;
        } else {
            summary.failed += 1;
        }
    }
    return summary;
}

} // namespace contract
