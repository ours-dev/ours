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
};

enum class CompletionKind : u8 {
    RpcRequest = 0,
    OneWayMessage = 1,
    RpcResponse = 2,
    IrqFired = 3,
    BadgeRevoked = 4,
    PageFault = 5,
};

struct ReplyTag {};

/// One-shot generational reply token minted when routing a two-way Send request.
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
};
static_assert(sizeof(CompletionEntry) == 64);
} // namespace event_ring

#endif // #ifndef EVENT_RING_DESCRIPTOR_HPP
