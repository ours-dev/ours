/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_EVENT_RING_HPP
#define OURS_EVENT_RING_HPP 1

#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <span>
#include <type_traits>
#include <utility>

#include <cstddef>
#include <cstring>

#include <ustl/result.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours {
/// Default rights granted on newly created `EventRing` and logical `Endpoint` handles.
inline constexpr Rights EVENT_RING_DEFAULT_RIGHTS = Rights::Read | Rights::Write |
                                                    Rights::Transfer | Rights::Duplicate |
                                                    Rights::Mint | Rights::Destroy;

/// Options accepted by `endpoint_create`.
enum class EndpointCreateOptions : u32 {
    None = 0,
};
USTL_ENABLE_ENUM_BITMASK(EndpointCreateOptions);

/// Options accepted by `timer_create`.
enum class TimerCreateOptions : u32 {
    None = 0,
};
USTL_ENABLE_ENUM_BITMASK(TimerCreateOptions);

/// Options accepted by `event_ring_create`.
///
/// Low three bits select the power-of-two submission/completion descriptor capacity (`None` = 16,
/// `Cap32` = 32, `Cap64` = 64, `Cap128` = 128, `Cap256` = 256).
enum class EventRingCreateOptions : u32 {
    None = 0,
    Cap32 = 1u,
    Cap64 = 2u,
    Cap128 = 3u,
    Cap256 = 4u,
    CapacityMask = 0x7u,
};
USTL_ENABLE_ENUM_BITMASK(EventRingCreateOptions);

/// Options accepted by `event_ring_enter`.
enum class EventRingEnterOptions : u32 {
    None = 0,
    /// Blocks interruptibly after draining submissions until at least one completion entry is
    /// ready on the ring's completion queue, |deadline| expires, or the ring is torn down.
    Wait = 1u << 0,
    /// Blocks interruptibly until destination completion queues expose enough unreserved credits to
    /// accept every submitted entry in the batch (up to |deadline|), keeping unaccepted entries in
    /// place at the submission head rather than returning immediately on backpressure.
    WaitSend = 1u << 1,
};
USTL_ENABLE_ENUM_BITMASK(EventRingEnterOptions);

/// Default descriptor count per submission and completion ring inside a 1-page EventRing.
inline constexpr usize EVENT_RING_CAPACITY = 16;

/// Maximum configurable descriptor count per submission and completion ring.
inline constexpr usize EVENT_RING_MAX_CAPACITY = 256;

/// Default size in bytes of the pinned shared VMO backing a 16-entry EventRing.
inline constexpr usize EVENT_RING_VMO_BYTES = 4096;

/// Decodes the requested ring capacity from |options|, or returns 0 when unknown bits are set.
[[nodiscard]]
constexpr auto event_ring_capacity_from_options(EventRingCreateOptions const options) noexcept
    -> usize {
    auto const raw = std::to_underlying(options);
    if ((raw & ~std::to_underlying(EventRingCreateOptions::CapacityMask)) != 0u) {
        return 0;
    }
    switch (raw & std::to_underlying(EventRingCreateOptions::CapacityMask)) {
        case 0u:
            return 16;
        case 1u:
            return 32;
        case 2u:
            return 64;
        case 3u:
            return 128;
        case 4u:
            return 256;
        default:
            return 0;
    }
}

/// Computes the page-aligned contiguous VMO byte size required for an EventRing of |capacity|
/// submission and |capacity| completion descriptors (`512` bytes of control blocks + `128 * cap`).
[[nodiscard]]
constexpr auto event_ring_vmo_bytes_for_capacity(usize const capacity) noexcept -> usize {
    usize const raw_bytes = 512u + capacity * 128u;
    return (raw_bytes + 4095u) & ~usize{4095u};
}

/// Error reported by shared-memory EventRing view and descriptor helpers.
enum class RingErr : u8 {
    RingFull = 0,
    CorruptedRing = 1,
    PayloadMismatch = 2,
    InvalidSandbox = 3,
    InvalidRing = 4,
    CapError = 5,
    /// The call did not get an answer; `CompletionEntry::status` says why.
    CallFailed = 6,
};

/// Kind of operation encoded in a `SubmissionEntry`.
enum class SubmissionOp : u8 {
    Send = 0,
    OneWay = 1,
    Reply = 2,
};

/// Payload encoding carried by a `SubmissionEntry` or `CompletionEntry`.
enum class PayloadMode : u8 {
    Inline = 0,
    FrameSlice = 1,
    HandleTransfer = 2,
};

/// Kind of completion delivered in a `CompletionEntry`.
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

/// Flag bit on `SubmissionEntry::flags` linking consecutive descriptors into a chain that is
/// validated and reserved up front and delivered together (dropping a later step cleanly only if
/// its destination ring closes, changes receiver, or its badge is revoked mid-commit).
inline constexpr u8 SQE_FLAG_CHAIN = 1u << 0;

/// Maximum number of descriptors permitted inside a single `SQE_FLAG_CHAIN` transaction.
inline constexpr usize MAX_CHAIN_LENGTH = 8;

/// Zero-copy read-only frame window carried in the 32-byte payload slot when
/// `PayloadMode::FrameSlice` is selected.
struct FrameSliceDesc {
    Uandle frame = Uandle::Invalid;
    u32 flags = 0;
    u64 offset = 0;
    u64 length = 0;
    u64 reserved = 0;

    constexpr auto operator==(FrameSliceDesc const &) const noexcept -> bool = default;
};
static_assert(sizeof(FrameSliceDesc) == 32);

/// Maximum number of `Uandle`s transferred inside a single 32-byte `HandleTransferDesc`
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
/// Transfers `1..4` `Uandle`s of any kind (EventRing, Endpoint, Interrupt, Timer, event sources,
/// Vmo, Vma, Process, Thread, Job, Resource, Iommu, Bti, Pmt, Sampler), rejecting Channel and Port
/// handles.
struct HandleTransferDesc {
    HandleTransferOp op = HandleTransferOp::Move;
    u8 count = 0;
    u8 flags = 0;
    u8 user_tag = 0;
    Rights rights_mask = Rights::SameRights;
    std::array<Uandle, HANDLE_XFER_MAX> handles{};
    u64 aux_badge = 0;

    /// Builds a single-handle transfer descriptor for |handle|.
    [[nodiscard]]
    static constexpr auto single(Uandle const handle,
                                 HandleTransferOp const xfer_op = HandleTransferOp::Duplicate,
                                 Rights const mask = Rights::SameRights, u8 const tag = 0,
                                 u8 const extra_flags = 0, u64 const aux = 0) noexcept
        -> HandleTransferDesc {
        return HandleTransferDesc{
            .op = xfer_op,
            .count = 1,
            .flags = extra_flags,
            .user_tag = tag,
            .rights_mask = mask,
            .handles = {handle, Uandle::Invalid, Uandle::Invalid, Uandle::Invalid},
            .aux_badge = aux,
        };
    }

    /// Builds a single-handle duplicate descriptor that mints |badge| onto |handle|.
    [[nodiscard]]
    static constexpr auto mint_badged(Uandle const handle, Rights const mask, u64 const badge,
                                      u8 const tag = 0) noexcept -> HandleTransferDesc {
        return HandleTransferDesc{
            .op = HandleTransferOp::Duplicate,
            .count = 1,
            .flags = HANDLE_XFER_MINT_BADGE,
            .user_tag = tag,
            .rights_mask = mask,
            .handles = {handle, Uandle::Invalid, Uandle::Invalid, Uandle::Invalid},
            .aux_badge = badge,
        };
    }

    constexpr auto operator==(HandleTransferDesc const &) const noexcept -> bool = default;
};
static_assert(sizeof(HandleTransferDesc) == 32);

/// Operations dispatched when a `SubmissionEntry` targets a logical `Endpoint` handle.
enum class EndpointOp : u64 {
    AttachRing = 1,
    DetachRing = 2,
};

/// Operations dispatched when a `SubmissionEntry` targets an `Interrupt` handle.
enum class InterruptOp : u64 {
    Bind = 1,
    Ack = 2,
    Unbind = 3,
    Trigger = 4,
};

/// Inline payload for `InterruptOp::Bind` descriptors.
struct InterruptBindPayload {
    u64 vector_badge = 0;
    u32 line_options = 0;
    u32 reserved = 0;

    constexpr auto operator==(InterruptBindPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(InterruptBindPayload) == 16);

/// Operations dispatched when a `SubmissionEntry` targets a monotonic `Timer` handle.
enum class TimerOp : u64 {
    ArmAbsolute = 1,
    Cancel = 2,
};

/// Inline payload for `TimerOp::ArmAbsolute` descriptors.
struct TimerArmPayload {
    u64 timer_badge = 0;
    Instant deadline = 0;

    constexpr auto operator==(TimerArmPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(TimerArmPayload) == 16);

/// Operations dispatched when a `SubmissionEntry` targets a signal observer handle.
enum class SignalOp : u64 {
    Bind = 1,
    Unbind = 2,
};

/// Inline payload for `SignalOp::Bind` descriptors.
struct SignalBindPayload {
    u64 signal_badge = 0;
    u32 trigger_signals = 0;
    u32 reserved = 0;

    constexpr auto operator==(SignalBindPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(SignalBindPayload) == 16);

/// Inline payload delivered in `CompletionKind::SignalObserved` completion descriptors.
struct SignalObservedPayload {
    u32 asserted_signals = 0;
    u32 canceled = 0;
    i64 aux_code = 0;

    constexpr auto operator==(SignalObservedPayload const &) const noexcept -> bool = default;
};
static_assert(sizeof(SignalObservedPayload) == 16);

/// Maximum byte size of an inline descriptor payload.
inline constexpr usize INLINE_PAYLOAD_MAX = 32;

/// Concept matching trivially copyable payload types that fit inside `INLINE_PAYLOAD_MAX`.
template <typename T>
concept InlinePayload = std::is_trivially_copyable_v<T> && (sizeof(T) <= INLINE_PAYLOAD_MAX);

/// 64-byte cache-line-aligned submission descriptor placed by a producer into its submission ring.
struct alignas(64) SubmissionEntry {
    SubmissionOp op = SubmissionOp::Send;
    PayloadMode mode = PayloadMode::Inline;
    u8 inline_size = 0;
    u8 flags = 0;
    u32 correlation_id = 0;
    Uandle target = Uandle::Invalid;
    Uandle aux = Uandle::Invalid;
    u64 reserved_hdr = 0;
    u64 ordinal = 0;
    std::array<std::byte, INLINE_PAYLOAD_MAX> payload{};

    /// Returns a copy of this descriptor with `SQE_FLAG_CHAIN` set.
    [[nodiscard]]
    constexpr auto with_chain() const noexcept -> SubmissionEntry {
        auto copy = *this;
        copy.flags = static_cast<u8>(copy.flags | SQE_FLAG_CHAIN);
        return copy;
    }

    /// Builds a two-way inline RPC submission targeting |target_handle|.
    template <InlinePayload T>
    [[nodiscard]]
    static auto make_send(Uandle const target_handle, Uandle const reply_ring, u64 const ordinal,
                          u32 const correlation_id, T const &value) noexcept -> SubmissionEntry {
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

    /// Builds a one-way inline submission targeting |target_handle|.
    template <InlinePayload T>
    [[nodiscard]]
    static auto make_one_way(Uandle const target_handle, u64 const ordinal,
                             u32 const correlation_id, T const &value) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(T)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = target_handle,
            .aux = Uandle::Invalid,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &value, sizeof(T));
        return out;
    }

    /// Builds an inline RPC reply submission for one-shot |reply_handle|.
    template <InlinePayload T>
    [[nodiscard]]
    static auto make_reply(Uandle const reply_handle, u64 const ordinal, u32 const correlation_id,
                           T const &value) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Reply,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(T)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = reply_handle,
            .aux = Uandle::Invalid,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &value, sizeof(T));
        return out;
    }

    /// Builds a two-way frame-slice delegation submission.
    [[nodiscard]]
    static auto make_frame_slice_send(Uandle const target_handle, Uandle const reply_ring,
                                      Uandle const frame_handle, u64 const offset, u64 const length,
                                      u64 const ordinal, u32 const correlation_id) noexcept
        -> SubmissionEntry {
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

    /// Builds a two-way handle-transfer submission.
    [[nodiscard]]
    static auto make_handle_transfer_send(Uandle const target_handle, Uandle const reply_ring,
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

    /// Builds a one-way handle-transfer submission.
    [[nodiscard]]
    static auto make_handle_transfer_one_way(Uandle const target_handle,
                                             HandleTransferDesc const &xfer, u64 const ordinal,
                                             u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::HandleTransfer,
            .inline_size = static_cast<u8>(sizeof(HandleTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = target_handle,
            .aux = Uandle::Invalid,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    /// Builds a handle-transfer reply submission for one-shot |reply_handle|.
    [[nodiscard]]
    static auto make_handle_transfer_reply(Uandle const reply_handle,
                                           HandleTransferDesc const &xfer, u64 const ordinal,
                                           u32 const correlation_id) noexcept -> SubmissionEntry {
        SubmissionEntry out{
            .op = SubmissionOp::Reply,
            .mode = PayloadMode::HandleTransfer,
            .inline_size = static_cast<u8>(sizeof(HandleTransferDesc)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = reply_handle,
            .aux = Uandle::Invalid,
            .reserved_hdr = 0,
            .ordinal = ordinal,
        };
        std::memcpy(out.payload.data(), &xfer, sizeof(xfer));
        return out;
    }

    /// Builds a submission attaching |worker_ring| to logical |endpoint|.
    [[nodiscard]]
    static auto make_endpoint_attach(Uandle const endpoint, Uandle const worker_ring,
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

    /// Builds a submission detaching |worker_ring| from logical |endpoint|.
    [[nodiscard]]
    static auto make_endpoint_detach(Uandle const endpoint, Uandle const worker_ring,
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

    /// Builds a submission binding |irq_source| onto |target_ring| with |vector_badge|.
    [[nodiscard]]
    static auto make_interrupt_bind(Uandle const irq_source, Uandle const target_ring,
                                    u64 const vector_badge, u32 const line_options = 0,
                                    u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        InterruptBindPayload const bind_req{
            .vector_badge = vector_badge,
            .line_options = line_options,
            .reserved = 0,
        };
        SubmissionEntry out{
            .op = SubmissionOp::OneWay,
            .mode = PayloadMode::Inline,
            .inline_size = static_cast<u8>(sizeof(InterruptBindPayload)),
            .flags = 0,
            .correlation_id = correlation_id,
            .target = irq_source,
            .aux = target_ring,
            .reserved_hdr = 0,
            .ordinal = static_cast<u64>(InterruptOp::Bind),
        };
        std::memcpy(out.payload.data(), &bind_req, sizeof(bind_req));
        return out;
    }

    /// Builds a submission acknowledging and re-arming |irq_source|.
    ///
    /// Behavior:
    ///   - It stays queued, with what follows it, until the interrupt's last completion has been
    ///     drained.
    [[nodiscard]]
    static auto make_interrupt_ack(Uandle const irq_source, u32 const correlation_id = 0) noexcept
        -> SubmissionEntry {
        return make_one_way(irq_source, static_cast<u64>(InterruptOp::Ack), correlation_id, u64{0});
    }

    /// Builds a submission unbinding |irq_source| from its EventRing.
    [[nodiscard]]
    static auto make_interrupt_unbind(Uandle const irq_source,
                                      u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(irq_source, static_cast<u64>(InterruptOp::Unbind), correlation_id,
                            u64{0});
    }

    /// Builds a submission triggering virtual |irq_source| with |timestamp|.
    [[nodiscard]]
    static auto make_interrupt_trigger(Uandle const irq_source, u64 const timestamp,
                                       u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(irq_source, static_cast<u64>(InterruptOp::Trigger), correlation_id,
                            timestamp);
    }

    /// Builds a submission arming |timer_source| onto |target_ring| for |deadline|.
    [[nodiscard]]
    static auto make_timer_arm(Uandle const timer_source, Uandle const target_ring,
                               u64 const timer_badge, Instant const deadline,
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

    /// Builds a submission canceling |timer_source|.
    [[nodiscard]]
    static auto make_timer_cancel(Uandle const timer_source, u32 const correlation_id = 0) noexcept
        -> SubmissionEntry {
        return make_one_way(timer_source, static_cast<u64>(TimerOp::Cancel), correlation_id,
                            u64{0});
    }

    /// Builds a submission binding |signal_source| onto |target_ring|.
    [[nodiscard]]
    static auto make_signal_bind(Uandle const signal_source, Uandle const target_ring,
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

    /// Builds a submission unbinding |signal_source|.
    [[nodiscard]]
    static auto make_signal_unbind(Uandle const signal_source,
                                   u32 const correlation_id = 0) noexcept -> SubmissionEntry {
        return make_one_way(signal_source, static_cast<u64>(SignalOp::Unbind), correlation_id,
                            u64{0});
    }

    /// Decodes an inline payload of type `T`.
    template <InlinePayload T>
    [[nodiscard]]
    auto read_inline() const noexcept -> ustl::Result<T, RingErr> {
        if (mode != PayloadMode::Inline || inline_size != sizeof(T)) {
            return ustl::err(RingErr::PayloadMismatch);
        }
        T out{};
        std::memcpy(&out, payload.data(), sizeof(T));
        return ustl::ok(out);
    }

    /// Decodes a `FrameSliceDesc` payload.
    [[nodiscard]]
    auto read_frame_slice() const noexcept -> ustl::Result<FrameSliceDesc, RingErr> {
        if (mode != PayloadMode::FrameSlice || inline_size != sizeof(FrameSliceDesc)) {
            return ustl::err(RingErr::PayloadMismatch);
        }
        FrameSliceDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return ustl::ok(out);
    }

    /// Decodes a `HandleTransferDesc` payload.
    [[nodiscard]]
    auto read_handle_transfer() const noexcept -> ustl::Result<HandleTransferDesc, RingErr> {
        if (mode != PayloadMode::HandleTransfer || inline_size != sizeof(HandleTransferDesc)) {
            return ustl::err(RingErr::PayloadMismatch);
        }
        HandleTransferDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return ustl::ok(out);
    }
};
static_assert(sizeof(SubmissionEntry) == 64);

/// 64-byte cache-line-aligned completion descriptor delivered into a consumer's completion ring.
struct alignas(64) CompletionEntry {
    CompletionKind kind = CompletionKind::RpcRequest;
    PayloadMode mode = PayloadMode::Inline;
    u8 inline_size = 0;
    /// An `ours::Status`. Non-zero only on an `RpcResponse` that stands in for an answer which
    /// will never come; such an entry has no payload.
    u8 status = 0;
    u32 correlation_id = 0;
    u64 sender_badge = 0;
    Uandle reply = Uandle::Invalid;
    u32 reserved_hdr = 0;
    u64 ordinal = 0;
    std::array<std::byte, INLINE_PAYLOAD_MAX> payload{};

    /// Decodes an inline payload of type `T`.
    template <InlinePayload T>
    [[nodiscard]]
    auto read_inline() const noexcept -> ustl::Result<T, RingErr> {
        if (status != 0u) {
            return ustl::err(RingErr::CallFailed);
        }
        if (mode != PayloadMode::Inline || inline_size != sizeof(T)) {
            return ustl::err(RingErr::PayloadMismatch);
        }
        T out{};
        std::memcpy(&out, payload.data(), sizeof(T));
        return ustl::ok(out);
    }

    /// Decodes a `FrameSliceDesc` payload.
    [[nodiscard]]
    auto read_frame_slice() const noexcept -> ustl::Result<FrameSliceDesc, RingErr> {
        if (status != 0u) {
            return ustl::err(RingErr::CallFailed);
        }
        if (mode != PayloadMode::FrameSlice || inline_size != sizeof(FrameSliceDesc)) {
            return ustl::err(RingErr::PayloadMismatch);
        }
        FrameSliceDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return ustl::ok(out);
    }

    /// Decodes a `HandleTransferDesc` payload.
    [[nodiscard]]
    auto read_handle_transfer() const noexcept -> ustl::Result<HandleTransferDesc, RingErr> {
        if (status != 0u) {
            return ustl::err(RingErr::CallFailed);
        }
        if (mode != PayloadMode::HandleTransfer || inline_size != sizeof(HandleTransferDesc)) {
            return ustl::err(RingErr::PayloadMismatch);
        }
        HandleTransferDesc out{};
        std::memcpy(&out, payload.data(), sizeof(out));
        return ustl::ok(out);
    }
};
static_assert(sizeof(CompletionEntry) == 64);

/// Cache-line-isolated shared-memory ring indices.
///
/// The producer advances `tail` and the consumer advances `head`. Every step checks that
/// `tail - head <= capacity` before indexing into the ring array.
struct alignas(64) RingControl {
    u32 capacity = 0;
    u32 flags = 0;

    alignas(64) std::atomic<u32> head{0};
    alignas(64) std::atomic<u32> tail{0};
    alignas(64) std::atomic<u32> dropped{0};
};
static_assert(sizeof(RingControl) == 256);

/// Single-producer single-consumer view over a shared-memory `RingControl` and descriptor span.
template <typename Entry>
    requires std::is_trivially_copyable_v<Entry>
class SpscRingView final {
  public:
    constexpr SpscRingView(RingControl &control, std::span<Entry> const entries) noexcept
        : m_control(control), m_entries(entries), m_mask(static_cast<u32>(entries.size() - 1u)) {}

    /// Reports whether the control capacity and entry span have matching power-of-two sizes.
    [[nodiscard]]
    auto valid_shape() const noexcept -> bool {
        auto const n = m_entries.size();
        return n > 0 && (n & (n - 1u)) == 0u && m_control.capacity == static_cast<u32>(n);
    }

    /// Returns the number of queued entries ready to consume without advancing `head`.
    [[nodiscard]]
    auto available() const noexcept -> ustl::Result<u32, RingErr> {
        if (!valid_shape()) {
            return ustl::err(RingErr::CorruptedRing);
        }
        auto const head = m_control.head.load(std::memory_order_relaxed);
        auto const tail = m_control.tail.load(std::memory_order_acquire);
        auto const count = tail - head;
        if (count > m_control.capacity) {
            return ustl::err(RingErr::CorruptedRing);
        }
        return ustl::ok(count);
    }

    /// Copies the entry at `head + offset` onto the caller's stack for TOCTOU-free inspection.
    [[nodiscard]]
    auto peek_at(u32 const offset) const noexcept -> Entry {
        auto const head = m_control.head.load(std::memory_order_relaxed);
        return m_entries[(head + offset) & m_mask];
    }

    /// Advances `head` across |count| already-accepted entries with `release` ordering.
    auto advance_head(u32 const count) noexcept -> void {
        if (count == 0u) {
            return;
        }
        auto const head = m_control.head.load(std::memory_order_relaxed);
        m_control.head.store(head + count, std::memory_order_release);
    }

    /// Pushes |entry| into the ring if space is available.
    [[nodiscard]]
    auto try_push(Entry const &entry) noexcept -> ustl::Result<void, RingErr> {
        if (!valid_shape()) {
            return ustl::err(RingErr::CorruptedRing);
        }
        auto const head = m_control.head.load(std::memory_order_acquire);
        auto const tail = m_control.tail.load(std::memory_order_relaxed);
        auto const used = tail - head;
        if (used > m_control.capacity) {
            return ustl::err(RingErr::CorruptedRing);
        }
        if (used == m_control.capacity) {
            m_control.dropped.fetch_add(1u, std::memory_order_relaxed);
            return ustl::err(RingErr::RingFull);
        }
        m_entries[tail & m_mask] = entry;
        m_control.tail.store(tail + 1u, std::memory_order_release);
        return ustl::ok();
    }

    /// Drains up to |budget| entries, copying each onto the stack before invoking |consume|.
    template <typename Fn>
    [[nodiscard]]
    auto drain(usize const budget, Fn &&consume) noexcept -> ustl::Result<usize, RingErr> {
        auto const avail = available();
        if (!avail.has_value()) {
            return ustl::err(avail.error());
        }
        auto const take = *avail < budget ? static_cast<usize>(*avail) : budget;
        for (usize i = 0; i < take; ++i) {
            Entry const local_copy = peek_at(static_cast<u32>(i));
            consume(local_copy);
        }
        advance_head(static_cast<u32>(take));
        return ustl::ok(take);
    }

  private:
    RingControl &m_control;
    std::span<Entry> m_entries;
    u32 m_mask;
};

/// Compile-time-sized shared-memory layout holding one EventRing's submission and completion rings.
///
/// Byte-for-byte identical to `DynamicRingView` for every power-of-two `Capacity`:
/// - `[0, 256)`: `sq_ctrl`
/// - `[256, 512)`: `cq_ctrl`
/// - `[512, 512 + Capacity * 64)`: `sq_entries`
/// - `[512 + Capacity * 64, 512 + Capacity * 128)`: `cq_entries`
template <usize Capacity = EVENT_RING_CAPACITY>
struct alignas(64) SharedRingPage {
    static_assert(Capacity > 0 && (Capacity & (Capacity - 1u)) == 0u);

    RingControl sq_ctrl{.capacity = static_cast<u32>(Capacity)};
    RingControl cq_ctrl{.capacity = static_cast<u32>(Capacity)};
    std::array<SubmissionEntry, Capacity> sq_entries{};
    std::array<CompletionEntry, Capacity> cq_entries{};

    /// Resets submission and completion ring indices to empty.
    auto reset() noexcept -> void {
        sq_ctrl.capacity = static_cast<u32>(Capacity);
        sq_ctrl.flags = 0;
        sq_ctrl.head.store(0u, std::memory_order_relaxed);
        sq_ctrl.tail.store(0u, std::memory_order_relaxed);
        sq_ctrl.dropped.store(0u, std::memory_order_relaxed);

        cq_ctrl.capacity = static_cast<u32>(Capacity);
        cq_ctrl.flags = 0;
        cq_ctrl.head.store(0u, std::memory_order_relaxed);
        cq_ctrl.tail.store(0u, std::memory_order_relaxed);
        cq_ctrl.dropped.store(0u, std::memory_order_relaxed);
    }
};
static_assert(sizeof(SharedRingPage<16>) == 2560);

/// Runtime-capacity shared-memory view over a contiguous mapped EventRing buffer (`16..256`
/// entries), sharing the exact binary layout of `SharedRingPage<Capacity>`.
class DynamicRingView final {
  public:
    static constexpr usize SQ_CTRL_OFFSET = 0;
    static constexpr usize CQ_CTRL_OFFSET = sizeof(RingControl);
    static constexpr usize ENTRIES_OFFSET = 2u * sizeof(RingControl);

    constexpr DynamicRingView() = default;

    DynamicRingView(void *const base, u32 const capacity) noexcept
        : m_base(static_cast<std::byte *>(base)), m_capacity(capacity) {}

    /// Reports whether the view points to a non-null buffer with a power-of-two capacity.
    [[nodiscard]]
    constexpr auto valid() const noexcept -> bool {
        return m_base != nullptr && m_capacity > 0u && (m_capacity & (m_capacity - 1u)) == 0u;
    }

    /// Returns the number of slots in each of the submission and completion rings.
    [[nodiscard]]
    constexpr auto capacity() const noexcept -> u32 {
        return m_capacity;
    }

    /// Returns the submission ring control block.
    [[nodiscard]]
    auto sq_ctrl() const noexcept -> RingControl & {
        return *reinterpret_cast<RingControl *>(m_base + SQ_CTRL_OFFSET);
    }

    /// Returns the completion ring control block.
    [[nodiscard]]
    auto cq_ctrl() const noexcept -> RingControl & {
        return *reinterpret_cast<RingControl *>(m_base + CQ_CTRL_OFFSET);
    }

    /// Returns the submission descriptor array.
    [[nodiscard]]
    auto sq_entries() const noexcept -> std::span<SubmissionEntry> {
        auto *const ptr = reinterpret_cast<SubmissionEntry *>(m_base + ENTRIES_OFFSET);
        return std::span<SubmissionEntry>{ptr, m_capacity};
    }

    /// Returns the completion descriptor array.
    [[nodiscard]]
    auto cq_entries() const noexcept -> std::span<CompletionEntry> {
        auto *const ptr = reinterpret_cast<CompletionEntry *>(
            m_base + ENTRIES_OFFSET + static_cast<usize>(m_capacity) * sizeof(SubmissionEntry));
        return std::span<CompletionEntry>{ptr, m_capacity};
    }

    /// Returns an `SpscRingView` over the submission queue.
    [[nodiscard]]
    auto sq_view() const noexcept -> SpscRingView<SubmissionEntry> {
        return SpscRingView<SubmissionEntry>{sq_ctrl(), sq_entries()};
    }

    /// Returns an `SpscRingView` over the completion queue.
    [[nodiscard]]
    auto cq_view() const noexcept -> SpscRingView<CompletionEntry> {
        return SpscRingView<CompletionEntry>{cq_ctrl(), cq_entries()};
    }

    /// Initializes both ring control blocks and zeroes all submission and completion descriptors.
    auto reset() const noexcept -> void {
        auto &sq = sq_ctrl();
        sq.capacity = m_capacity;
        sq.flags = 0;
        sq.head.store(0u, std::memory_order_relaxed);
        sq.tail.store(0u, std::memory_order_relaxed);
        sq.dropped.store(0u, std::memory_order_relaxed);

        auto &cq = cq_ctrl();
        cq.capacity = m_capacity;
        cq.flags = 0;
        cq.head.store(0u, std::memory_order_relaxed);
        cq.tail.store(0u, std::memory_order_relaxed);
        cq.dropped.store(0u, std::memory_order_relaxed);

        auto const sq_span = sq_entries();
        for (auto &e: sq_span) {
            e = SubmissionEntry{};
        }
        auto const cq_span = cq_entries();
        for (auto &e: cq_span) {
            e = CompletionEntry{};
        }
    }

  private:
    std::byte *m_base = nullptr;
    u32 m_capacity = 0;
};
static_assert(offsetof(SharedRingPage<16>, sq_ctrl) == DynamicRingView::SQ_CTRL_OFFSET);
static_assert(offsetof(SharedRingPage<16>, cq_ctrl) == DynamicRingView::CQ_CTRL_OFFSET);
static_assert(offsetof(SharedRingPage<16>, sq_entries) == DynamicRingView::ENTRIES_OFFSET);

// Generated vDSO entry declarations from //system/public/ours/syscalls/event_ring.gni.
#include <ours/vdso_decls/event_ring.inc>

/// Convenience overload for `event_ring_enter` waiting without a timeout (`INSTANT_INFINITE`).
///
/// Returns:
/// - The status returned by `event_ring_enter(..., INSTANT_INFINITE, ...)`.
inline auto event_ring_enter(Uandle const ring, u32 const max_submit,
                             EventRingEnterOptions const options, u32 *const submitted_out,
                             u32 *const cq_ready_out) -> Status {
    return event_ring_enter(ring, max_submit, options, INSTANT_INFINITE, submitted_out,
                            cq_ready_out);
}

/// Direct-mapped view of an `EventRing` (`16..256` entries) paired with its handle.
///
/// Exposes intent-level submission helpers for interrupts, timers, and logical endpoints alongside
/// low-level `push_sq` / `drain_cq` access and the `submit` / `drain_completions` adapter methods
/// expected by `svc_coro::CoroServiceHost`.
class EventRingView final {
  public:
    constexpr EventRingView() = default;

    EventRingView(void *const base, u32 const capacity, Uandle const ring_handle) noexcept
        : m_view(base, capacity), m_handle(ring_handle) {}

    template <usize Capacity>
    EventRingView(SharedRingPage<Capacity> &page, Uandle const ring_handle) noexcept
        : m_view(&page, static_cast<u32>(Capacity)), m_handle(ring_handle) {}

    /// Reports whether both the mapped buffer view and ring handle are valid.
    [[nodiscard]]
    constexpr auto valid() const noexcept -> bool {
        return m_view.valid() && m_handle != Uandle::Invalid;
    }

    /// Returns the `EventRing` handle associated with this mapping.
    [[nodiscard]]
    constexpr auto handle() const noexcept -> Uandle {
        return m_handle;
    }

    /// Returns the capacity of each submission and completion queue.
    [[nodiscard]]
    constexpr auto capacity() const noexcept -> u32 {
        return m_view.capacity();
    }

    /// Returns the underlying `DynamicRingView`.
    [[nodiscard]]
    constexpr auto view() const noexcept -> DynamicRingView {
        return m_view;
    }

    /// Enqueues a submission descriptor onto this ring's submission queue.
    [[nodiscard]]
    auto push_sq(SubmissionEntry const &sqe) noexcept -> ustl::Result<void, RingErr> {
        return m_view.sq_view().try_push(sqe);
    }

    /// Enqueues an `InterruptOp::Bind` targeting this ring.
    [[nodiscard]]
    auto bind_interrupt(Uandle const irq, u64 const key, u32 const line_options = 0,
                        u32 const correlation_id = 0) noexcept -> ustl::Result<void, RingErr> {
        return push_sq(
            SubmissionEntry::make_interrupt_bind(irq, m_handle, key, line_options, correlation_id));
    }

    /// Enqueues an `InterruptOp::Ack` for |irq|.
    [[nodiscard]]
    auto ack_interrupt(Uandle const irq, u32 const correlation_id = 0) noexcept
        -> ustl::Result<void, RingErr> {
        return push_sq(SubmissionEntry::make_interrupt_ack(irq, correlation_id));
    }

    /// Enqueues an `InterruptOp::Unbind` for |irq|.
    [[nodiscard]]
    auto unbind_interrupt(Uandle const irq, u32 const correlation_id = 0) noexcept
        -> ustl::Result<void, RingErr> {
        return push_sq(SubmissionEntry::make_interrupt_unbind(irq, correlation_id));
    }

    /// Enqueues an `InterruptOp::Trigger` for virtual |irq| with |timestamp|.
    [[nodiscard]]
    auto trigger_interrupt(Uandle const irq, u64 const timestamp,
                           u32 const correlation_id = 0) noexcept -> ustl::Result<void, RingErr> {
        return push_sq(SubmissionEntry::make_interrupt_trigger(irq, timestamp, correlation_id));
    }

    /// Enqueues a `TimerOp::ArmAbsolute` targeting this ring.
    [[nodiscard]]
    auto arm_timer(Uandle const timer, u64 const key, Instant const deadline,
                   u32 const correlation_id = 0) noexcept -> ustl::Result<void, RingErr> {
        return push_sq(
            SubmissionEntry::make_timer_arm(timer, m_handle, key, deadline, correlation_id));
    }

    /// Enqueues a `TimerOp::Cancel` for |timer|.
    [[nodiscard]]
    auto cancel_timer(Uandle const timer, u32 const correlation_id = 0) noexcept
        -> ustl::Result<void, RingErr> {
        return push_sq(SubmissionEntry::make_timer_cancel(timer, correlation_id));
    }

    /// Enqueues an `EndpointOp::AttachRing` attaching this ring to |endpoint|.
    [[nodiscard]]
    auto attach_endpoint(Uandle const endpoint, u32 const correlation_id = 0) noexcept
        -> ustl::Result<void, RingErr> {
        return push_sq(SubmissionEntry::make_endpoint_attach(endpoint, m_handle, correlation_id));
    }

    /// Enqueues an `EndpointOp::DetachRing` detaching this ring from |endpoint|.
    [[nodiscard]]
    auto detach_endpoint(Uandle const endpoint, u32 const correlation_id = 0) noexcept
        -> ustl::Result<void, RingErr> {
        return push_sq(SubmissionEntry::make_endpoint_detach(endpoint, m_handle, correlation_id));
    }

    /// Enqueues a two-way inline RPC targeting |target| with replies routed back to this ring.
    template <InlinePayload T>
    [[nodiscard]]
    auto send(Uandle const target, u64 const ordinal, u32 const correlation_id,
              T const &value) noexcept -> ustl::Result<void, RingErr> {
        return push_sq(
            SubmissionEntry::make_send(target, m_handle, ordinal, correlation_id, value));
    }

    /// Enqueues a one-way inline message targeting |target|.
    template <InlinePayload T>
    [[nodiscard]]
    auto send_one_way(Uandle const target, u64 const ordinal, u32 const correlation_id,
                      T const &value) noexcept -> ustl::Result<void, RingErr> {
        return push_sq(SubmissionEntry::make_one_way(target, ordinal, correlation_id, value));
    }

    /// Enqueues an inline RPC reply matching |request|'s reply handle, ordinal, and correlation ID.
    template <InlinePayload T>
    [[nodiscard]]
    auto reply(CompletionEntry const &request, T const &value) noexcept
        -> ustl::Result<void, RingErr> {
        return push_sq(SubmissionEntry::make_reply(request.reply, request.ordinal,
                                                   request.correlation_id, value));
    }

    /// Submits pending submission entries and optionally waits for send credits or completions.
    ///
    /// Returns:
    /// - The status returned by `event_ring_enter`.
    [[nodiscard]]
    auto enter(EventRingEnterOptions const options = EventRingEnterOptions::None,
               Instant const deadline = INSTANT_INFINITE, u32 *const submitted_out = nullptr,
               u32 *const cq_ready_out = nullptr) const -> Status {
        u32 submitted = 0;
        u32 cq_ready = 0;
        return event_ring_enter(m_handle, m_view.capacity(), options, deadline,
                                submitted_out != nullptr ? submitted_out : &submitted,
                                cq_ready_out != nullptr ? cq_ready_out : &cq_ready);
    }

    /// Submits all pending submission entries without blocking.
    ///
    /// Returns:
    /// - The status returned by `event_ring_enter`.
    [[nodiscard]]
    auto flush(u32 *const submitted_out = nullptr) const -> Status {
        return enter(EventRingEnterOptions::None, INSTANT_INFINITE, submitted_out, nullptr);
    }

    /// Submits all pending submission entries and waits until a completion arrives or |deadline|
    /// expires.
    ///
    /// Returns:
    /// - The status returned by `event_ring_enter`.
    [[nodiscard]]
    auto wait(Instant const deadline = INSTANT_INFINITE, u32 *const submitted_out = nullptr,
              u32 *const cq_ready_out = nullptr) const -> Status {
        return enter(EventRingEnterOptions::Wait, deadline, submitted_out, cq_ready_out);
    }

    /// Adapter conforming to `svc_coro::CoroServiceHost::pump_protocol`.
    template <typename Sb, typename Ep>
    [[nodiscard]]
    auto submit(Sb const /*unused*/, Ep const /*unused*/, SubmissionEntry const &sqe) noexcept
        -> ustl::Result<void, RingErr> {
        return push_sq(sqe);
    }

    /// Drains up to |budget| completion entries from this ring's completion queue.
    template <typename Fn>
    [[nodiscard]]
    auto drain_cq(usize const budget, Fn &&consume) noexcept -> ustl::Result<usize, RingErr> {
        return m_view.cq_view().drain(budget, std::forward<Fn>(consume));
    }

    /// Drains all currently ready completion entries from this ring's completion queue.
    template <typename Fn>
    [[nodiscard]]
    auto drain_cq(Fn &&consume) noexcept -> ustl::Result<usize, RingErr> {
        return drain_cq(m_view.capacity(), std::forward<Fn>(consume));
    }

    /// Adapter conforming to `svc_coro::CoroServiceHost::pump_protocol`.
    template <typename Ep, typename Fn>
    [[nodiscard]]
    auto drain_completions(Ep const /*unused*/, usize const budget, Fn &&consume) noexcept
        -> ustl::Result<usize, RingErr> {
        return drain_cq(budget, std::forward<Fn>(consume));
    }

  private:
    DynamicRingView m_view{};
    Uandle m_handle = Uandle::Invalid;
};
} // namespace ours

#endif // #ifndef OURS_EVENT_RING_HPP
