/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_DESCRIPTOR_HPP
#define EVENT_RING_DESCRIPTOR_HPP 1

#include <ours/types.hpp>

#include <array>
#include <expected>
#include <type_traits>

#include <cstddef>
#include <cstring>

#include <ecs_cap/capability.hpp>
#include <ecs_cap/entity_id.hpp>

namespace event_ring {
enum class RingErr : u8 {
    RingFull = 0,
    CorruptedRing = 1,
    PayloadMismatch = 2,
    InvalidSandbox = 3,
    InvalidRing = 4,
    CapError = 5,
};

enum class SubmissionOp : u8 {
    Send = 0,
    OneWay = 1,
    Reply = 2,
};

enum class PayloadMode : u8 {
    Inline = 0,
    FrameSlice = 1,
    CapTransfer = 2,
    HandleTransfer = 3,
};

enum class CompletionKind : u8 {
    RpcRequest = 0,
    OneWayMessage = 1,
    RpcResponse = 2,
    IrqFired = 3,
    BadgeRevoked = 4,
    PageFault = 5,
    TimerExpired = 6,
    SignalObserved = 7,
    SessionReady = 8,
};

/// Flag bit on SubmissionEntry::flags linking consecutive descriptors into an atomic
/// all-or-nothing transaction. Linked descriptors validate and reserve destination CQ credits as
/// one unit before any capability slot or completion entry is committed.
inline constexpr u8 SQE_FLAG_CHAIN = 1u << 0;

/// Maximum number of descriptors permitted inside a single SQE_FLAG_CHAIN transaction.
inline constexpr usize MAX_CHAIN_LENGTH = 8;

struct ReplyTag {};

/// One-shot generational reply token minted when routing a two-way Send request.
///
/// Encodes the reply-bearing worker ring index in the high 8 bits of |index| and the per-ring
/// local reply slot (`0..63`) in the low bits so reply resolution touches only the replying ring.
using ReplyToken = ecs_cap::EntityId<ReplyTag>;

/// Zero-copy read-only FrameObject window carried in the 32-byte payload slot when
/// PayloadMode::FrameSlice is selected.
struct FrameSliceDesc {
    ecs_cap::CapSlotId frame_slot{};
    u64 offset = 0;
    u64 length = 0;
    u64 flags = 0;

    constexpr auto operator==(FrameSliceDesc const &) const noexcept -> bool = default;
};
static_assert(sizeof(FrameSliceDesc) == 32);

/// Flag bit on CapTransferDesc indicating that |badge_or_offset| and |aux_length| specify a
/// bounds-checked [offset, offset + length) byte window on a FrameObject capability rather than a
/// newly minted sender badge.
inline constexpr u8 CAP_XFER_FRAME_SLICE = 1u << 0;

/// Unified in-band capability delegation descriptor carried in the 32-byte payload slot when
/// PayloadMode::CapTransfer is selected.
///
/// Attenuates |cap_slot| from the sender's CapTable (requiring CapRights::Grant across distinct
/// domains) with |rights_mask| and optional |badge_or_offset|, installs the derived capability into
/// the destination domain's CapTable, and rewrites |cap_slot|, |rights_mask|, and |expected_kind|
/// in the delivered CompletionEntry.
struct CapTransferDesc {
    ecs_cap::CapSlotId cap_slot{};
    ecs_cap::Rights rights_mask = ecs_cap::Rights::None;
    ecs_cap::PrimitiveKind expected_kind = ecs_cap::PrimitiveKind::None;
    u8 flags = 0;
    u32 tag = 0;
    u64 badge_or_offset = 0;
    u64 aux_length = 0;

    constexpr auto operator==(CapTransferDesc const &) const noexcept -> bool = default;
};
static_assert(sizeof(CapTransferDesc) == 32);

/// Maximum number of non-IPC kernel `Uandle`s transferred inside a single 32-byte
/// `HandleTransferDesc` (chainable up to `MAX_CHAIN_LENGTH * HANDLE_XFER_MAX = 32` handles).
inline constexpr usize HANDLE_XFER_MAX = 4;

/// Operation performed on each source handle in `HandleTransferDesc`.
enum class HandleTransferOp : u8 {
    Move = 0,
    Duplicate = 1,
};

/// Atomic ring-to-ring delegation descriptor for non-IPC kernel `Uandle`s (`Vmo`, `Vma`,
/// `Process`, `Thread`, `Job`, `Resource`, `Iommu`, `Bti`, `Pmt`, `Sampler`), rejecting legacy
/// `Channel`, `Port`, and `Interrupt` handles.
struct HandleTransferDesc {
    HandleTransferOp op = HandleTransferOp::Move;
    u8 count = 0;
    u16 reserved = 0;
    u32 rights_mask = 0x8000'0000u; // ours::Rights::SameRights
    std::array<u32, HANDLE_XFER_MAX> handles{};
    u64 tag = 0;

    constexpr auto operator==(HandleTransferDesc const &) const noexcept -> bool = default;
};
static_assert(sizeof(HandleTransferDesc) == 32);

/// Operations dispatched when a SubmissionEntry targets a Capability of PrimitiveKind::Endpoint.
enum class EndpointOp : u64 {
    AttachRing = 1,
    DetachRing = 2,
};

/// Operations dispatched when a SubmissionEntry targets a Capability of PrimitiveKind::HwToken.
enum class HwTokenOp : u64 {
    Bind = 1,
    Ack = 2,
    Unbind = 3,
    Trigger = 4,
};

/// Inline payload for HwTokenOp::Bind descriptors.
struct HwBindPayload {
    u64 vector_badge = 0;
    u32 line_options = 0;
    u32 reserved = 0;

    constexpr auto operator==(HwBindPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(HwBindPayload) == 16);

/// Operations dispatched when a SubmissionEntry targets a Capability of PrimitiveKind::TimerToken.
enum class TimerOp : u64 {
    ArmAbsolute = 1,
    Cancel = 2,
};

/// Inline payload for TimerOp::ArmAbsolute descriptors.
struct TimerArmPayload {
    u64 timer_badge = 0;
    ours::Instant deadline = 0;

    constexpr auto operator==(TimerArmPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(TimerArmPayload) == 16);

/// Operations dispatched when a SubmissionEntry targets a Capability of PrimitiveKind::SignalToken.
enum class SignalOp : u64 {
    Bind = 1,
    Unbind = 2,
};

/// Inline payload for SignalOp::Bind descriptors.
struct SignalBindPayload {
    u64 signal_badge = 0;
    u32 trigger_signals = 0;
    u32 reserved = 0;

    constexpr auto operator==(SignalBindPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(SignalBindPayload) == 16);

/// Inline payload delivered in CompletionKind::SignalObserved completion descriptors.
struct SignalObservedPayload {
    u32 asserted_signals = 0;
    u32 canceled = 0;
    i64 aux_code = 0;

    constexpr auto operator==(SignalObservedPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(SignalObservedPayload) == 16);

/// Operations dispatched when a SubmissionEntry targets a Capability of PrimitiveKind::Session.
enum class SessionOp : u64 {
    Bind = 1,
    Rearm = 2,
    Unbind = 3,
};

/// Inline payload for SessionOp::{Bind, Rearm} descriptors.
struct SessionBindPayload {
    u64 session_badge = 0;
    u32 trigger_signals = 0;
    u32 reserved = 0;

    constexpr auto operator==(SessionBindPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(SessionBindPayload) == 16);

/// Inline payload delivered in CompletionKind::SessionReady completion descriptors.
struct SessionReadyPayload {
    u32 asserted_signals = 0;
    u32 queued_messages = 0;
    u64 reserved = 0;

    constexpr auto operator==(SessionReadyPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(SessionReadyPayload) == 16);

inline constexpr usize INLINE_PAYLOAD_MAX = 32;

template <typename T>
concept InlinePayload = std::is_trivially_copyable_v<T> && (sizeof(T) <= INLINE_PAYLOAD_MAX);

/// 64-byte cache-line-aligned submission descriptor placed by a producer into its submission ring.
struct alignas(64) SubmissionEntry {
    SubmissionOp op = SubmissionOp::Send;
    PayloadMode mode = PayloadMode::Inline;
    u8 inline_size = 0;
    u8 flags = 0;
    u32 correlation_id = 0;
    ecs_cap::CapSlotId target_slot{};
    ecs_cap::CapSlotId aux_slot{};
    u64 ordinal = 0;
    std::array<std::byte, INLINE_PAYLOAD_MAX> payload{};

    [[nodiscard]]
    constexpr auto with_chain() const noexcept -> SubmissionEntry {
        auto copy = *this;
        copy.flags = static_cast<u8>(copy.flags | SQE_FLAG_CHAIN);
        return copy;
    }

    template <InlinePayload T>
    [[nodiscard]]
    static auto make_send(ecs_cap::CapSlotId const target, ecs_cap::CapSlotId const reply_ring,
                          u64 const ordinal, u32 const correlation_id, T const &value) noexcept
        -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Send,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(T)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = target,
            .aux_slot = reply_ring,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &value, sizeof(T));
        return out;
    }

    template <InlinePayload T>
    [[nodiscard]]
    static auto make_one_way(ecs_cap::CapSlotId const target, u64 const ordinal,
                             u32 const correlation_id, T const &value) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(T)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = target,
            .aux_slot = {},
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &value, sizeof(T));
        return out;
    }

    template <InlinePayload T>
    [[nodiscard]]
    static auto make_reply(ReplyToken const token, u64 const ordinal, u32 const correlation_id,
                           T const &value) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Reply,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(T)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = {.index = token.index, .generation = token.generation},
            .aux_slot = {},
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &value, sizeof(T));
        return out;
    }

    [[nodiscard]]
    static auto
    make_frame_slice_send(ecs_cap::CapSlotId const target, ecs_cap::CapSlotId const reply_ring,
                          ecs_cap::CapSlotId const frame_slot, u64 const offset, u64 const length,
                          u64 const ordinal, u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Send,
            .mode = PayloadMode::FrameSlice,
            .inline_size = static_cast<u8>(sizeof(FrameSliceDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = target,
            .aux_slot = reply_ring,
            .ordinal = ordinal,
        };
        FrameSliceDesc const slice{
            .frame_slot = frame_slot,
            .offset = offset,
            .length = length,
            .flags = 0,
        };
        std::memcpy(out.payload.data(), &slice, sizeof(slice));
        return out;
    }

    [[nodiscard]]
    static auto make_cap_transfer_send(ecs_cap::CapSlotId const target,
                                       ecs_cap::CapSlotId const reply_ring,
                                       CapTransferDesc const &xfer, u64 const ordinal,
                                       u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Send,
            .mode = PayloadMode::CapTransfer,
            .inline_size = static_cast<u8>(sizeof(CapTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = target,
            .aux_slot = reply_ring,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    [[nodiscard]]
    static auto make_cap_transfer_one_way(ecs_cap::CapSlotId const target,
                                          CapTransferDesc const &xfer, u64 const ordinal,
                                          u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::CapTransfer,
            .inline_size = static_cast<u8>(sizeof(CapTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = target,
            .aux_slot = {},
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    [[nodiscard]]
    static auto make_cap_transfer_reply(ReplyToken const token, CapTransferDesc const &xfer,
                                        u64 const ordinal, u32 const correlation_id) noexcept
        -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Reply,
            .mode = PayloadMode::CapTransfer,
            .inline_size = static_cast<u8>(sizeof(CapTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = {.index = token.index, .generation = token.generation},
            .aux_slot = {},
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    [[nodiscard]]
    static auto make_handle_transfer_send(ecs_cap::CapSlotId const target,
                                          ecs_cap::CapSlotId const reply_ring,
                                          HandleTransferDesc const &xfer, u64 const ordinal,
                                          u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Send,
            .mode = PayloadMode::HandleTransfer,
            .inline_size = static_cast<u8>(sizeof(HandleTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = target,
            .aux_slot = reply_ring,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    [[nodiscard]]
    static auto make_handle_transfer_one_way(ecs_cap::CapSlotId const target,
                                             HandleTransferDesc const &xfer, u64 const ordinal,
                                             u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::HandleTransfer,
            .inline_size = static_cast<u8>(sizeof(HandleTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = target,
            .aux_slot = {},
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    [[nodiscard]]
    static auto make_handle_transfer_reply(ReplyToken const token, HandleTransferDesc const &xfer,
                                           u64 const ordinal, u32 const correlation_id) noexcept
        -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Reply,
            .mode = PayloadMode::HandleTransfer,
            .inline_size = static_cast<u8>(sizeof(HandleTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = {.index = token.index, .generation = token.generation},
            .aux_slot = {},
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    [[nodiscard]]
    static auto make_endpoint_attach(ecs_cap::CapSlotId const endpoint_slot,
                                     ecs_cap::CapSlotId const worker_ring_slot,
                                     u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = sizeof(u64),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = endpoint_slot,
            .aux_slot = worker_ring_slot,
            .ordinal = static_cast<u64>(EndpointOp::AttachRing),
        };
        u64 const zero = 0;
        std::memcpy(out.payload.data(), &zero, sizeof(zero));
        return out;
    }

    [[nodiscard]]
    static auto make_endpoint_detach(ecs_cap::CapSlotId const endpoint_slot,
                                     ecs_cap::CapSlotId const worker_ring_slot,
                                     u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = sizeof(u64),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = endpoint_slot,
            .aux_slot = worker_ring_slot,
            .ordinal = static_cast<u64>(EndpointOp::DetachRing),
        };
        u64 const zero = 0;
        std::memcpy(out.payload.data(), &zero, sizeof(zero));
        return out;
    }

    [[nodiscard]]
    static auto make_hw_bind(ecs_cap::CapSlotId const hw_slot,
                             ecs_cap::CapSlotId const target_ring_slot, u64 const vector_badge,
                             u32 const line_options = 0, u32 const correlation_id = 0) noexcept
        -> SubmissionEntry {
        HwBindPayload const bind_req{
            .vector_badge = vector_badge,
            .line_options = line_options,
            .reserved = 0,
        };
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(HwBindPayload)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = hw_slot,
            .aux_slot = target_ring_slot,
            .ordinal = static_cast<u64>(HwTokenOp::Bind),
        };
        std::memcpy(out.payload.data(), &bind_req, sizeof(bind_req));
        return out;
    }

    [[nodiscard]]
    static auto make_hw_ack(ecs_cap::CapSlotId const hw_slot, u32 const correlation_id = 0) noexcept
        -> SubmissionEntry {
        return make_one_way(hw_slot, static_cast<u64>(HwTokenOp::Ack), correlation_id, u64{0});
    }

    [[nodiscard]]
    static auto make_hw_unbind(ecs_cap::CapSlotId const hw_slot,
                               u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(hw_slot, static_cast<u64>(HwTokenOp::Unbind), correlation_id, u64{0});
    }

    [[nodiscard]]
    static auto make_hw_trigger(ecs_cap::CapSlotId const hw_slot, u64 const timestamp,
                                u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(hw_slot, static_cast<u64>(HwTokenOp::Trigger), correlation_id,
                            timestamp);
    }

    [[nodiscard]]
    static auto make_timer_arm(ecs_cap::CapSlotId const timer_slot,
                               ecs_cap::CapSlotId const target_ring_slot, u64 const timer_badge,
                               ours::Instant const deadline, u32 const correlation_id = 0) noexcept
        -> SubmissionEntry {
        TimerArmPayload const arm_req{
            .timer_badge = timer_badge,
            .deadline = deadline,
        };
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(TimerArmPayload)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = timer_slot,
            .aux_slot = target_ring_slot,
            .ordinal = static_cast<u64>(TimerOp::ArmAbsolute),
        };
        std::memcpy(out.payload.data(), &arm_req, sizeof(arm_req));
        return out;
    }

    [[nodiscard]]
    static auto make_timer_cancel(ecs_cap::CapSlotId const timer_slot,
                                  u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(timer_slot, static_cast<u64>(TimerOp::Cancel), correlation_id, u64{0});
    }

    [[nodiscard]]
    static auto make_signal_bind(ecs_cap::CapSlotId const signal_slot,
                                 ecs_cap::CapSlotId const target_ring_slot, u64 const signal_badge,
                                 u32 const trigger_signals = 0,
                                 u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        SignalBindPayload const bind_req{
            .signal_badge = signal_badge,
            .trigger_signals = trigger_signals,
            .reserved = 0,
        };
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(SignalBindPayload)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = signal_slot,
            .aux_slot = target_ring_slot,
            .ordinal = static_cast<u64>(SignalOp::Bind),
        };
        std::memcpy(out.payload.data(), &bind_req, sizeof(bind_req));
        return out;
    }

    [[nodiscard]]
    static auto make_signal_unbind(ecs_cap::CapSlotId const signal_slot,
                                   u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(signal_slot, static_cast<u64>(SignalOp::Unbind), correlation_id,
                            u64{0});
    }

    [[nodiscard]]
    static auto make_session_bind(ecs_cap::CapSlotId const session_slot,
                                  ecs_cap::CapSlotId const target_ring_slot,
                                  u64 const session_badge, u32 const trigger_signals,
                                  u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        SessionBindPayload const bind_req{
            .session_badge = session_badge,
            .trigger_signals = trigger_signals,
            .reserved = 0,
        };
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(SessionBindPayload)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = session_slot,
            .aux_slot = target_ring_slot,
            .ordinal = static_cast<u64>(SessionOp::Bind),
        };
        std::memcpy(out.payload.data(), &bind_req, sizeof(bind_req));
        return out;
    }

    [[nodiscard]]
    static auto make_session_rearm(ecs_cap::CapSlotId const session_slot,
                                   ecs_cap::CapSlotId const target_ring_slot,
                                   u64 const session_badge, u32 const trigger_signals,
                                   u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        SessionBindPayload const bind_req{
            .session_badge = session_badge,
            .trigger_signals = trigger_signals,
            .reserved = 0,
        };
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(SessionBindPayload)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target_slot = session_slot,
            .aux_slot = target_ring_slot,
            .ordinal = static_cast<u64>(SessionOp::Rearm),
        };
        std::memcpy(out.payload.data(), &bind_req, sizeof(bind_req));
        return out;
    }

    [[nodiscard]]
    static auto make_session_unbind(ecs_cap::CapSlotId const session_slot,
                                    u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(session_slot, static_cast<u64>(SessionOp::Unbind), correlation_id,
                            u64{0});
    }

    template <InlinePayload T>
    [[nodiscard]]
    auto read_inline() const noexcept -> std::expected<T, RingErr> {
        if (mode != PayloadMode::Inline || inline_size != sizeof(T)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        T out{};
        std::memcpy(&out, payload.data(), sizeof(T));
        return out;
    }

    [[nodiscard]]
    auto read_frame_slice() const noexcept -> std::expected<FrameSliceDesc, RingErr> {
        if (mode != PayloadMode::FrameSlice || inline_size != sizeof(FrameSliceDesc)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        FrameSliceDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return out;
    }

    [[nodiscard]]
    auto read_cap_transfer() const noexcept -> std::expected<CapTransferDesc, RingErr> {
        if (mode != PayloadMode::CapTransfer || inline_size != sizeof(CapTransferDesc)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        CapTransferDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return out;
    }

    [[nodiscard]]
    auto read_handle_transfer() const noexcept -> std::expected<HandleTransferDesc, RingErr> {
        if (mode != PayloadMode::HandleTransfer || inline_size != sizeof(HandleTransferDesc)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        HandleTransferDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return out;
    }
};
static_assert(sizeof(SubmissionEntry) == 64);

/// 64-byte cache-line-aligned completion descriptor delivered into a consumer's completion ring.
struct alignas(64) CompletionEntry {
    CompletionKind kind = CompletionKind::RpcRequest;
    PayloadMode mode = PayloadMode::Inline;
    u8 inline_size = 0;
    u8 status = 0;
    u32 correlation_id = 0;
    u64 sender_badge = 0;
    ReplyToken reply_token{};
    u64 ordinal = 0;
    std::array<std::byte, INLINE_PAYLOAD_MAX> payload{};

    template <InlinePayload T>
    [[nodiscard]]
    auto read_inline() const noexcept -> std::expected<T, RingErr> {
        if (mode != PayloadMode::Inline || inline_size != sizeof(T)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        T out{};
        std::memcpy(&out, payload.data(), sizeof(T));
        return out;
    }

    [[nodiscard]]
    auto read_frame_slice() const noexcept -> std::expected<FrameSliceDesc, RingErr> {
        if (mode != PayloadMode::FrameSlice || inline_size != sizeof(FrameSliceDesc)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        FrameSliceDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return out;
    }

    [[nodiscard]]
    auto read_cap_transfer() const noexcept -> std::expected<CapTransferDesc, RingErr> {
        if (mode != PayloadMode::CapTransfer || inline_size != sizeof(CapTransferDesc)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        CapTransferDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return out;
    }

    [[nodiscard]]
    auto read_handle_transfer() const noexcept -> std::expected<HandleTransferDesc, RingErr> {
        if (mode != PayloadMode::HandleTransfer || inline_size != sizeof(HandleTransferDesc)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        HandleTransferDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return out;
    }
};
static_assert(sizeof(CompletionEntry) == 64);
} // namespace event_ring

#endif // #ifndef EVENT_RING_DESCRIPTOR_HPP
