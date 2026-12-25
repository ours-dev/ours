/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_DESCRIPTOR_HPP
#define EVENT_RING_DESCRIPTOR_HPP 1

#include <ours/rights.hpp>
#include <ours/types.hpp>

#include <array>
#include <expected>
#include <type_traits>

#include <cstddef>
#include <cstring>

namespace event_ring {
enum class RingErr : u8 {
    RingFull = 0,
    CorruptedRing = 1,
    PayloadMismatch = 2,
    InvalidSandbox = 3,
    InvalidRing = 4,
    CapError = 5,
    /// The call did not get an answer; CompletionEntry::status says why.
    CallFailed = 6,
};

enum class SubmissionOp : u8 {
    Send = 0,
    OneWay = 1,
    Reply = 2,
};

enum class PayloadMode : u8 {
    Inline = 0,
    FrameSlice = 1,
    HandleTransfer = 2,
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
};

/// Flag bit on SubmissionEntry::flags linking consecutive descriptors into an atomic
/// all-or-nothing transaction. Linked descriptors validate and reserve destination CQ credits as
/// one unit before any handle installation or completion entry is committed.
inline constexpr u8 SQE_FLAG_CHAIN = 1u << 0;

/// Maximum number of descriptors permitted inside a single SQE_FLAG_CHAIN transaction.
inline constexpr usize MAX_CHAIN_LENGTH = 8;

/// Zero-copy read-only frame window carried in the 32-byte payload slot when
/// PayloadMode::FrameSlice is selected.
struct FrameSliceDesc {
    ours::Uandle frame = ours::Uandle::Invalid;
    u32 flags = 0;
    u64 offset = 0;
    u64 length = 0;
    u64 reserved = 0;

    constexpr auto operator==(FrameSliceDesc const &) const noexcept -> bool = default;
};
static_assert(sizeof(FrameSliceDesc) == 32);

/// Maximum number of `ours::Uandle`s transferred inside a single 32-byte `HandleTransferDesc`
/// (chainable up to `MAX_CHAIN_LENGTH * HANDLE_XFER_MAX = 32` handles).
inline constexpr usize HANDLE_XFER_MAX = 4;

/// Operation performed on each source handle in `HandleTransferDesc`.
enum class HandleTransferOp : u8 {
    Move = 0,
    Duplicate = 1,
};

/// Flag bit on `HandleTransferDesc::flags` indicating that `aux_badge` specifies an unforgeable
/// one-way sender badge minted onto `handles[0]` (`count == 1`, requiring `Rights::Mint`).
inline constexpr u8 HANDLE_XFER_MINT_BADGE = 1u << 0;

/// Flag bit on `HandleTransferDesc::flags` validating that `handles[0]` names a readable frame
/// handle for zero-copy slice delegation.
inline constexpr u8 HANDLE_XFER_FRAME_SLICE = 1u << 1;

/// Unified in-band handle delegation descriptor carried in the 32-byte payload slot when
/// `PayloadMode::HandleTransfer` is selected.
///
/// Transfers `1..4` `ours::Uandle`s of any kind (EventRing, Endpoint, event sources, Vmo,
/// Vma, Process, Thread, Job, Resource, Iommu, Bti, Pmt, Sampler), rejecting Channel, Port,
/// and Interrupt handles.
struct HandleTransferDesc {
    HandleTransferOp op = HandleTransferOp::Move;
    u8 count = 0;
    u8 flags = 0;
    u8 user_tag = 0;
    ours::Rights rights_mask = ours::Rights::SameRights;
    std::array<ours::Uandle, HANDLE_XFER_MAX> handles{};
    u64 aux_badge = 0;

    [[nodiscard]]
    static constexpr auto
    single(ours::Uandle const handle, HandleTransferOp const xfer_op = HandleTransferOp::Duplicate,
           ours::Rights const mask = ours::Rights::SameRights, u8 const tag = 0,
           u8 const extra_flags = 0, u64 const aux = 0) noexcept -> HandleTransferDesc {
        return HandleTransferDesc{
            .op = xfer_op,
            .count = 1,
            .flags = extra_flags,
            .user_tag = tag,
            .rights_mask = mask,
            .handles = {handle, ours::Uandle::Invalid, ours::Uandle::Invalid,
                        ours::Uandle::Invalid},
            .aux_badge = aux,
        };
    }

    [[nodiscard]]
    static constexpr auto mint_badged(ours::Uandle const handle, ours::Rights const mask,
                                      u64 const badge, u8 const tag = 0) noexcept
        -> HandleTransferDesc {
        return HandleTransferDesc{
            .op = HandleTransferOp::Duplicate,
            .count = 1,
            .flags = HANDLE_XFER_MINT_BADGE,
            .user_tag = tag,
            .rights_mask = mask,
            .handles = {handle, ours::Uandle::Invalid, ours::Uandle::Invalid,
                        ours::Uandle::Invalid},
            .aux_badge = badge,
        };
    }

    constexpr auto operator==(HandleTransferDesc const &) const noexcept -> bool = default;
};
static_assert(sizeof(HandleTransferDesc) == 32);

/// Operations dispatched when a SubmissionEntry targets a logical Endpoint handle.
enum class EndpointOp : u64 {
    AttachRing = 1,
    DetachRing = 2,
};

/// Operations dispatched when a SubmissionEntry targets an interrupt source handle.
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

/// Operations dispatched when a SubmissionEntry targets a monotonic timer source handle.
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

/// Operations dispatched when a SubmissionEntry targets a signal observer handle.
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
    ours::Uandle target = ours::Uandle::Invalid;
    ours::Uandle aux = ours::Uandle::Invalid;
    u64 reserved_hdr = 0;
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
    static auto make_send(ours::Uandle const target_handle, ours::Uandle const reply_ring,
                          u64 const ordinal, u32 const correlation_id, T const &value) noexcept
        -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Send,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(T)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = target_handle,
            .aux = reply_ring,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &value, sizeof(T));
        return out;
    }

    template <InlinePayload T>
    [[nodiscard]]
    static auto make_one_way(ours::Uandle const target_handle, u64 const ordinal,
                             u32 const correlation_id, T const &value) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(T)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = target_handle,
            .aux = ours::Uandle::Invalid,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &value, sizeof(T));
        return out;
    }

    template <InlinePayload T>
    [[nodiscard]]
    static auto make_reply(ours::Uandle const reply_handle, u64 const ordinal,
                           u32 const correlation_id, T const &value) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Reply,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(T)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = reply_handle,
            .aux = ours::Uandle::Invalid,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &value, sizeof(T));
        return out;
    }

    [[nodiscard]]
    static auto
    make_frame_slice_send(ours::Uandle const target_handle, ours::Uandle const reply_ring,
                          ours::Uandle const frame_handle, u64 const offset, u64 const length,
                          u64 const ordinal, u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Send,
            .mode = PayloadMode::FrameSlice,
            .inline_size = static_cast<u8>(sizeof(FrameSliceDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = target_handle,
            .aux = reply_ring,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        FrameSliceDesc const slice{
            .frame = frame_handle,
            .flags = 0,
            .offset = offset,
            .length = length,
            .reserved = 0,
        };
        std::memcpy(out.payload.data(), &slice, sizeof(slice));
        return out;
    }

    [[nodiscard]]
    static auto make_handle_transfer_send(ours::Uandle const target_handle,
                                          ours::Uandle const reply_ring,
                                          HandleTransferDesc const &xfer, u64 const ordinal,
                                          u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Send,
            .mode = PayloadMode::HandleTransfer,
            .inline_size = static_cast<u8>(sizeof(HandleTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = target_handle,
            .aux = reply_ring,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    [[nodiscard]]
    static auto make_handle_transfer_one_way(ours::Uandle const target_handle,
                                             HandleTransferDesc const &xfer, u64 const ordinal,
                                             u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::HandleTransfer,
            .inline_size = static_cast<u8>(sizeof(HandleTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = target_handle,
            .aux = ours::Uandle::Invalid,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    [[nodiscard]]
    static auto make_handle_transfer_reply(ours::Uandle const reply_handle,
                                           HandleTransferDesc const &xfer, u64 const ordinal,
                                           u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Reply,
            .mode = PayloadMode::HandleTransfer,
            .inline_size = static_cast<u8>(sizeof(HandleTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = reply_handle,
            .aux = ours::Uandle::Invalid,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    [[nodiscard]]
    static auto make_endpoint_attach(ours::Uandle const endpoint, ours::Uandle const worker_ring,
                                     u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = sizeof(u64),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = endpoint,
            .aux = worker_ring,
            .reserved_hdr = 0,
            .ordinal = static_cast<u64>(EndpointOp::AttachRing),
        };
        u64 const zero = 0;
        std::memcpy(out.payload.data(), &zero, sizeof(zero));
        return out;
    }

    [[nodiscard]]
    static auto make_endpoint_detach(ours::Uandle const endpoint, ours::Uandle const worker_ring,
                                     u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = sizeof(u64),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = endpoint,
            .aux = worker_ring,
            .reserved_hdr = 0,
            .ordinal = static_cast<u64>(EndpointOp::DetachRing),
        };
        u64 const zero = 0;
        std::memcpy(out.payload.data(), &zero, sizeof(zero));
        return out;
    }

    [[nodiscard]]
    static auto make_hw_bind(ours::Uandle const irq_source, ours::Uandle const target_ring,
                             u64 const vector_badge, u32 const line_options = 0,
                             u32 const correlation_id = 0) noexcept -> SubmissionEntry {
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
            .target = irq_source,
            .aux = target_ring,
            .reserved_hdr = 0,
            .ordinal = static_cast<u64>(HwTokenOp::Bind),
        };
        std::memcpy(out.payload.data(), &bind_req, sizeof(bind_req));
        return out;
    }

    [[nodiscard]]
    static auto make_hw_ack(ours::Uandle const irq_source, u32 const correlation_id = 0) noexcept
        -> SubmissionEntry {
        return make_one_way(irq_source, static_cast<u64>(HwTokenOp::Ack), correlation_id, u64{0});
    }

    [[nodiscard]]
    static auto make_hw_unbind(ours::Uandle const irq_source, u32 const correlation_id = 0) noexcept
        -> SubmissionEntry {
        return make_one_way(irq_source, static_cast<u64>(HwTokenOp::Unbind), correlation_id,
                            u64{0});
    }

    [[nodiscard]]
    static auto make_hw_trigger(ours::Uandle const irq_source, u64 const timestamp,
                                u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(irq_source, static_cast<u64>(HwTokenOp::Trigger), correlation_id,
                            timestamp);
    }

    [[nodiscard]]
    static auto make_timer_arm(ours::Uandle const timer_source, ours::Uandle const target_ring,
                               u64 const timer_badge, ours::Instant const deadline,
                               u32 const correlation_id = 0) noexcept -> SubmissionEntry {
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
            .target = timer_source,
            .aux = target_ring,
            .reserved_hdr = 0,
            .ordinal = static_cast<u64>(TimerOp::ArmAbsolute),
        };
        std::memcpy(out.payload.data(), &arm_req, sizeof(arm_req));
        return out;
    }

    [[nodiscard]]
    static auto make_timer_cancel(ours::Uandle const timer_source,
                                  u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(timer_source, static_cast<u64>(TimerOp::Cancel), correlation_id,
                            u64{0});
    }

    [[nodiscard]]
    static auto make_signal_bind(ours::Uandle const signal_source, ours::Uandle const target_ring,
                                 u64 const signal_badge, u32 const trigger_signals = 0,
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
            .target = signal_source,
            .aux = target_ring,
            .reserved_hdr = 0,
            .ordinal = static_cast<u64>(SignalOp::Bind),
        };
        std::memcpy(out.payload.data(), &bind_req, sizeof(bind_req));
        return out;
    }

    [[nodiscard]]
    static auto make_signal_unbind(ours::Uandle const signal_source,
                                   u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(signal_source, static_cast<u64>(SignalOp::Unbind), correlation_id,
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
    /// An ours::Status. Not Ok only on an RpcResponse that stands in for an answer which will
    /// never come; such an entry has no payload.
    u8 status = 0;
    u32 correlation_id = 0;
    u64 sender_badge = 0;
    ours::Uandle reply = ours::Uandle::Invalid;
    u32 reserved_hdr = 0;
    u64 ordinal = 0;
    std::array<std::byte, INLINE_PAYLOAD_MAX> payload{};

    template <InlinePayload T>
    [[nodiscard]]
    auto read_inline() const noexcept -> std::expected<T, RingErr> {
        if (status != 0u) {
            return std::unexpected(RingErr::CallFailed);
        }
        if (mode != PayloadMode::Inline || inline_size != sizeof(T)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        T out{};
        std::memcpy(&out, payload.data(), sizeof(T));
        return out;
    }

    [[nodiscard]]
    auto read_frame_slice() const noexcept -> std::expected<FrameSliceDesc, RingErr> {
        if (status != 0u) {
            return std::unexpected(RingErr::CallFailed);
        }
        if (mode != PayloadMode::FrameSlice || inline_size != sizeof(FrameSliceDesc)) {
            return std::unexpected(RingErr::PayloadMismatch);
        }
        FrameSliceDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return out;
    }

    [[nodiscard]]
    auto read_handle_transfer() const noexcept -> std::expected<HandleTransferDesc, RingErr> {
        if (status != 0u) {
            return std::unexpected(RingErr::CallFailed);
        }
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
