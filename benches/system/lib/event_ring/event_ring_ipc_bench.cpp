/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Host bare-metal multi-scenario benchmark pitting the real traditional 3-component userspace
/// IPC/service stack (//system/lib/loop + //system/lib/server + //system/lib/wire over Channel,
/// Port, and bound Interrupt vDSO primitives) against the unified EventRing + badged ECS
/// capability + stackless C++20 CoroServiceHost stack, for docs/perf/261220/event-ring-ipc.md.
///
/// Scenarios:
///   1-msg-rtt             1-client unbatched synchronous 2-way inline RPC round-trip;
///   16-batch-rtt          1-client pipelined 16-message 2-way inline RPC batch;
///   32-client-fan-in      32 concurrent client sessions multiplexed in a 32K pseudo-random order;
///   4k-payload-rpc        4096-byte bulk data digest RPC (Channel 2x copy vs FrameSlice 0-copy);
///   irq-wakeup-ack-rpc    async driver RPC parked on virtual IRQ -> wakeup -> ack -> reply;
///   32-session-lifecycle  minting/connecting and tearing down/revoking 32 isolated client sessions.
#include <ours/channel.hpp>
#include <ours/event_ring.hpp>
#include <ours/interrupt.hpp>
#include <ours/object.hpp>
#include <ours/port.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <cstdio>
#include <cstring>

#include <ecs_cap/capability.hpp>
#include <ecs_cap/entity_id.hpp>
#include <ecs_cap/quota_pool.hpp>
#include <ecs_cap/soa_pool.hpp>
#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>
#include <event_ring/router.hpp>
#include <ioservice/outgoing.hpp>
#include <loop/loop.hpp>
#include <server/server.hpp>
#include <svc_coro/contract.hpp>
#include <svc_coro/coro_host.hpp>
#include <wire/wire.hpp>

namespace {
using Clock = std::chrono::steady_clock;

constexpr usize SAMPLES = 30;
constexpr usize WARMUP_SAMPLES = 3;
constexpr usize INLINE_RPCS_PER_ROUND = usize{1} << 14;     // 16384 2-way RPCs per sample
constexpr usize BULK_RPCS_PER_ROUND = usize{1} << 11;       // 2048 4-KiB RPCs per sample
constexpr usize IRQ_RPCS_PER_ROUND = usize{1} << 13;        // 8192 IRQ-parked RPCs per sample
constexpr usize LIFECYCLE_CYCLES_PER_ROUND = usize{1} << 9; // 512 x 32-session cycles per sample

constexpr usize BATCH_SIZE = 16;
constexpr usize FAN_IN_CLIENTS = 32;
constexpr usize ORDER_LENGTH = usize{1} << 15;
// Channel caps total message bytes at CHANNEL_MAX_MSG_BYTES (4096), leaving 4080 payload bytes
// after wire::HEADER_SIZE (16); test at Channel's exact 4096-byte architectural ceiling.
constexpr usize PAYLOAD_4K_BYTES = ours::CHANNEL_MAX_MSG_BYTES - wire::HEADER_SIZE;
constexpr usize PAYLOAD_4K_WORDS = PAYLOAD_4K_BYTES / sizeof(u64);
constexpr u64 BENCH_IRQ_KEY = 0x77;

auto elapsed_ns(Clock::time_point const from, Clock::time_point const to) -> double {
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
}

auto keep(u64 const value) -> void {
    asm volatile("" : : "r"(value) : "memory");
}

[[nodiscard]]
auto fold_words_4k(u64 const *const words) noexcept -> u64 {
    u64 acc = 0x9E37'79B9'7F4A'7C15ull;
    for (usize i = 0; i < PAYLOAD_4K_WORDS; ++i) {
        acc = (acc ^ (words[i] + (i * 0x1000'0001'0000'0001ull))) * 0xBF58'476D'1CE4'E5B9ull;
    }
    return acc ^ (acc >> 31u);
}

// ===========================================================================
// Fast O(1) flat-slot host vDSO model for Channel, Port, and VirtualInterrupt.
// Eliminates std::map / dynamic heap overhead from fake_kernel.cpp so the host
// benchmark measures the genuine architectural cost of Loop + ProtocolServer +
// wire + Port/Channel/Interrupt transitions without any container handicap.
// ===========================================================================

class FlatVdsoKernel final {
  public:
    static constexpr usize MAX_HANDLES = 256;
    static constexpr usize CHANNEL_QUEUE_CAP = 64;
    static constexpr usize PORT_QUEUE_CAP = 128;
    static constexpr usize MAX_INLINE_MSG_BYTES = 4224; // Fits 16B wire header + 4096B payload

    enum class ObjKind : u8 {
        Free = 0,
        Channel = 1,
        Port = 2,
        Interrupt = 3,
    };

    struct ChannelMsg {
        u32 num_bytes = 0;
        u32 num_handles = 0;
        std::array<u8, MAX_INLINE_MSG_BYTES> bytes{};
        std::array<ours::Uandle, 4> handles{};
    };

    struct ChannelEnd {
        u32 peer_idx = 0;
        bool peer_closed = false;
        u32 msg_head = 0;
        u32 msg_count = 0;
        std::array<ChannelMsg, CHANNEL_QUEUE_CAP> queue{};

        bool wait_armed = false;
        u32 wait_port_idx = 0;
        u64 wait_key = 0;
        ours::Signals wait_signals = ours::Signals::None;
    };

    struct PortState {
        ours::PortCreateOptions options = ours::PortCreateOptions::None;
        u32 pkt_head = 0;
        u32 pkt_count = 0;
        std::array<ours::PortPacket, PORT_QUEUE_CAP> packets{};
    };

    struct InterruptState {
        bool bound = false;
        u32 port_idx = 0;
        u64 key = 0;
        bool in_flight = false;
        bool pending = false;
        ours::Instant pending_ts = 0;
    };

    auto reset() noexcept -> void {
        m_transitions = 0;
        m_free_top = 0;
        for (u32 i = static_cast<u32>(MAX_HANDLES - 1); i >= 1; --i) {
            m_kinds[i] = ObjKind::Free;
            m_free_stack[m_free_top++] = i;
        }
        m_kinds[0] = ObjKind::Free;
    }

    [[nodiscard]]
    auto transitions() const noexcept -> u64 {
        return m_transitions;
    }

    auto reset_transitions() noexcept -> void {
        m_transitions = 0;
    }

    auto channel_create(ours::Uandle *const out0, ours::Uandle *const out1) noexcept
        -> ours::Status {
        ++m_transitions;
        if (m_free_top < 2) {
            return ours::Status::NoResource;
        }
        auto const i0 = alloc_slot(ObjKind::Channel);
        auto const i1 = alloc_slot(ObjKind::Channel);
        init_channel_end(i0, i1);
        init_channel_end(i1, i0);
        *out0 = to_handle(i0);
        *out1 = to_handle(i1);
        return ours::Status::Ok;
    }

    auto channel_write(ours::Uandle const ch, void const *const bytes, u32 const num_bytes,
                       ours::Uandle const *const handles, u32 const num_handles) noexcept
        -> ours::Status {
        ++m_transitions;
        auto const idx = from_handle(ch);
        if (idx == 0 || m_kinds[idx] != ObjKind::Channel) {
            return ours::Status::BadHandle;
        }
        if (num_bytes > MAX_INLINE_MSG_BYTES || num_handles > 4) {
            return ours::Status::OutOfRange;
        }
        auto &self = m_channels[idx];
        if (self.peer_closed || self.peer_idx == 0) {
            for (u32 h = 0; h < num_handles; ++h) {
                auto _ = close_raw(handles[h]);
            }
            return ours::Status::PeerClosed;
        }
        auto &peer = m_channels[self.peer_idx];
        if (peer.msg_count >= CHANNEL_QUEUE_CAP) {
            return ours::Status::NoResource;
        }
        auto const slot = (peer.msg_head + peer.msg_count) & (CHANNEL_QUEUE_CAP - 1u);
        auto &dst = peer.queue[slot];
        dst.num_bytes = num_bytes;
        dst.num_handles = num_handles;
        if (num_bytes != 0) {
            std::memcpy(dst.bytes.data(), bytes, num_bytes);
        }
        for (u32 h = 0; h < num_handles; ++h) {
            dst.handles[h] = handles[h];
        }
        ++peer.msg_count;
        maybe_fire_channel(peer);
        return ours::Status::Ok;
    }

    auto channel_read(ours::Uandle const ch, void *const bytes, ours::Uandle *const handles,
                      u32 const max_bytes, u32 const max_handles, u32 *const actual_bytes,
                      u32 *const actual_handles) noexcept -> ours::Status {
        ++m_transitions;
        auto const idx = from_handle(ch);
        if (idx == 0 || m_kinds[idx] != ObjKind::Channel) {
            return ours::Status::BadHandle;
        }
        auto &self = m_channels[idx];
        if (self.msg_count == 0) {
            *actual_bytes = 0;
            *actual_handles = 0;
            return self.peer_closed ? ours::Status::PeerClosed : ours::Status::ShouldWait;
        }
        auto const &front = self.queue[self.msg_head];
        *actual_bytes = front.num_bytes;
        *actual_handles = front.num_handles;
        if (front.num_bytes > max_bytes || front.num_handles > max_handles) {
            return ours::Status::BufferTooSmall;
        }
        if (front.num_bytes != 0) {
            std::memcpy(bytes, front.bytes.data(), front.num_bytes);
        }
        for (u32 h = 0; h < front.num_handles; ++h) {
            handles[h] = front.handles[h];
        }
        self.msg_head = (self.msg_head + 1u) & (CHANNEL_QUEUE_CAP - 1u);
        --self.msg_count;
        return ours::Status::Ok;
    }

    auto port_create(ours::PortCreateOptions const options, ours::Uandle *const out) noexcept
        -> ours::Status {
        ++m_transitions;
        if (m_free_top < 1) {
            return ours::Status::NoResource;
        }
        auto const idx = alloc_slot(ObjKind::Port);
        m_ports[idx].options = options;
        m_ports[idx].pkt_head = 0;
        m_ports[idx].pkt_count = 0;
        *out = to_handle(idx);
        return ours::Status::Ok;
    }

    auto port_wait(ours::Uandle const port, ours::Instant const deadline,
                   ours::PortPacket *const out) noexcept -> ours::Status {
        ++m_transitions;
        auto const idx = from_handle(port);
        if (idx == 0 || m_kinds[idx] != ObjKind::Port) {
            return ours::Status::BadHandle;
        }
        auto &p = m_ports[idx];
        if (p.pkt_count == 0) {
            return deadline == 0 ? ours::Status::TimeOut : ours::Status::BadState;
        }
        *out = p.packets[p.pkt_head];
        p.pkt_head = (p.pkt_head + 1u) & (PORT_QUEUE_CAP - 1u);
        --p.pkt_count;
        return ours::Status::Ok;
    }

    auto object_wait_async(ours::Uandle const handle, ours::Uandle const port, u64 const key,
                           ours::Signals const signals,
                           ours::WaitAsyncOptions const options) noexcept -> ours::Status {
        ++m_transitions;
        if (options != ours::WaitAsyncOptions::None) {
            return ours::Status::InvArgs;
        }
        auto const h_idx = from_handle(handle);
        auto const p_idx = from_handle(port);
        if (h_idx == 0 || m_kinds[h_idx] != ObjKind::Channel || p_idx == 0 ||
            m_kinds[p_idx] != ObjKind::Port) {
            return ours::Status::BadHandle;
        }
        auto &ch = m_channels[h_idx];
        ch.wait_armed = true;
        ch.wait_port_idx = p_idx;
        ch.wait_key = key;
        ch.wait_signals = signals;
        maybe_fire_channel(ch);
        return ours::Status::Ok;
    }

    auto interrupt_create(ours::InterruptOptions const options, ours::Uandle *const out) noexcept
        -> ours::Status {
        ++m_transitions;
        if (options != ours::InterruptOptions::Virtual) {
            return ours::Status::InvArgs;
        }
        if (m_free_top < 1) {
            return ours::Status::NoResource;
        }
        auto const idx = alloc_slot(ObjKind::Interrupt);
        m_interrupts[idx] = InterruptState{};
        *out = to_handle(idx);
        return ours::Status::Ok;
    }

    auto interrupt_bind(ours::Uandle const irq_h, ours::Uandle const port_h, u64 const key,
                        ours::InterruptBindOptions const options) noexcept -> ours::Status {
        ++m_transitions;
        auto const i_idx = from_handle(irq_h);
        auto const p_idx = from_handle(port_h);
        if (i_idx == 0 || m_kinds[i_idx] != ObjKind::Interrupt || p_idx == 0 ||
            m_kinds[p_idx] != ObjKind::Port) {
            return ours::Status::BadHandle;
        }
        if (m_ports[p_idx].options != ours::PortCreateOptions::BindToInterrupt) {
            return ours::Status::BadType;
        }
        auto &irq = m_interrupts[i_idx];
        if (options == ours::InterruptBindOptions::Bind) {
            if (irq.bound) {
                return ours::Status::AlreadyBound;
            }
            irq.bound = true;
            irq.port_idx = p_idx;
            irq.key = key;
            if (irq.pending && !irq.in_flight) {
                push_irq_packet(irq, irq.pending_ts);
                irq.pending = false;
            }
            return ours::Status::Ok;
        }
        if (options == ours::InterruptBindOptions::Unbind) {
            irq.bound = false;
            irq.port_idx = 0;
            return ours::Status::Ok;
        }
        return ours::Status::InvArgs;
    }

    auto interrupt_trigger(ours::Uandle const irq_h, ours::InterruptTriggerOptions const options,
                           ours::Instant const timestamp) noexcept -> ours::Status {
        ++m_transitions;
        if (options != ours::InterruptTriggerOptions::None) {
            return ours::Status::InvArgs;
        }
        auto const i_idx = from_handle(irq_h);
        if (i_idx == 0 || m_kinds[i_idx] != ObjKind::Interrupt) {
            return ours::Status::BadHandle;
        }
        auto &irq = m_interrupts[i_idx];
        if (!irq.bound || irq.in_flight) {
            if (!irq.pending) {
                irq.pending = true;
                irq.pending_ts = timestamp;
            }
            return ours::Status::Ok;
        }
        push_irq_packet(irq, timestamp);
        return ours::Status::Ok;
    }

    auto interrupt_ack(ours::Uandle const irq_h) noexcept -> ours::Status {
        ++m_transitions;
        auto const i_idx = from_handle(irq_h);
        if (i_idx == 0 || m_kinds[i_idx] != ObjKind::Interrupt) {
            return ours::Status::BadHandle;
        }
        auto &irq = m_interrupts[i_idx];
        if (!irq.bound) {
            return ours::Status::BadState;
        }
        if (!irq.in_flight) {
            return ours::Status::Ok;
        }
        if (irq.pending) {
            irq.pending = false;
            irq.in_flight = false;
            push_irq_packet(irq, irq.pending_ts);
            return ours::Status::Ok;
        }
        irq.in_flight = false;
        return ours::Status::Ok;
    }

    auto handle_close(ours::Uandle const h) noexcept -> ours::Status {
        ++m_transitions;
        return close_raw(h);
    }

  private:
    [[nodiscard]]
    static constexpr auto to_handle(u32 const idx) noexcept -> ours::Uandle {
        return static_cast<ours::Uandle>((idx << 2u) | 3u);
    }

    [[nodiscard]]
    static constexpr auto from_handle(ours::Uandle const h) noexcept -> u32 {
        auto const raw = static_cast<u32>(h);
        if ((raw & 3u) != 3u) {
            return 0;
        }
        auto const idx = raw >> 2u;
        return idx < MAX_HANDLES ? idx : 0u;
    }

    [[nodiscard]]
    auto alloc_slot(ObjKind const kind) noexcept -> u32 {
        auto const idx = m_free_stack[--m_free_top];
        m_kinds[idx] = kind;
        return idx;
    }

    auto init_channel_end(u32 const idx, u32 const peer_idx) noexcept -> void {
        auto &ch = m_channels[idx];
        ch.peer_idx = peer_idx;
        ch.peer_closed = false;
        ch.msg_head = 0;
        ch.msg_count = 0;
        ch.wait_armed = false;
        ch.wait_port_idx = 0;
        ch.wait_key = 0;
        ch.wait_signals = ours::Signals::None;
    }

    [[nodiscard]]
    static constexpr auto signals_of(ChannelEnd const &ch) noexcept -> ours::Signals {
        auto sig = ours::Signals::None;
        if (ch.msg_count > 0) {
            sig |= ours::Signals::Readable;
        }
        sig |= ch.peer_closed ? ours::Signals::PeerClosed : ours::Signals::Writable;
        return sig;
    }

    auto push_port_packet(u32 const port_idx, ours::PortPacket const &pkt) noexcept -> void {
        if (port_idx == 0 || m_kinds[port_idx] != ObjKind::Port) {
            return;
        }
        auto &p = m_ports[port_idx];
        if (p.pkt_count >= PORT_QUEUE_CAP) {
            return;
        }
        auto const slot = (p.pkt_head + p.pkt_count) & (PORT_QUEUE_CAP - 1u);
        p.packets[slot] = pkt;
        ++p.pkt_count;
    }

    auto maybe_fire_channel(ChannelEnd &ch) noexcept -> void {
        if (!ch.wait_armed) {
            return;
        }
        auto const observed = signals_of(ch);
        if ((observed & ch.wait_signals) == ours::Signals::None) {
            return;
        }
        ch.wait_armed = false;
        ours::PortPacket pkt{};
        pkt.key = ch.wait_key;
        pkt.type = ours::PacketType::SignalOne;
        pkt.status = ours::Status::Ok;
        pkt.signal = ours::PacketSignal{ch.wait_signals, observed, 1, 0, 0};
        push_port_packet(ch.wait_port_idx, pkt);
    }

    auto push_irq_packet(InterruptState &irq, ours::Instant const ts) noexcept -> void {
        irq.in_flight = true;
        ours::PortPacket pkt{};
        pkt.key = irq.key;
        pkt.type = ours::PacketType::Interrupt;
        pkt.status = ours::Status::Ok;
        pkt.interrupt = ours::PacketInterrupt{ts, 0, 0, 0};
        push_port_packet(irq.port_idx, pkt);
    }

    auto close_raw(ours::Uandle const h) noexcept -> ours::Status {
        if (h == ours::Uandle::Invalid) {
            return ours::Status::Ok;
        }
        auto const idx = from_handle(h);
        if (idx == 0 || m_kinds[idx] == ObjKind::Free) {
            return ours::Status::BadHandle;
        }
        auto const kind = m_kinds[idx];
        m_kinds[idx] = ObjKind::Free;
        if (kind == ObjKind::Channel) {
            auto &self = m_channels[idx];
            self.wait_armed = false;
            self.msg_count = 0;
            if (!self.peer_closed && self.peer_idx != 0 &&
                m_kinds[self.peer_idx] == ObjKind::Channel) {
                auto &peer = m_channels[self.peer_idx];
                peer.peer_idx = 0;
                peer.peer_closed = true;
                maybe_fire_channel(peer);
            }
            self.peer_idx = 0;
        }
        m_free_stack[m_free_top++] = idx;
        return ours::Status::Ok;
    }

    u64 m_transitions = 0;
    u32 m_free_top = 0;
    std::array<u32, MAX_HANDLES> m_free_stack{};
    std::array<ObjKind, MAX_HANDLES> m_kinds{};
    std::array<ChannelEnd, MAX_HANDLES> m_channels{};
    std::array<PortState, MAX_HANDLES> m_ports{};
    std::array<InterruptState, MAX_HANDLES> m_interrupts{};
};

auto host_kernel() noexcept -> FlatVdsoKernel & {
    static auto KERNEL = std::make_unique<FlatVdsoKernel>();
    return *KERNEL;
}
} // namespace

// Exact vDSO entry definitions bound by //system/lib/loop and //system/lib/server.
auto ours::channel_create(ChannelCreateOptions, Uandle *const out0, Uandle *const out1) -> Status {
    return host_kernel().channel_create(out0, out1);
}

auto ours::channel_write(Uandle const channel, ChannelWriteOptions, void const *const bytes,
                         u32 const num_bytes, Uandle const *const handles, u32 const num_handles)
    -> Status {
    return host_kernel().channel_write(channel, bytes, num_bytes, handles, num_handles);
}

auto ours::channel_read(Uandle const channel, ChannelReadOptions, void *const bytes,
                        Uandle *const handles, u32 const num_bytes, u32 const num_handles,
                        u32 *const actual_bytes, u32 *const actual_handles) -> Status {
    return host_kernel().channel_read(channel, bytes, handles, num_bytes, num_handles, actual_bytes,
                                      actual_handles);
}

auto ours::handle_close(Uandle const handle) -> Status {
    return host_kernel().handle_close(handle);
}

auto ours::handle_duplicate(Uandle, Rights, Uandle *) -> Status {
    return Status::NotSupported;
}

auto ours::port_create(PortCreateOptions const options, Uandle *const out) -> Status {
    return host_kernel().port_create(options, out);
}

auto ours::port_wait(Uandle const port, Instant const deadline, PortPacket *const packet)
    -> Status {
    return host_kernel().port_wait(port, deadline, packet);
}

auto ours::object_wait_async(Uandle const handle, Uandle const port, u64 const key,
                             Signals const signals, WaitAsyncOptions const options) -> Status {
    return host_kernel().object_wait_async(handle, port, key, signals, options);
}

auto ours::interrupt_create(Uandle, u32, InterruptOptions const options, Uandle *const out)
    -> Status {
    return host_kernel().interrupt_create(options, out);
}

auto ours::interrupt_bind(Uandle const handle, Uandle const port, u64 const key,
                          InterruptBindOptions const options) -> Status {
    return host_kernel().interrupt_bind(handle, port, key, options);
}

auto ours::interrupt_trigger(Uandle const handle, InterruptTriggerOptions const options,
                             Instant const timestamp) -> Status {
    return host_kernel().interrupt_trigger(handle, options, timestamp);
}

auto ours::interrupt_ack(Uandle const handle) -> Status {
    return host_kernel().interrupt_ack(handle);
}

auto ours::debug_write(char const *, usize) -> Status {
    return Status::Ok;
}

namespace {
// ===========================================================================
// Shared RPC protocol contracts (wire codec for Baseline, RpcMethod for Stage 1)
// ===========================================================================

constexpr auto WIRE_ACCUMULATE = wire::method("ours.bench.Accumulate", wire::MethodKind::TwoWay);
constexpr auto WIRE_BULK_DIGEST = wire::method("ours.bench.BulkDigest", wire::MethodKind::TwoWay);
constexpr auto WIRE_ASYNC_IO = wire::method("ours.bench.AsyncIo", wire::MethodKind::TwoWay);
static_assert(wire::all_distinct(WIRE_ACCUMULATE, WIRE_BULK_DIGEST, WIRE_ASYNC_IO));

constexpr usize WIRE_ACCUM_REQ_BYTES = wire::HEADER_SIZE + sizeof(u64);
constexpr usize WIRE_BULK_REQ_BYTES = wire::HEADER_SIZE + PAYLOAD_4K_BYTES;
constexpr usize WIRE_ASYNC_REQ_BYTES = wire::HEADER_SIZE + sizeof(u64);
constexpr usize WIRE_TWO_WORD_REPLY_BYTES = wire::STATUS_FORM_SIZE + 2 * sizeof(u64);

struct BenchReq {
    u64 value = 0;
};

struct BenchResp {
    u64 result = 0;
    u64 echoed_badge = 0;
};

using BenchAccumulate = svc_coro::RpcMethod<"ours.bench.Accumulate", BenchReq, BenchResp>;
using BenchBulkDigest =
    svc_coro::RpcMethod<"ours.bench.BulkDigest", event_ring::FrameSliceDesc, BenchResp>;
using BenchAsyncIo = svc_coro::RpcMethod<"ours.bench.AsyncIo", BenchReq, BenchResp>;
using BenchProtocol = svc_coro::Protocol<BenchAccumulate, BenchBulkDigest, BenchAsyncIo>;

// ===========================================================================
// Baseline: real server::ProtocolServer + loop::Loop + wire + Port/Interrupt
// ===========================================================================

class LegacyBenchServer final: public server::ProtocolServer<LegacyBenchServer, FAN_IN_CLIENTS> {
  public:
    using Base = server::ProtocolServer<LegacyBenchServer, FAN_IN_CLIENTS>;
    using Storage = typename Base::Storage;

    struct DeferredIoSlot {
        bool active = false;
        ours::Uandle channel = ours::Uandle::Invalid;
        u32 txid = 0;
        u64 session_id = 0;
        u64 req_tag = 0;
    };

    LegacyBenchServer(Storage &storage, loop::Loop &loop, std::array<u64, FAN_IN_CLIENTS> &totals)
        : Base(storage, loop), m_totals(totals) {}

    auto register_session(ours::Uandle const server_ch, u64 const session_id) -> void {
        auto const raw = static_cast<u32>(server_ch) >> 2u;
        if (raw < m_channel_to_session.size()) {
            m_channel_to_session[raw] = session_id;
        }
        static_cast<ioservice::Handler &>(*this).connect(server_ch);
    }

    auto bind_irq(ours::Uandle const irq_handle, ours::Uandle const irq_port) noexcept -> void {
        m_irq = irq_handle;
        m_irq_port = irq_port;
    }

    auto on_message(ours::Uandle const channel, wire::Header const &header,
                    wire::Message const message) -> loop::Action {
        auto const raw = static_cast<u32>(channel) >> 2u;
        auto const session_id =
            raw < m_channel_to_session.size() ? m_channel_to_session[raw] : u64{1};
        auto const idx = static_cast<usize>(session_id - 1u);

        if (header.ordinal == WIRE_ACCUMULATE.ordinal) {
            if (message.bytes.size() != WIRE_ACCUM_REQ_BYTES) {
                return close_client(channel);
            }
            auto const delta = wire::load<u64>(message.bytes, wire::HEADER_SIZE);
            m_totals[idx] += delta;
            return send_two_words(channel, WIRE_ACCUMULATE, header.txid, m_totals[idx], session_id);
        }

        if (header.ordinal == WIRE_BULK_DIGEST.ordinal) {
            if (message.bytes.size() != WIRE_BULK_REQ_BYTES) {
                return close_client(channel);
            }
            std::array<u64, PAYLOAD_4K_WORDS> aligned_words{};
            std::memcpy(aligned_words.data(), message.bytes.data() + wire::HEADER_SIZE,
                        PAYLOAD_4K_BYTES);
            auto const digest = fold_words_4k(aligned_words.data());
            m_totals[idx] ^= digest;
            return send_two_words(channel, WIRE_BULK_DIGEST, header.txid, digest, session_id);
        }

        if (header.ordinal == WIRE_ASYNC_IO.ordinal) {
            if (message.bytes.size() != WIRE_ASYNC_REQ_BYTES) {
                return close_client(channel);
            }
            auto const tag = wire::load<u64>(message.bytes, wire::HEADER_SIZE);
            m_parked = DeferredIoSlot{
                .active = true,
                .channel = channel,
                .txid = header.txid,
                .session_id = session_id,
                .req_tag = tag,
            };
            // Kick virtual device interrupt (Deferred-reply pattern from server/README.md).
            auto _ = ours::interrupt_trigger(m_irq, ours::InterruptTriggerOptions::None,
                                             static_cast<ours::Instant>(tag + 1000u));
            return loop::Action::Rearm;
        }

        return close_client(channel);
    }

    auto service_irq_port() -> void {
        ours::PortPacket pkt{};
        while (ours::port_wait(m_irq_port, 0, &pkt) == ours::Status::Ok) {
            if (pkt.type != ours::PacketType::Interrupt || pkt.key != BENCH_IRQ_KEY) {
                continue;
            }
            auto _ = ours::interrupt_ack(m_irq);
            if (!m_parked.active) {
                continue;
            }
            auto const parked = m_parked;
            m_parked.active = false;
            auto const idx = static_cast<usize>(parked.session_id - 1u);
            auto const combined = static_cast<u64>(pkt.interrupt.timestamp) ^ parked.req_tag;
            m_totals[idx] += combined;
            auto _ = send_two_words(parked.channel, WIRE_ASYNC_IO, parked.txid, m_totals[idx],
                                    parked.session_id);
        }
    }

  private:
    auto send_two_words(ours::Uandle const channel, wire::Method const &method, u32 const txid,
                        u64 const first, u64 const second) -> loop::Action {
        auto out = wire::start_ok_reply(reply_buffer(), WIRE_TWO_WORD_REPLY_BYTES, method, txid);
        if (out.is_err()) {
            return close_client(channel);
        }
        wire::store<u64>(*out, wire::STATUS_FORM_SIZE, first);
        wire::store<u64>(*out, wire::STATUS_FORM_SIZE + sizeof(u64), second);
        if (reply(channel, wire::Message{.bytes = *out, .handles = {}}) != ours::Status::Ok) {
            return close_client(channel);
        }
        return loop::Action::Rearm;
    }

    std::array<u64, FAN_IN_CLIENTS> &m_totals;
    std::array<u64, FlatVdsoKernel::MAX_HANDLES> m_channel_to_session{};
    ours::Uandle m_irq = ours::Uandle::Invalid;
    ours::Uandle m_irq_port = ours::Uandle::Invalid;
    DeferredIoSlot m_parked{};
};

struct LegacyRealFixture {
    LegacyBenchServer::Storage storage{};
    std::array<loop::Slot, FAN_IN_CLIENTS> slots{};
    std::array<ours::Uandle, FAN_IN_CLIENTS> client_channels{};
    std::array<u64, FAN_IN_CLIENTS> totals{};
    ours::Uandle loop_port = ours::Uandle::Invalid;
    ours::Uandle irq_port = ours::Uandle::Invalid;
    ours::Uandle irq_handle = ours::Uandle::Invalid;
    std::unique_ptr<loop::Loop> loop{};
    std::unique_ptr<LegacyBenchServer> server{};

    auto setup(usize const active_clients, bool const with_irq) -> bool {
        loop.reset();
        server.reset();
        host_kernel().reset();
        totals.fill(0);
        client_channels.fill(ours::Uandle::Invalid);
        for (auto &c: storage.clients) {
            c.channel = ours::Uandle::Invalid;
            c.dead = false;
        }

        if (ours::port_create(ours::PortCreateOptions::None, &loop_port) != ours::Status::Ok) {
            return false;
        }
        loop = std::make_unique<loop::Loop>(
            loop_port, std::span<loop::Slot>{slots}.first(std::max<usize>(active_clients, 1)));
        server = std::make_unique<LegacyBenchServer>(storage, *loop, totals);

        for (usize i = 0; i < active_clients; ++i) {
            ours::Uandle c_end = ours::Uandle::Invalid;
            ours::Uandle s_end = ours::Uandle::Invalid;
            if (ours::channel_create(ours::ChannelCreateOptions::None, &c_end, &s_end) !=
                ours::Status::Ok) {
                return false;
            }
            client_channels[i] = c_end;
            server->register_session(s_end, static_cast<u64>(i + 1u));
        }

        if (with_irq) {
            if (ours::port_create(ours::PortCreateOptions::BindToInterrupt, &irq_port) !=
                    ours::Status::Ok ||
                ours::interrupt_create(ours::Uandle::Invalid, 0, ours::InterruptOptions::Virtual,
                                       &irq_handle) != ours::Status::Ok ||
                ours::interrupt_bind(irq_handle, irq_port, BENCH_IRQ_KEY,
                                     ours::InterruptBindOptions::Bind) != ours::Status::Ok) {
                return false;
            }
            server->bind_irq(irq_handle, irq_port);
        }

        host_kernel().reset_transitions();
        return true;
    }

    [[nodiscard]]
    static constexpr auto server_bytes(usize const active_clients) noexcept -> usize {
        // ProtocolServer::Storage (2x 64 KiB shared message buffers + client entries) + Loop slots.
        return 2 * wire::MAX_MESSAGE_BYTES +
               active_clients * (sizeof(LegacyBenchServer::Client) + sizeof(loop::Slot));
    }
};

// ===========================================================================
// Stage 1: SharedRingPage SPSC + ECS CapTable/QuotaLedger + CoroServiceHost
// ===========================================================================

struct ReplyRoute {
    u32 correlation_id = 0;
};

struct FrameEntry {
    u8 *base = nullptr;
    u64 size_bytes = 0;
};

struct HostHwToken {
    bool bound = false;
    u64 vector_badge = 0;
    bool in_flight = false;
    bool pending = false;
    u64 pending_ts = 0;
};

struct EventRingRealFixture {
    using SharedPage = event_ring::SharedRingPage<ours::EVENT_RING_CAPACITY>;
    static constexpr u32 LOCAL_REPLIES = 64;

    SharedPage client_page{};
    SharedPage server_page{};
    alignas(64) std::array<u64, PAYLOAD_4K_WORDS> shared_frame_words{};
    u32 client_cq_tail = 0;
    u32 server_cq_tail = 0;
    u32 server_reserved_async = 0;
    u64 reply_used_mask = 0;
    std::array<u32, LOCAL_REPLIES> reply_gens{};
    std::array<ReplyRoute, LOCAL_REPLIES> reply_entries{};
    bool endpoint_has_worker = false;

    ecs_cap::QuotaLedger<128> quotas{};
    ecs_cap::CapTable<256> client_caps{};
    ecs_cap::CapTable<256> server_caps{};
    FrameEntry frame{};
    HostHwToken hw_tok{};

    ours::Uandle client_ring_tok = ours::Uandle::Invalid;
    ours::Uandle server_ring_tok = ours::Uandle::Invalid;
    ours::Uandle server_endpoint_tok = ours::Uandle::Invalid;
    ours::Uandle client_frame_handle = ours::Uandle::Invalid;
    ours::Uandle server_hw_handle = ours::Uandle::Invalid;
    std::array<ours::Uandle, FAN_IN_CLIENTS> server_session_handles{};
    std::array<ours::Uandle, FAN_IN_CLIENTS> client_send_handles{};
    std::array<u64, FAN_IN_CLIENTS> totals{};

    svc_coro::CoroServiceHost<32, 512> coro_host{};
    u64 transitions = 0;
    ecs_cap::QuotaId server_root_quota{};
    ecs_cap::QuotaId client_root_quota{};

    auto setup(usize const active_clients, bool const with_frame, bool const with_irq) -> bool {
        client_page.reset();
        server_page.reset();
        client_cq_tail = 0;
        server_cq_tail = 0;
        server_reserved_async = 0;
        reply_used_mask = 0;
        reply_gens.fill(0);
        endpoint_has_worker = true;
        std::destroy_at(&quotas);
        std::construct_at(&quotas);
        std::destroy_at(&client_caps);
        std::construct_at(&client_caps);
        std::destroy_at(&server_caps);
        std::construct_at(&server_caps);
        frame = FrameEntry{};
        hw_tok = HostHwToken{};
        totals.fill(0);
        transitions = 0;

        server_root_quota = *quotas.create_root(128);
        client_root_quota = *quotas.create_root(128);

        auto const c_slot = *client_caps.insert(ecs_cap::Capability::make(
            ecs_cap::PrimitiveKind::EventRing,
            ecs_cap::Rights::Receive | ecs_cap::Rights::Send | ecs_cap::Rights::Manage, 0, 1,
            client_root_quota, 0));
        auto const s_slot = *server_caps.insert(ecs_cap::Capability::make(
            ecs_cap::PrimitiveKind::EventRing,
            ecs_cap::Rights::Receive | ecs_cap::Rights::Send | ecs_cap::Rights::Mint |
                ecs_cap::Rights::Grant | ecs_cap::Rights::Manage,
            1, 1, server_root_quota, 0));
        auto const ep_slot = *server_caps.insert(ecs_cap::Capability::make(
            ecs_cap::PrimitiveKind::Endpoint,
            ecs_cap::Rights::Receive | ecs_cap::Rights::Send | ecs_cap::Rights::Mint |
                ecs_cap::Rights::Grant | ecs_cap::Rights::Manage,
            0, 1, server_root_quota, 0));
        client_ring_tok = event_ring::RingRouter<>::slot_to_uandle(c_slot);
        server_ring_tok = event_ring::RingRouter<>::slot_to_uandle(s_slot);
        server_endpoint_tok = event_ring::RingRouter<>::slot_to_uandle(ep_slot);

        auto const ep_base = *server_caps.resolve(ep_slot, ecs_cap::Rights::Mint);
        for (usize i = 0; i < active_clients; ++i) {
            auto const badge = static_cast<u64>(i + 1u);
            auto const session_q = *quotas.derive(server_root_quota, 32);
            auto session_cap =
                *ep_base.attenuate(ecs_cap::Rights::Send | ecs_cap::Rights::Grant, badge);
            session_cap.quota = session_q;
            server_session_handles[i] =
                event_ring::RingRouter<>::slot_to_uandle(*server_caps.insert(session_cap));

            auto client_send = *session_cap.attenuate(ecs_cap::Rights::Send, 0);
            client_send_handles[i] =
                event_ring::RingRouter<>::slot_to_uandle(*client_caps.insert(client_send));
        }

        if (with_frame) {
            frame = FrameEntry{
                .base = reinterpret_cast<u8 *>(shared_frame_words.data()),
                .size_bytes = PAYLOAD_4K_BYTES,
            };
            client_frame_handle = event_ring::RingRouter<>::slot_to_uandle(
                *client_caps.insert(ecs_cap::Capability::make(
                    ecs_cap::PrimitiveKind::FrameObject,
                    ecs_cap::Rights::Read | ecs_cap::Rights::Write | ecs_cap::Rights::Grant, 0, 1,
                    client_root_quota, 0)));
        }

        if (with_irq) {
            server_hw_handle = event_ring::RingRouter<>::slot_to_uandle(
                *server_caps.insert(ecs_cap::Capability::make(
                    ecs_cap::PrimitiveKind::HwToken,
                    ecs_cap::Rights::Receive | ecs_cap::Rights::Send | ecs_cap::Rights::Manage, 0,
                    1, server_root_quota, 0)));
            hw_tok.bound = true;
            hw_tok.vector_badge = BENCH_IRQ_KEY;
            server_reserved_async = 1u;
        }
        return true;
    }

    static auto push_cqe(SharedPage &page, u32 &kernel_tail,
                         event_ring::CompletionEntry const &cqe) noexcept -> void {
        auto const cap = page.cq_ctrl.capacity;
        page.cq_entries[kernel_tail & (cap - 1u)] = cqe;
        ++kernel_tail;
        page.cq_ctrl.tail.store(kernel_tail, std::memory_order_release);
    }

    // V2 ring_enter(client_ring): DynamicRingView in-place SQ window + Endpoint lookup + reserved
    // async credit conservation + per-ring 64-slot ReplySlot bitmask!
    auto enter_client_ring() -> void {
        ++transitions;
        event_ring::DynamicRingView client_view{&client_page, ours::EVENT_RING_CAPACITY};
        event_ring::DynamicRingView server_view{&server_page, ours::EVENT_RING_CAPACITY};
        auto sq = client_view.sq_view();
        auto const avail_sq = sq.available();
        if (!avail_sq.has_value() || *avail_sq == 0u || !endpoint_has_worker) {
            return;
        }
        auto const server_head = server_view.cq_ctrl().head.load(std::memory_order_acquire);
        auto const used_cq = server_cq_tail - server_head;
        auto const total_free = used_cq < ours::EVENT_RING_CAPACITY
                                    ? (static_cast<u32>(ours::EVENT_RING_CAPACITY) - used_cq)
                                    : 0u;
        auto const free_user =
            total_free > server_reserved_async ? (total_free - server_reserved_async) : 0u;
        auto const limit = *avail_sq < free_user ? *avail_sq : free_user;

        ours::Uandle cached_reply_ring = ours::Uandle::Invalid;
        u32 committed = 0;
        for (u32 i = 0; i < limit; ++i) {
            auto const sqe = sq.peek_at(i);
            auto const cap = client_caps.resolve(
                event_ring::RingRouter<>::uandle_to_slot(sqe.target), ecs_cap::Rights::Send);
            if (!cap.has_value() || !quotas.is_active(cap->quota) ||
                (cap->kind != ecs_cap::PrimitiveKind::Endpoint &&
                 cap->kind != ecs_cap::PrimitiveKind::EventRing)) {
                ++committed;
                continue;
            }
            if (cached_reply_ring == ours::Uandle::Invalid || sqe.aux != cached_reply_ring) {
                auto const rc = client_caps.resolve(
                    event_ring::RingRouter<>::uandle_to_slot(sqe.aux), ecs_cap::Rights::Receive);
                if (!rc.has_value()) {
                    ++committed;
                    continue;
                }
                cached_reply_ring = sqe.aux;
            }
            u64 const free_replies = ~reply_used_mask;
            if (free_replies == 0u) {
                break;
            }
            auto const r_slot = static_cast<u32>(std::countr_zero(free_replies));
            reply_used_mask |= (u64{1} << r_slot);
            auto const odd_gen = (reply_gens[r_slot] + 1u) & 0x7'FFFFu;
            reply_gens[r_slot] = odd_gen;
            reply_entries[r_slot] = ReplyRoute{.correlation_id = sqe.correlation_id};
            auto const reply_handle = event_ring::RingRouter<>::reply_to_uandle(
                event_ring::ReplyRouteId{.index = (1u << 6u) | r_slot, .generation = odd_gen});

            event_ring::CompletionEntry cqe{
                .kind = event_ring::CompletionKind::RpcRequest,
                .mode = sqe.mode,
                .inline_size = sqe.inline_size,
                .status = 0,
                .correlation_id = sqe.correlation_id,
                .sender_badge = cap->badge,
                .reply = reply_handle,
                .reserved_hdr = 0,
                .ordinal = sqe.ordinal,
                .payload = sqe.payload,
            };

            if (sqe.mode == event_ring::PayloadMode::FrameSlice) {
                auto const slice = sqe.read_frame_slice();
                if (!slice.has_value()) {
                    reply_used_mask &= ~(u64{1} << r_slot);
                    reply_gens[r_slot] = (reply_gens[r_slot] + 1u) & 0x7'FFFFu;
                    ++committed;
                    continue;
                }
                auto const src_f =
                    client_caps.resolve(event_ring::RingRouter<>::uandle_to_slot(slice->frame),
                                        ecs_cap::Rights::Read | ecs_cap::Rights::Grant);
                if (!src_f.has_value() || slice->offset + slice->length > frame.size_bytes) {
                    reply_used_mask &= ~(u64{1} << r_slot);
                    reply_gens[r_slot] = (reply_gens[r_slot] + 1u) & 0x7'FFFFu;
                    ++committed;
                    continue;
                }
                auto const ro_f = *src_f->attenuate(ecs_cap::Rights::Read, 0);
                auto const installed = *server_caps.insert_reclaiming(ro_f, quotas);
                event_ring::FrameSliceDesc delivered = *slice;
                delivered.frame = event_ring::RingRouter<>::slot_to_uandle(installed);
                std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
            }

            server_view
                .cq_entries()[(server_cq_tail + committed) & (ours::EVENT_RING_CAPACITY - 1u)] =
                cqe;
            ++committed;
        }
        if (committed > 0u) {
            server_cq_tail += committed;
            server_view.cq_ctrl().tail.store(server_cq_tail, std::memory_order_release);
            sq.advance_head(committed);
        }
    }

    auto revoke_borrowed_frame(ours::Uandle const frame_handle) -> void {
        ++transitions; // handle_close releasing temporary read-only FrameObject slot
        auto _ = server_caps.remove(event_ring::RingRouter<>::uandle_to_slot(frame_handle));
    }

    // V2 ring_enter(server_ring): coalesced ReplySlot bitmask retirement + reserved async IRQ.
    auto enter_server_ring() -> void {
        ++transitions;
        event_ring::DynamicRingView server_view{&server_page, ours::EVENT_RING_CAPACITY};
        event_ring::DynamicRingView client_view{&client_page, ours::EVENT_RING_CAPACITY};
        auto sq = server_view.sq_view();
        auto const avail = sq.available();
        if (!avail.has_value() || *avail == 0u) {
            return;
        }
        u32 client_pushed = 0;
        for (u32 i = 0; i < *avail; ++i) {
            auto const sqe = sq.peek_at(i);
            if (sqe.op == event_ring::SubmissionOp::OneWay) {
                auto const target = server_caps.resolve(
                    event_ring::RingRouter<>::uandle_to_slot(sqe.target), ecs_cap::Rights::None);
                if (!target.has_value() || target->kind != ecs_cap::PrimitiveKind::HwToken) {
                    continue;
                }
                auto const op = static_cast<event_ring::HwTokenOp>(sqe.ordinal);
                if (op == event_ring::HwTokenOp::Trigger) {
                    auto const ts = sqe.read_inline<u64>().value_or(0u);
                    if (hw_tok.bound && !hw_tok.in_flight) {
                        hw_tok.in_flight = true;
                        event_ring::CompletionEntry irq_cqe{
                            .kind = event_ring::CompletionKind::IrqFired,
                            .mode = event_ring::PayloadMode::Inline,
                            .inline_size = sizeof(u64),
                            .sender_badge = hw_tok.vector_badge,
                        };
                        std::memcpy(irq_cqe.payload.data(), &ts, sizeof(ts));
                        push_cqe(server_page, server_cq_tail, irq_cqe);
                    } else {
                        hw_tok.pending = true;
                        hw_tok.pending_ts = ts;
                    }
                } else if (op == event_ring::HwTokenOp::Ack) {
                    if (hw_tok.pending) {
                        hw_tok.pending = false;
                        event_ring::CompletionEntry irq_cqe{
                            .kind = event_ring::CompletionKind::IrqFired,
                            .mode = event_ring::PayloadMode::Inline,
                            .inline_size = sizeof(u64),
                            .sender_badge = hw_tok.vector_badge,
                        };
                        std::memcpy(irq_cqe.payload.data(), &hw_tok.pending_ts,
                                    sizeof(hw_tok.pending_ts));
                        push_cqe(server_page, server_cq_tail, irq_cqe);
                    } else {
                        hw_tok.in_flight = false;
                    }
                }
                continue;
            }

            if (sqe.op == event_ring::SubmissionOp::Reply) {
                auto const rep = event_ring::RingRouter<>::uandle_to_reply(sqe.target);
                auto const ring_idx = rep.index >> 6u;
                auto const slot_idx = rep.index & 0x3Fu;
                auto const bit = u64{1} << slot_idx;
                if (!rep.alive() || ring_idx != 1u || slot_idx >= LOCAL_REPLIES ||
                    (reply_used_mask & bit) == 0u || reply_gens[slot_idx] != rep.generation) {
                    continue;
                }
                auto const corr = reply_entries[slot_idx].correlation_id;
                reply_used_mask &= ~bit;
                reply_gens[slot_idx] = (reply_gens[slot_idx] + 1u) & 0x7'FFFFu;
                client_view.cq_entries()[(client_cq_tail + client_pushed) &
                                         (ours::EVENT_RING_CAPACITY - 1u)] =
                    event_ring::CompletionEntry{
                        .kind = event_ring::CompletionKind::RpcResponse,
                        .mode = sqe.mode,
                        .inline_size = sqe.inline_size,
                        .status = 0,
                        .correlation_id = corr,
                        .sender_badge = 0,
                        .reply = ours::Uandle::Invalid,
                        .reserved_hdr = 0,
                        .ordinal = sqe.ordinal,
                        .payload = sqe.payload,
                };
                ++client_pushed;
            }
        }
        if (client_pushed > 0u) {
            client_cq_tail += client_pushed;
            client_view.cq_ctrl().tail.store(client_cq_tail, std::memory_order_release);
        }
        sq.advance_head(*avail);
    }

    auto pump_server_coroutines() -> void {
        event_ring::DynamicMappedRing server_ep{&server_page, ours::EVENT_RING_CAPACITY,
                                                server_ring_tok};
        auto handlers = svc_coro::Overloaded{
            [this](svc_coro::MethodTag<BenchAccumulate>, svc_coro::HandlerContext & /*ctx*/,
                   u64 const badge, BenchReq const req) -> svc_coro::SlabTask<BenchResp> {
                auto const idx = static_cast<usize>(badge - 1u);
                totals[idx] += req.value;
                co_return BenchResp{.result = totals[idx], .echoed_badge = badge};
            },
            [this](svc_coro::MethodTag<BenchBulkDigest>, svc_coro::HandlerContext & /*ctx*/,
                   u64 const badge,
                   event_ring::FrameSliceDesc const slice) -> svc_coro::SlabTask<BenchResp> {
                auto const cap = server_caps.resolve(
                    event_ring::RingRouter<>::uandle_to_slot(slice.frame), ecs_cap::Rights::Read);
                u64 digest = 0;
                if (cap.has_value() && slice.offset + slice.length <= frame.size_bytes) {
                    auto const *const words =
                        reinterpret_cast<u64 const *>(frame.base + slice.offset);
                    digest = fold_words_4k(words);
                }
                revoke_borrowed_frame(slice.frame);
                auto const idx = static_cast<usize>(badge - 1u);
                totals[idx] ^= digest;
                co_return BenchResp{.result = digest, .echoed_badge = badge};
            },
            [this](svc_coro::MethodTag<BenchAsyncIo>, svc_coro::HandlerContext &ctx,
                   u64 const badge, BenchReq const req) -> svc_coro::SlabTask<BenchResp> {
                auto _ = ctx.submit_one_way(event_ring::SubmissionEntry::make_hw_trigger(
                    server_hw_handle, req.value + 1000u));
                auto const irq_ts = co_await ctx.wait_and_ack_irq(server_hw_handle, BENCH_IRQ_KEY);
                auto const idx = static_cast<usize>(badge - 1u);
                totals[idx] += (irq_ts ^ req.value);
                co_return BenchResp{.result = totals[idx], .echoed_badge = badge};
            },
        };
        coro_host.pump_protocol<BenchProtocol>(server_ep, handlers, [](u64) {});
    }

    [[nodiscard]]
    static constexpr auto server_bytes(usize const active_clients) noexcept -> usize {
        // 1 pinned 4 KiB SharedRingPage + CoroServiceHost fixed slab + 32-byte badged capabilities.
        return sizeof(SharedPage) + sizeof(svc_coro::CoroServiceHost<32, 512>) +
               active_clients * sizeof(ecs_cap::Capability);
    }
};

// ===========================================================================
// Scenario runners (6 scenarios, identical mathematical state checks)
// ===========================================================================

struct RunResult {
    double ns_per_op = 0.0;
    double transitions_per_op = 0.0;
    double server_bytes = 0.0;
    u64 checksum = 0;
};

// Scenarios 1-3: 1-msg-rtt, 16-batch-rtt, 32-client-fan-in
[[gnu::noinline]]
auto run_legacy_inline_rpc(LegacyRealFixture &fx, usize const batch, usize const clients,
                           std::vector<u8> const &order) -> RunResult {
    fx.setup(clients, /*with_irq=*/false);
    std::array<u8, WIRE_ACCUM_REQ_BYTES> req_buf{};
    std::array<u8, WIRE_TWO_WORD_REPLY_BYTES> resp_buf{};
    std::array<ours::Uandle, 4> resp_handles{};

    u64 checksum = 0;
    auto const batches = INLINE_RPCS_PER_ROUND / batch;
    u32 txid = 1;

    auto const from = Clock::now();
    for (usize b = 0; b < batches; ++b) {
        auto const base = b * batch;
        for (usize j = 0; j < batch; ++j) {
            auto const c_idx = clients == 1
                                   ? usize{0}
                                   : static_cast<usize>(order[(base + j) & (ORDER_LENGTH - 1)]);
            auto const cur_txid = (txid++ & wire::MAX_TXID) | 1u;
            auto req =
                wire::start_request(req_buf, WIRE_ACCUM_REQ_BYTES, WIRE_ACCUMULATE, cur_txid);
            wire::store<u64>(*req, wire::HEADER_SIZE, static_cast<u64>((j & 7u) + 1u));
            auto _ = ours::channel_write(fx.client_channels[c_idx], ours::ChannelWriteOptions::None,
                                         req->data(), static_cast<u32>(req->size()), nullptr, 0);
        }
        auto _ = fx.loop->run(0);
        for (usize c = 0; c < clients; ++c) {
            u32 actual_bytes = 0;
            u32 actual_handles = 0;
            while (ours::channel_read(fx.client_channels[c], ours::ChannelReadOptions::None,
                                      resp_buf.data(), resp_handles.data(),
                                      static_cast<u32>(resp_buf.size()),
                                      static_cast<u32>(resp_handles.size()), &actual_bytes,
                                      &actual_handles) == ours::Status::Ok) {
                auto const hdr = wire::decode_header(std::span{resp_buf}.first(actual_bytes),
                                                     wire::Direction::ToClient);
                if (hdr.is_ok()) {
                    auto const total = wire::load<u64>(resp_buf, wire::STATUS_FORM_SIZE);
                    auto const sid =
                        wire::load<u64>(resp_buf, wire::STATUS_FORM_SIZE + sizeof(u64));
                    checksum ^= (total + sid);
                }
            }
        }
    }
    auto const to = Clock::now();
    keep(checksum);

    return RunResult{
        .ns_per_op = elapsed_ns(from, to) / static_cast<double>(INLINE_RPCS_PER_ROUND),
        .transitions_per_op = static_cast<double>(host_kernel().transitions()) /
                              static_cast<double>(INLINE_RPCS_PER_ROUND),
        .server_bytes = static_cast<double>(LegacyRealFixture::server_bytes(clients)),
        .checksum = checksum,
    };
}

[[gnu::noinline]]
auto run_ring_inline_rpc(EventRingRealFixture &fx, usize const batch, usize const clients,
                         std::vector<u8> const &order) -> RunResult {
    fx.setup(clients, /*with_frame=*/false, /*with_irq=*/false);
    event_ring::MappedRingEndpoint<ours::EVENT_RING_CAPACITY> client_ep{fx.client_page,
                                                                        fx.client_ring_tok};
    u64 checksum = 0;
    auto const batches = INLINE_RPCS_PER_ROUND / batch;
    u32 corr = 1;

    auto const from = Clock::now();
    for (usize b = 0; b < batches; ++b) {
        auto const base = b * batch;
        for (usize j = 0; j < batch; ++j) {
            auto const c_idx = clients == 1
                                   ? usize{0}
                                   : static_cast<usize>(order[(base + j) & (ORDER_LENGTH - 1)]);
            auto _ = client_ep.push_sq(event_ring::SubmissionEntry::make_send(
                fx.client_send_handles[c_idx], client_ep.handle(), BenchAccumulate::ORDINAL, corr++,
                BenchReq{.value = static_cast<u64>((j & 7u) + 1u)}));
        }
        fx.enter_client_ring();
        fx.pump_server_coroutines();
        fx.enter_server_ring();
        auto _ = client_ep.drain_cq(batch, [&](event_ring::CompletionEntry const &cqe) {
            if (auto const resp = cqe.read_inline<BenchResp>(); resp.has_value()) {
                checksum ^= (resp->result + resp->echoed_badge);
            }
        });
    }
    auto const to = Clock::now();
    keep(checksum);

    return RunResult{
        .ns_per_op = elapsed_ns(from, to) / static_cast<double>(INLINE_RPCS_PER_ROUND),
        .transitions_per_op =
            static_cast<double>(fx.transitions) / static_cast<double>(INLINE_RPCS_PER_ROUND),
        .server_bytes = static_cast<double>(EventRingRealFixture::server_bytes(clients)),
        .checksum = checksum,
    };
}

// Scenario 4: 4k-payload-rpc (Channel 4096B copy vs EventRing zero-copy FrameSlice)
[[gnu::noinline]]
auto run_legacy_4k_rpc(LegacyRealFixture &fx) -> RunResult {
    fx.setup(/*active_clients=*/1, /*with_irq=*/false);
    std::array<u8, WIRE_BULK_REQ_BYTES> req_buf{};
    std::array<u64, PAYLOAD_4K_WORDS> payload_words{};
    for (usize w = 0; w < PAYLOAD_4K_WORDS; ++w) {
        payload_words[w] = 0xA5A5'0000'0000'0000ull ^ (w * 1315423911ull);
    }
    std::array<u8, WIRE_TWO_WORD_REPLY_BYTES> resp_buf{};
    std::array<ours::Uandle, 4> resp_handles{};
    u64 checksum = 0;

    auto const from = Clock::now();
    for (usize i = 0; i < BULK_RPCS_PER_ROUND; ++i) {
        payload_words[i % PAYLOAD_4K_WORDS] ^= static_cast<u64>(i + 1u);
        auto const txid = static_cast<u32>((i % wire::MAX_TXID) + 1u);
        auto req = wire::start_request(req_buf, WIRE_BULK_REQ_BYTES, WIRE_BULK_DIGEST, txid);
        std::memcpy(req->data() + wire::HEADER_SIZE, payload_words.data(), PAYLOAD_4K_BYTES);
        auto _ = ours::channel_write(fx.client_channels[0], ours::ChannelWriteOptions::None,
                                     req->data(), static_cast<u32>(req->size()), nullptr, 0);
        auto _ = fx.loop->run(0);

        u32 actual_bytes = 0;
        u32 actual_handles = 0;
        if (ours::channel_read(fx.client_channels[0], ours::ChannelReadOptions::None,
                               resp_buf.data(), resp_handles.data(),
                               static_cast<u32>(resp_buf.size()),
                               static_cast<u32>(resp_handles.size()), &actual_bytes,
                               &actual_handles) == ours::Status::Ok) {
            auto const digest = wire::load<u64>(resp_buf, wire::STATUS_FORM_SIZE);
            auto const sid = wire::load<u64>(resp_buf, wire::STATUS_FORM_SIZE + sizeof(u64));
            checksum ^= (digest + sid);
        }
    }
    auto const to = Clock::now();
    keep(checksum);

    return RunResult{
        .ns_per_op = elapsed_ns(from, to) / static_cast<double>(BULK_RPCS_PER_ROUND),
        .transitions_per_op = static_cast<double>(host_kernel().transitions()) /
                              static_cast<double>(BULK_RPCS_PER_ROUND),
        .server_bytes = static_cast<double>(LegacyRealFixture::server_bytes(1)),
        .checksum = checksum,
    };
}

[[gnu::noinline]]
auto run_ring_4k_rpc(EventRingRealFixture &fx) -> RunResult {
    fx.setup(/*active_clients=*/1, /*with_frame=*/true, /*with_irq=*/false);
    for (usize w = 0; w < PAYLOAD_4K_WORDS; ++w) {
        fx.shared_frame_words[w] = 0xA5A5'0000'0000'0000ull ^ (w * 1315423911ull);
    }
    event_ring::MappedRingEndpoint<ours::EVENT_RING_CAPACITY> client_ep{fx.client_page,
                                                                        fx.client_ring_tok};
    u64 checksum = 0;

    auto const from = Clock::now();
    for (usize i = 0; i < BULK_RPCS_PER_ROUND; ++i) {
        fx.shared_frame_words[i % PAYLOAD_4K_WORDS] ^= static_cast<u64>(i + 1u);
        auto _ = client_ep.push_sq(event_ring::SubmissionEntry::make_frame_slice_send(
            fx.client_send_handles[0], client_ep.handle(), fx.client_frame_handle, /*offset=*/0,
            PAYLOAD_4K_BYTES, BenchBulkDigest::ORDINAL, static_cast<u32>(i + 1u)));
        fx.enter_client_ring();
        fx.pump_server_coroutines();
        fx.enter_server_ring();
        auto _ = client_ep.drain_cq(4, [&](event_ring::CompletionEntry const &cqe) {
            if (auto const resp = cqe.read_inline<BenchResp>(); resp.has_value()) {
                checksum ^= (resp->result + resp->echoed_badge);
            }
        });
    }
    auto const to = Clock::now();
    keep(checksum);

    return RunResult{
        .ns_per_op = elapsed_ns(from, to) / static_cast<double>(BULK_RPCS_PER_ROUND),
        .transitions_per_op =
            static_cast<double>(fx.transitions) / static_cast<double>(BULK_RPCS_PER_ROUND),
        .server_bytes = static_cast<double>(EventRingRealFixture::server_bytes(1)),
        .checksum = checksum,
    };
}

// Scenario 5: irq-wakeup-ack-rpc (Interrupt+Port+Ack+Reply vs HwToken+Coro co_await)
[[gnu::noinline]]
auto run_legacy_irq_rpc(LegacyRealFixture &fx) -> RunResult {
    fx.setup(/*active_clients=*/1, /*with_irq=*/true);
    std::array<u8, WIRE_ASYNC_REQ_BYTES> req_buf{};
    std::array<u8, WIRE_TWO_WORD_REPLY_BYTES> resp_buf{};
    std::array<ours::Uandle, 4> resp_handles{};
    u64 checksum = 0;

    auto const from = Clock::now();
    for (usize i = 0; i < IRQ_RPCS_PER_ROUND; ++i) {
        auto const txid = static_cast<u32>((i % wire::MAX_TXID) + 1u);
        auto req = wire::start_request(req_buf, WIRE_ASYNC_REQ_BYTES, WIRE_ASYNC_IO, txid);
        wire::store<u64>(*req, wire::HEADER_SIZE, static_cast<u64>(i + 1u));
        auto _ = ours::channel_write(fx.client_channels[0], ours::ChannelWriteOptions::None,
                                     req->data(), static_cast<u32>(req->size()), nullptr, 0);
        // 1. Loop dequeues channel packet, parks request, kicks device IRQ, and re-arms channel.
        auto _ = fx.loop->run(0);
        // 2. Driver services bound interrupt port, acknowledges interrupt, and sends wire reply.
        fx.server->service_irq_port();

        u32 actual_bytes = 0;
        u32 actual_handles = 0;
        if (ours::channel_read(fx.client_channels[0], ours::ChannelReadOptions::None,
                               resp_buf.data(), resp_handles.data(),
                               static_cast<u32>(resp_buf.size()),
                               static_cast<u32>(resp_handles.size()), &actual_bytes,
                               &actual_handles) == ours::Status::Ok) {
            auto const res = wire::load<u64>(resp_buf, wire::STATUS_FORM_SIZE);
            auto const sid = wire::load<u64>(resp_buf, wire::STATUS_FORM_SIZE + sizeof(u64));
            checksum ^= (res + sid);
        }
    }
    auto const to = Clock::now();
    keep(checksum);

    return RunResult{
        .ns_per_op = elapsed_ns(from, to) / static_cast<double>(IRQ_RPCS_PER_ROUND),
        .transitions_per_op = static_cast<double>(host_kernel().transitions()) /
                              static_cast<double>(IRQ_RPCS_PER_ROUND),
        .server_bytes = static_cast<double>(LegacyRealFixture::server_bytes(1)),
        .checksum = checksum,
    };
}

[[gnu::noinline]]
auto run_ring_irq_rpc(EventRingRealFixture &fx) -> RunResult {
    fx.setup(/*active_clients=*/1, /*with_frame=*/false, /*with_irq=*/true);
    event_ring::MappedRingEndpoint<ours::EVENT_RING_CAPACITY> client_ep{fx.client_page,
                                                                        fx.client_ring_tok};
    u64 checksum = 0;

    auto const from = Clock::now();
    for (usize i = 0; i < IRQ_RPCS_PER_ROUND; ++i) {
        auto _ = client_ep.push_sq(event_ring::SubmissionEntry::make_send(
            fx.client_send_handles[0], client_ep.handle(), BenchAsyncIo::ORDINAL,
            static_cast<u32>(i + 1u), BenchReq{.value = static_cast<u64>(i + 1u)}));
        fx.enter_client_ring();
        // First pump spawns SlabTask, queues HwTokenOp::Trigger SQE, and suspends on IrqTicket.
        fx.pump_server_coroutines();
        // First server ring_enter delivers HwTokenOp::Trigger -> posts IrqFired CQE onto server CQ.
        fx.enter_server_ring();
        // Second pump wakes coroutine on IrqFired, batching HwTokenOp::Ack + Reply SQEs together!
        fx.pump_server_coroutines();
        // Second server ring_enter flushes batched HwTokenOp::Ack + Reply in one single transition!
        fx.enter_server_ring();

        auto _ = client_ep.drain_cq(4, [&](event_ring::CompletionEntry const &cqe) {
            if (auto const resp = cqe.read_inline<BenchResp>(); resp.has_value()) {
                checksum ^= (resp->result + resp->echoed_badge);
            }
        });
    }
    auto const to = Clock::now();
    keep(checksum);

    return RunResult{
        .ns_per_op = elapsed_ns(from, to) / static_cast<double>(IRQ_RPCS_PER_ROUND),
        .transitions_per_op =
            static_cast<double>(fx.transitions) / static_cast<double>(IRQ_RPCS_PER_ROUND),
        .server_bytes = static_cast<double>(EventRingRealFixture::server_bytes(1)),
        .checksum = checksum,
    };
}

// Scenario 6: 32-session-lifecycle (connect + arm + teardown of 32 sessions, per session)
[[gnu::noinline]]
auto run_legacy_lifecycle(LegacyRealFixture &fx) -> RunResult {
    fx.loop.reset();
    fx.server.reset();
    host_kernel().reset();
    fx.totals.fill(0);
    for (auto &c: fx.storage.clients) {
        c.channel = ours::Uandle::Invalid;
        c.dead = false;
    }
    if (ours::port_create(ours::PortCreateOptions::None, &fx.loop_port) != ours::Status::Ok) {
        return {};
    }
    fx.loop = std::make_unique<loop::Loop>(fx.loop_port, fx.slots);
    fx.server = std::make_unique<LegacyBenchServer>(fx.storage, *fx.loop, fx.totals);
    host_kernel().reset_transitions();

    u64 closed_sessions = 0;
    auto const total_sessions = LIFECYCLE_CYCLES_PER_ROUND * FAN_IN_CLIENTS;

    auto const from = Clock::now();
    for (usize cycle = 0; cycle < LIFECYCLE_CYCLES_PER_ROUND; ++cycle) {
        for (usize i = 0; i < FAN_IN_CLIENTS; ++i) {
            ours::Uandle c_end = ours::Uandle::Invalid;
            ours::Uandle s_end = ours::Uandle::Invalid;
            auto _ = ours::channel_create(ours::ChannelCreateOptions::None, &c_end, &s_end);
            fx.client_channels[i] = c_end;
            fx.server->register_session(s_end, static_cast<u64>(i + 1u));
        }
        // All 32 clients disconnect; Loop processes PeerClosed and retires all 32 slots & handles.
        for (usize i = 0; i < FAN_IN_CLIENTS; ++i) {
            auto _ = ours::handle_close(fx.client_channels[i]);
            fx.client_channels[i] = ours::Uandle::Invalid;
            ++closed_sessions;
        }
        auto _ = fx.loop->run(0);
    }
    auto const to = Clock::now();
    keep(closed_sessions);
    fx.totals[0] = closed_sessions;

    auto const elapsed = elapsed_ns(from, to);
    auto const trans = host_kernel().transitions();
    fx.server.reset();
    fx.loop.reset();

    return RunResult{
        .ns_per_op = elapsed / static_cast<double>(total_sessions),
        .transitions_per_op = static_cast<double>(trans) / static_cast<double>(total_sessions),
        .server_bytes = static_cast<double>(LegacyRealFixture::server_bytes(FAN_IN_CLIENTS)),
        .checksum = closed_sessions,
    };
}

[[gnu::noinline]]
auto run_ring_lifecycle(EventRingRealFixture &fx) -> RunResult {
    fx.setup(/*active_clients=*/0, /*with_frame=*/false, /*with_irq=*/false);
    event_ring::MappedRingEndpoint<ours::EVENT_RING_CAPACITY> server_ep{fx.server_page,
                                                                        fx.server_ring_tok};
    auto const s_base = *fx.server_caps.resolve(
        event_ring::RingRouter<>::uandle_to_slot(fx.server_ring_tok), ecs_cap::Rights::Mint);

    u64 revoked_sessions = 0;
    auto const total_sessions = LIFECYCLE_CYCLES_PER_ROUND * FAN_IN_CLIENTS;

    auto const from = Clock::now();
    for (usize cycle = 0; cycle < LIFECYCLE_CYCLES_PER_ROUND; ++cycle) {
        for (usize i = 0; i < FAN_IN_CLIENTS; ++i) {
            ++fx.transitions; // handle_mint + grant
            auto const badge = static_cast<u64>(i + 1u);
            auto const session_q = *fx.quotas.derive(fx.server_root_quota, 32);
            auto session_cap =
                *s_base.attenuate(ecs_cap::Rights::Send | ecs_cap::Rights::Grant, badge);
            session_cap.quota = session_q;
            fx.server_session_handles[i] = event_ring::RingRouter<>::slot_to_uandle(
                *fx.server_caps.insert_reclaiming(session_cap, fx.quotas));
            auto const client_send = *session_cap.attenuate(ecs_cap::Rights::Send, 0);
            fx.client_send_handles[i] = event_ring::RingRouter<>::slot_to_uandle(
                *fx.client_caps.insert_reclaiming(client_send, fx.quotas));
        }
        for (usize i = 0; i < FAN_IN_CLIENTS; ++i) {
            ++fx.transitions; // handle_revoke
            auto const slot =
                event_ring::RingRouter<>::uandle_to_slot(fx.server_session_handles[i]);
            auto const target = *fx.server_caps.resolve(slot, ecs_cap::Rights::None);
            auto const session_q = target.quota;
            auto _ = fx.quotas.revoke(session_q);
            auto _ = fx.server_caps.remove(slot);
            if (!fx.quotas.has_children(session_q) && fx.quotas.used(session_q) == 0u) {
                auto _ = fx.quotas.try_reclaim_leaf(session_q);
            } else {
                auto _ = fx.server_caps.sweep_revoked(fx.quotas);
                auto _ = fx.client_caps.sweep_revoked(fx.quotas);
                auto _ = fx.quotas.reclaim_inactive();
            }
            event_ring::CompletionEntry const notice{
                .kind = event_ring::CompletionKind::BadgeRevoked,
                .mode = event_ring::PayloadMode::Inline,
                .sender_badge = target.badge,
            };
            EventRingRealFixture::push_cqe(fx.server_page, fx.server_cq_tail, notice);
            if (((i + 1u) % ours::EVENT_RING_CAPACITY) == 0u) {
                auto _ = server_ep.drain_cq(
                    ours::EVENT_RING_CAPACITY, [&](event_ring::CompletionEntry const &cqe) {
                        if (cqe.kind == event_ring::CompletionKind::BadgeRevoked) {
                            ++revoked_sessions;
                        }
                    });
            }
        }
    }
    auto const to = Clock::now();
    keep(revoked_sessions);
    fx.totals[0] = revoked_sessions;

    return RunResult{
        .ns_per_op = elapsed_ns(from, to) / static_cast<double>(total_sessions),
        .transitions_per_op =
            static_cast<double>(fx.transitions) / static_cast<double>(total_sessions),
        .server_bytes = static_cast<double>(EventRingRealFixture::server_bytes(FAN_IN_CLIENTS)),
        .checksum = revoked_sessions,
    };
}

// ===========================================================================
// Suite orchestration & CSV output (scripts/perf_stats.py compatible)
// ===========================================================================

enum class ScenarioKind : u8 {
    Inline1,
    Inline16,
    FanIn32,
    Bulk4K,
    IrqAsync,
    SessionLifecycle32,
};

struct ScenarioSpec {
    char const *name;
    ScenarioKind kind;
    usize check_clients;
};

constexpr std::array<ScenarioSpec, 6> SCENARIOS{{
    {"1-msg-rtt", ScenarioKind::Inline1, 1},
    {"16-batch-rtt", ScenarioKind::Inline16, 1},
    {"32-client-fan-in", ScenarioKind::FanIn32, FAN_IN_CLIENTS},
    {"4k-payload-rpc", ScenarioKind::Bulk4K, 1},
    {"irq-wakeup-ack-rpc", ScenarioKind::IrqAsync, 1},
    {"32-session-lifecycle", ScenarioKind::SessionLifecycle32, 1},
}};

struct SampleRow {
    char const *case_name;
    char const *metric;
    char const *unit;
    double value;
};

class Recorder {
  public:
    auto record(char const *const case_name, RunResult const &r) -> void {
        m_rows.push_back({case_name, "ns/op", "ns", r.ns_per_op});
        m_rows.push_back({case_name, "transitions/op", "calls", r.transitions_per_op});
        m_rows.push_back({case_name, "server-footprint", "bytes", r.server_bytes});
    }

    auto write_csv(std::ostream &os, char const *const tag, usize const samples) const -> void {
        os << "# event-ring-ipc-bench (" << tag << "): " << samples
           << " interleaved samples/case\n";
        os << "case,metric,unit,value\n";
        char buf[128]{};
        for (auto const &row: m_rows) {
            std::snprintf(buf, sizeof(buf), "%s,%s,%s,%.4f\n", row.case_name, row.metric, row.unit,
                          row.value);
            os << buf;
        }
    }

    [[nodiscard]]
    auto median(char const *const case_name, char const *const metric) const -> double {
        std::vector<double> vals;
        for (auto const &r: m_rows) {
            if (std::strcmp(r.case_name, case_name) == 0 && std::strcmp(r.metric, metric) == 0) {
                vals.push_back(r.value);
            }
        }
        if (vals.empty()) {
            return 0.0;
        }
        std::sort(vals.begin(), vals.end());
        auto const mid = vals.size() / 2;
        return (vals.size() % 2 == 1) ? vals[mid] : 0.5 * (vals[mid - 1] + vals[mid]);
    }

  private:
    std::vector<SampleRow> m_rows{};
};

auto build_random_order() -> std::vector<u8> {
    std::vector<u8> order(ORDER_LENGTH, 0);
    u64 state = 0x9E37'79B9'7F4A'7C15ull;
    for (usize i = 0; i < ORDER_LENGTH; ++i) {
        state ^= state << 13u;
        state ^= state >> 7u;
        state ^= state << 17u;
        order[i] = static_cast<u8>(state & (FAN_IN_CLIENTS - 1u));
    }
    return order;
}

auto run_legacy_scenario(LegacyRealFixture &fx, ScenarioKind const kind,
                         std::vector<u8> const &order) -> RunResult {
    switch (kind) {
        case ScenarioKind::Inline1:
            return run_legacy_inline_rpc(fx, 1, 1, order);
        case ScenarioKind::Inline16:
            return run_legacy_inline_rpc(fx, BATCH_SIZE, 1, order);
        case ScenarioKind::FanIn32:
            return run_legacy_inline_rpc(fx, BATCH_SIZE, FAN_IN_CLIENTS, order);
        case ScenarioKind::Bulk4K:
            return run_legacy_4k_rpc(fx);
        case ScenarioKind::IrqAsync:
            return run_legacy_irq_rpc(fx);
        case ScenarioKind::SessionLifecycle32:
            return run_legacy_lifecycle(fx);
    }
    return {};
}

auto run_ring_scenario(EventRingRealFixture &fx, ScenarioKind const kind,
                       std::vector<u8> const &order) -> RunResult {
    switch (kind) {
        case ScenarioKind::Inline1:
            return run_ring_inline_rpc(fx, 1, 1, order);
        case ScenarioKind::Inline16:
            return run_ring_inline_rpc(fx, BATCH_SIZE, 1, order);
        case ScenarioKind::FanIn32:
            return run_ring_inline_rpc(fx, BATCH_SIZE, FAN_IN_CLIENTS, order);
        case ScenarioKind::Bulk4K:
            return run_ring_4k_rpc(fx);
        case ScenarioKind::IrqAsync:
            return run_ring_irq_rpc(fx);
        case ScenarioKind::SessionLifecycle32:
            return run_ring_lifecycle(fx);
    }
    return {};
}

auto run_suite(Recorder &baseline_rec, Recorder &stage1_rec, usize const rounds) -> bool {
    auto const order = build_random_order();
    auto legacy_fx = std::make_unique<LegacyRealFixture>();
    auto ring_fx = std::make_unique<EventRingRealFixture>();

    for (usize round = 0; round < rounds; ++round) {
        for (auto const &sc: SCENARIOS) {
            RunResult leg{};
            RunResult er{};
            if ((round & 1u) == 0u) {
                leg = run_legacy_scenario(*legacy_fx, sc.kind, order);
                er = run_ring_scenario(*ring_fx, sc.kind, order);
            } else {
                er = run_ring_scenario(*ring_fx, sc.kind, order);
                leg = run_legacy_scenario(*legacy_fx, sc.kind, order);
            }
            for (usize s = 0; s < sc.check_clients; ++s) {
                if (legacy_fx->totals[s] != ring_fx->totals[s]) {
                    std::fprintf(stderr, "state mismatch on %s session %zu: %llu vs %llu\n",
                                 sc.name, s, static_cast<unsigned long long>(legacy_fx->totals[s]),
                                 static_cast<unsigned long long>(ring_fx->totals[s]));
                    return false;
                }
            }
            if (leg.checksum != er.checksum) {
                std::fprintf(stderr, "checksum mismatch on %s: %llu vs %llu\n", sc.name,
                             static_cast<unsigned long long>(leg.checksum),
                             static_cast<unsigned long long>(er.checksum));
                return false;
            }
            baseline_rec.record(sc.name, leg);
            stage1_rec.record(sc.name, er);
        }
    }
    return true;
}
} // namespace

auto main(int argc, char **argv) -> int {
    bool const is_check = (argc == 2 && std::strcmp(argv[1], "check") == 0);
    bool const is_write = ((argc == 3 || argc == 4) && std::strcmp(argv[1], "write-csv") == 0);
    if (argc != 1 && !is_check && !is_write) {
        std::fprintf(stderr,
                     "usage: event-ring-ipc-bench [check | write-csv <dir> [stage-name]]\n");
        return 2;
    }

    if (is_check) {
        Recorder b, s;
        bool const ok = run_suite(b, s, 1);
        std::printf(ok ? "check ok\n" : "check FAILED\n");
        return ok ? 0 : 1;
    }

    {
        Recorder wb, ws;
        if (!run_suite(wb, ws, WARMUP_SAMPLES)) {
            return 1;
        }
    }

    Recorder baseline_rec;
    Recorder stage_rec;
    if (!run_suite(baseline_rec, stage_rec, SAMPLES)) {
        return 1;
    }

    if (is_write) {
        std::filesystem::path const dir{argv[2]};
        std::string const stage_name = (argc == 4) ? std::string{argv[3]} : std::string{"stage-1"};
        std::filesystem::create_directories(dir);
        auto const baseline_path = dir / "host-baseline.csv";
        if (stage_name == "stage-1" || !std::filesystem::exists(baseline_path)) {
            std::ofstream bf{baseline_path};
            if (!bf.is_open()) {
                std::fprintf(stderr, "failed to open baseline CSV file in %s\n", argv[2]);
                return 1;
            }
            baseline_rec.write_csv(bf, "real Loop+ProtocolServer+wire+Channel+Port+Interrupt",
                                   SAMPLES);
        }
        std::ofstream sf{dir / ("host-" + stage_name + ".csv")};
        if (!sf.is_open()) {
            std::fprintf(stderr, "failed to open stage CSV file in %s\n", argv[2]);
            return 1;
        }
        stage_rec.write_csv(sf, "real EventRing+BadgedCap+FrameSlice+HwToken+CoroServiceHost",
                            SAMPLES);
    }

    std::printf("host hardware medians of %zu interleaved rounds\n", SAMPLES);
    std::printf("%-21s | %10s | %10s | %8s | %10s | %10s\n", "scenario", "legacy ns", "ring ns",
                "speedup", "leg calls", "ring calls");
    std::printf(
        "----------------------+------------+------------+----------+------------+------------\n");
    for (auto const &sc: SCENARIOS) {
        auto const b_ns = baseline_rec.median(sc.name, "ns/op");
        auto const s_ns = stage_rec.median(sc.name, "ns/op");
        auto const b_tr = baseline_rec.median(sc.name, "transitions/op");
        auto const s_tr = stage_rec.median(sc.name, "transitions/op");
        std::printf("%-21s | %10.2f | %10.2f | %7.2fx | %10.3f | %10.3f\n", sc.name, b_ns, s_ns,
                    s_ns > 0.0 ? (b_ns / s_ns) : 0.0, b_tr, s_tr);
    }
    return 0;
}
