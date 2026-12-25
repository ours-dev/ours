/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_ROUTER_HPP
#define EVENT_RING_ROUTER_HPP 1

#include <ours/event_ring.hpp>
#include <ours/rights.hpp>
#include <ours/types.hpp>

#include <array>
#include <expected>
#include <utility>

#include <cstring>

#include <ecs_cap/capability.hpp>
#include <ecs_cap/entity_id.hpp>
#include <ecs_cap/quota_pool.hpp>
#include <ecs_cap/soa_pool.hpp>

namespace event_ring {
struct SandboxTag {};
struct EventRingTag {};
struct ServiceEndpointTag {};
struct ReplyRouteTag {};

using SandboxId = ecs_cap::EntityId<SandboxTag>;
using EventRingId = ecs_cap::EntityId<EventRingTag>;
using ServiceEndpointId = ecs_cap::EntityId<ServiceEndpointTag>;
/// One-shot generational reply route minted when routing a two-way Send request. |index| holds the
/// reply-bearing worker ring above its low 6 bits and the per-ring reply slot (`0..63`) in them, so
/// reply resolution touches only the replying ring.
using ReplyRouteId = ecs_cap::EntityId<ReplyRouteTag>;

struct RingEndpointHandle {
    EventRingId ring_id{};
    ours::Uandle handle = ours::Uandle::Invalid;
};

struct LogicalEndpointHandle {
    ServiceEndpointId endpoint_id{};
    ours::Uandle handle = ours::Uandle::Invalid;
};

/// Host-side specification router multiplexing badged RPCs, logical multi-worker Endpoints,
/// unified in-band `ours::HandleTransferDesc` delegations, atomic `ours::SQE_FLAG_CHAIN` transactions,
/// zero-copy `ours::FrameSliceDesc` slices, one-shot reply handles, hardware IRQs, timers, signals,
/// and quota revocation notices onto EventRings using pure `ours::Uandle` and `ours::Rights`.
template <usize MaxSandboxes = 16, usize MaxRings = 32, usize MaxReplies = 64,
          usize RingCapacity = 16, usize MaxEndpoints = 16>
class RingRouter final {
    static_assert((RingCapacity & (RingCapacity - 1u)) == 0u);

    static constexpr usize MAX_WORKERS_PER_ENDPOINT = 8;

    static constexpr u32 TAG_MASK = 0x3u;
    static constexpr u32 TAG_CAP = 0x1u;
    static constexpr u32 TAG_REPLY = 0x2u;
    static constexpr u32 GEN_MASK = 0x7'FFFFu;

    struct SandboxMeta {
        ecs_cap::QuotaId quota{};
    };

    /// Compact hot column in the EventRing SoA pool; large shared-memory ring pages live separately
    /// in |m_ring_pages| indexed by `ring_id.index` so pool scans stay cache-dense.
    struct RingMeta {
        SandboxId owner{};
        u32 reserved_async_slots = 0;
    };

    struct EndpointMeta {
        SandboxId owner{};
        std::array<EventRingId, MAX_WORKERS_PER_ENDPOINT> workers{};
        u32 worker_count = 0;
        u32 rr_cursor = 0;
    };

    using RingPages = ours::SharedRingPage<RingCapacity>;

    struct ReplyRoute {
        EventRingId server_ring{};
        EventRingId client_reply_ring{};
        u64 client_badge = 0;
        u32 correlation_id = 0;
    };

  public:
    constexpr RingRouter() = default;

    RingRouter(RingRouter const &) = delete;
    auto operator=(RingRouter const &) -> RingRouter & = delete;

    [[nodiscard]]
    static constexpr auto slot_to_uandle(ecs_cap::CapSlotId const slot) noexcept -> ours::Uandle {
        if (!slot.alive() || slot.index >= 4096u) {
            return ours::Uandle::Invalid;
        }
        auto const gen_half = (slot.generation & GEN_MASK) >> 1u;
        return static_cast<ours::Uandle>(TAG_CAP | ((slot.index & 0xFFFu) << 2u) |
                                         (gen_half << 14u));
    }

    [[nodiscard]]
    static constexpr auto uandle_to_slot(ours::Uandle const h) noexcept -> ecs_cap::CapSlotId {
        auto const raw = std::to_underlying(h);
        if ((raw & TAG_MASK) != TAG_CAP) {
            return ecs_cap::CapSlotId{};
        }
        return ecs_cap::CapSlotId{
            .index = (raw >> 2u) & 0xFFFu,
            .generation = ((raw >> 14u) << 1u) | 1u,
        };
    }

    [[nodiscard]]
    static constexpr auto reply_to_uandle(ReplyRouteId const id) noexcept -> ours::Uandle {
        if (!id.alive() || id.index >= 4096u) {
            return ours::Uandle::Invalid;
        }
        auto const gen_half = (id.generation & GEN_MASK) >> 1u;
        return static_cast<ours::Uandle>(TAG_REPLY | ((id.index & 0xFFFu) << 2u) |
                                         (gen_half << 14u));
    }

    [[nodiscard]]
    static constexpr auto uandle_to_reply(ours::Uandle const h) noexcept -> ReplyRouteId {
        auto const raw = std::to_underlying(h);
        if ((raw & TAG_MASK) != TAG_REPLY) {
            return ReplyRouteId{};
        }
        return ReplyRouteId{
            .index = (raw >> 2u) & 0xFFFu,
            .generation = ((raw >> 14u) << 1u) | 1u,
        };
    }

    [[nodiscard]]
    static constexpr auto user_rights_to_ecs(ecs_cap::PrimitiveKind const kind,
                                             ours::Rights const rights) noexcept
        -> ecs_cap::Rights {
        constexpr auto ALL_ECS =
            ecs_cap::Rights::Read | ecs_cap::Rights::Write | ecs_cap::Rights::Execute |
            ecs_cap::Rights::Send | ecs_cap::Rights::Receive | ecs_cap::Rights::Grant |
            ecs_cap::Rights::Mint | ecs_cap::Rights::Manage | ecs_cap::Rights::Duplicate;
        constexpr auto FRAME_MASK = ecs_cap::Rights::Read | ecs_cap::Rights::Write |
                                    ecs_cap::Rights::Execute | ecs_cap::Rights::Grant |
                                    ecs_cap::Rights::Manage | ecs_cap::Rights::Duplicate;
        constexpr auto IPC_MASK = ecs_cap::Rights::Send | ecs_cap::Rights::Receive |
                                  ecs_cap::Rights::Grant | ecs_cap::Rights::Mint |
                                  ecs_cap::Rights::Manage | ecs_cap::Rights::Duplicate;

        ecs_cap::Rights mapped = ecs_cap::Rights::None;
        if (rights == ours::Rights::SameRights) {
            mapped = ALL_ECS;
        } else {
            if (!!(rights & ours::Rights::Read)) {
                mapped = mapped | ecs_cap::Rights::Read | ecs_cap::Rights::Receive;
            }
            if (!!(rights & ours::Rights::Write)) {
                mapped = mapped | ecs_cap::Rights::Write | ecs_cap::Rights::Send;
            }
            if (!!(rights & ours::Rights::Execute)) {
                mapped = mapped | ecs_cap::Rights::Execute;
            }
            if (!!(rights & ours::Rights::Transfer)) {
                mapped = mapped | ecs_cap::Rights::Grant;
            }
            if (!!(rights & ours::Rights::Duplicate)) {
                mapped = mapped | ecs_cap::Rights::Duplicate;
            }
            if (!!(rights & ours::Rights::Destroy)) {
                mapped = mapped | ecs_cap::Rights::Manage;
            }
            if (!!(rights & ours::Rights::Mint)) {
                mapped = mapped | ecs_cap::Rights::Mint;
            }
        }
        return kind == ecs_cap::PrimitiveKind::FrameObject ? (mapped & FRAME_MASK)
                                                           : (mapped & IPC_MASK);
    }

    [[nodiscard]]
    static constexpr auto ecs_to_user_rights(ecs_cap::Rights const rights) noexcept
        -> ours::Rights {
        ours::Rights out = ours::Rights::None;
        if (ecs_cap::has_all(rights, ecs_cap::Rights::Read) ||
            ecs_cap::has_all(rights, ecs_cap::Rights::Receive)) {
            out |= ours::Rights::Read;
        }
        if (ecs_cap::has_all(rights, ecs_cap::Rights::Write) ||
            ecs_cap::has_all(rights, ecs_cap::Rights::Send)) {
            out |= ours::Rights::Write;
        }
        if (ecs_cap::has_all(rights, ecs_cap::Rights::Execute)) {
            out |= ours::Rights::Execute;
        }
        if (ecs_cap::has_all(rights, ecs_cap::Rights::Grant)) {
            out |= ours::Rights::Transfer;
        }
        if (ecs_cap::has_all(rights, ecs_cap::Rights::Duplicate)) {
            out |= ours::Rights::Duplicate;
        }
        if (ecs_cap::has_all(rights, ecs_cap::Rights::Manage)) {
            out |= ours::Rights::Destroy;
        }
        if (ecs_cap::has_all(rights, ecs_cap::Rights::Mint)) {
            out |= ours::Rights::Mint;
        }
        return out;
    }

    [[nodiscard]]
    auto quotas() noexcept -> ecs_cap::QuotaLedger<MaxSandboxes * 4> & {
        return m_quotas;
    }

    [[nodiscard]]
    auto create_sandbox(ecs_cap::QuotaId const quota) noexcept
        -> std::expected<SandboxId, ecs_cap::Err> {
        return m_sandboxes.allocate(m_quotas, quota, SandboxMeta{.quota = quota});
    }

    [[nodiscard]]
    auto cap_table(SandboxId const sb) noexcept -> ecs_cap::CapTable<64> * {
        if (!m_sandboxes.template column<SandboxMeta>(sb).has_value()) {
            return nullptr;
        }
        return &m_cap_tables[sb.index];
    }

    [[nodiscard]]
    auto insert_cap(SandboxId const sb, ecs_cap::Capability const &cap) noexcept
        -> std::expected<ours::Uandle, ours::RingErr> {
        auto *const table = cap_table(sb);
        if (table == nullptr) {
            return std::unexpected(ours::RingErr::InvalidSandbox);
        }
        auto const slot = table->insert(cap);
        if (!slot.has_value()) {
            return std::unexpected(ours::RingErr::CapError);
        }
        return slot_to_uandle(*slot);
    }

    [[nodiscard]]
    auto resolve_cap(SandboxId const sb, ours::Uandle const h,
                     ecs_cap::Rights const required = ecs_cap::Rights::None) noexcept
        -> std::expected<ecs_cap::Capability, ecs_cap::Err> {
        auto *const table = cap_table(sb);
        if (table == nullptr) {
            return std::unexpected(ecs_cap::Err::InvalidId);
        }
        return table->resolve(uandle_to_slot(h), required);
    }

    /// Allocates an EventRing owned by |sb| and installs full default authority into |sb|'s table.
    [[nodiscard]]
    auto create_ring(SandboxId const sb) noexcept
        -> std::expected<RingEndpointHandle, ours::RingErr> {
        auto const meta = m_sandboxes.template column<SandboxMeta>(sb);
        if (!meta.has_value()) {
            return std::unexpected(ours::RingErr::InvalidSandbox);
        }
        auto const quota = (*meta)->quota;
        auto const ring_id = m_rings.allocate(m_quotas, quota, RingMeta{.owner = sb});
        if (!ring_id.has_value()) {
            return std::unexpected(ours::RingErr::CapError);
        }
        m_ring_pages[ring_id->index].reset();

        auto const cap = ecs_cap::Capability::make(
            ecs_cap::PrimitiveKind::EventRing,
            ecs_cap::Rights::Receive | ecs_cap::Rights::Send | ecs_cap::Rights::Mint |
                ecs_cap::Rights::Grant | ecs_cap::Rights::Duplicate | ecs_cap::Rights::Manage,
            ring_id->index, ring_id->generation, quota);
        auto const slot = m_cap_tables[sb.index].insert(cap);
        if (!slot.has_value()) {
            auto _ = m_rings.destroy(m_quotas, *ring_id);
            return std::unexpected(ours::RingErr::CapError);
        }
        return RingEndpointHandle{.ring_id = *ring_id, .handle = slot_to_uandle(*slot)};
    }

    /// Allocates a decoupled logical Endpoint owned by |sb| and installs full default authority.
    [[nodiscard]]
    auto create_endpoint(SandboxId const sb) noexcept
        -> std::expected<LogicalEndpointHandle, ours::RingErr> {
        auto const meta = m_sandboxes.template column<SandboxMeta>(sb);
        if (!meta.has_value()) {
            return std::unexpected(ours::RingErr::InvalidSandbox);
        }
        auto const quota = (*meta)->quota;
        auto const ep_id = m_endpoints.allocate(m_quotas, quota, EndpointMeta{.owner = sb});
        if (!ep_id.has_value()) {
            return std::unexpected(ours::RingErr::CapError);
        }
        auto const cap = ecs_cap::Capability::make(
            ecs_cap::PrimitiveKind::Endpoint,
            ecs_cap::Rights::Receive | ecs_cap::Rights::Send | ecs_cap::Rights::Mint |
                ecs_cap::Rights::Grant | ecs_cap::Rights::Duplicate | ecs_cap::Rights::Manage,
            ep_id->index, ep_id->generation, quota);
        auto const slot = m_cap_tables[sb.index].insert(cap);
        if (!slot.has_value()) {
            auto _ = m_endpoints.destroy(m_quotas, *ep_id);
            return std::unexpected(ours::RingErr::CapError);
        }
        return LogicalEndpointHandle{.endpoint_id = *ep_id, .handle = slot_to_uandle(*slot)};
    }

    /// Reserves |slots| completion credits on |ring_id| exclusively for asynchronous Oneshot kernel
    /// sources (hardware interrupts, timers, and lifecycle signals) so user RPC floods cannot
    /// starve or drop asynchronous wakeups.
    [[nodiscard]]
    auto reserve_async_slots(EventRingId const ring_id, u32 const slots) noexcept
        -> std::expected<void, ours::RingErr> {
        auto const meta = m_rings.template column<RingMeta>(ring_id);
        if (!meta.has_value() || slots >= RingCapacity) {
            return std::unexpected(ours::RingErr::InvalidRing);
        }
        (*meta)->reserved_async_slots = slots;
        return {};
    }

    /// Mints a one-way badged write/send `Uandle` from |server_target| in |server_sb| and installs
    /// it into |client_sb|.
    [[nodiscard]]
    auto grant_badged_send(SandboxId const server_sb, ours::Uandle const server_target,
                           SandboxId const client_sb, u64 const client_badge) noexcept
        -> std::expected<ours::Uandle, ours::RingErr> {
        auto *const server_caps = cap_table(server_sb);
        auto *const client_caps = cap_table(client_sb);
        auto const client_meta = m_sandboxes.template column<SandboxMeta>(client_sb);
        if (server_caps == nullptr || client_caps == nullptr || !client_meta.has_value()) {
            return std::unexpected(ours::RingErr::InvalidSandbox);
        }
        auto const base = server_caps->resolve(uandle_to_slot(server_target),
                                               ecs_cap::Rights::Send | ecs_cap::Rights::Mint);
        if (!base.has_value()) {
            return std::unexpected(ours::RingErr::CapError);
        }
        auto badged = base->attenuate(ecs_cap::Rights::Send, client_badge);
        if (!badged.has_value()) {
            return std::unexpected(ours::RingErr::CapError);
        }
        badged->quota = (*client_meta)->quota;
        auto const installed = client_caps->insert(*badged);
        if (!installed.has_value()) {
            return std::unexpected(ours::RingErr::CapError);
        }
        return slot_to_uandle(*installed);
    }

    /// Enqueues a submission entry into |endpoint|'s user-writable submission ring.
    [[nodiscard]]
    auto submit(SandboxId const sb, RingEndpointHandle const endpoint,
                ours::SubmissionEntry const &sqe) noexcept -> std::expected<void, ours::RingErr> {
        auto const pages = resolve_owned_pages(sb, endpoint.ring_id);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        ours::SpscRingView<ours::SubmissionEntry> sq{(*pages)->sq_ctrl, (*pages)->sq_entries};
        return sq.try_push(sqe);
    }

    /// Commits up to |budget| descriptors from |endpoint|'s submission ring.
    ///
    /// - Preserves backpressured descriptors (`RingFull`) in-place at `sq_ctrl.head` so zero
    ///   valid submissions are silently dropped when a destination CQ is saturated.
    /// - Executes `ours::SQE_FLAG_CHAIN` runs as atomic all-or-nothing transactions.
    [[nodiscard]]
    auto flush_submissions(SandboxId const sb, RingEndpointHandle const endpoint,
                           usize const budget = RingCapacity) noexcept
        -> std::expected<usize, ours::RingErr> {
        auto const sender_meta = m_sandboxes.template column<SandboxMeta>(sb);
        auto const pages = resolve_owned_pages(sb, endpoint.ring_id);
        if (!sender_meta.has_value() || !pages.has_value()) {
            return std::unexpected(ours::RingErr::InvalidRing);
        }
        auto const sender_quota = (*sender_meta)->quota;
        auto &sender_caps = m_cap_tables[sb.index];

        ours::SpscRingView<ours::SubmissionEntry> sq{(*pages)->sq_ctrl, (*pages)->sq_entries};
        auto const avail_res = sq.available();
        if (!avail_res.has_value()) {
            return std::unexpected(avail_res.error());
        }
        auto const limit =
            *avail_res < budget ? static_cast<u32>(*avail_res) : static_cast<u32>(budget);

        u32 cursor = 0;
        usize delivered = 0;
        while (cursor < limit) {
            std::array<ours::SubmissionEntry, ours::MAX_CHAIN_LENGTH> chain{};
            usize chain_len = 0;
            bool incomplete_chain = false;
            bool malformed_chain = false;
            while (true) {
                if (cursor + static_cast<u32>(chain_len) >= *avail_res) {
                    incomplete_chain = true;
                    break;
                }
                if (chain_len >= ours::MAX_CHAIN_LENGTH) {
                    malformed_chain = true;
                    break;
                }
                auto const entry = sq.peek_at(cursor + static_cast<u32>(chain_len));
                chain[chain_len++] = entry;
                if ((entry.flags & ours::SQE_FLAG_CHAIN) == 0u) {
                    break;
                }
            }
            if (incomplete_chain) {
                break;
            }
            if (malformed_chain) {
                while (cursor < *avail_res) {
                    auto const skipped = sq.peek_at(cursor++);
                    if ((skipped.flags & ours::SQE_FLAG_CHAIN) == 0u) {
                        break;
                    }
                }
                continue;
            }
            if (cursor + static_cast<u32>(chain_len) > limit && cursor > 0u) {
                break;
            }

            auto const outcome =
                commit_chain(sb, sender_quota, sender_caps, endpoint.ring_id,
                             std::span<ours::SubmissionEntry const>{chain.data(), chain_len});
            if (outcome == RouteOutcome::Backpressured) {
                break;
            }
            cursor += static_cast<u32>(chain_len);
            if (outcome == RouteOutcome::Delivered) {
                delivered += chain_len;
            }
        }
        sq.advance_head(cursor);
        return delivered;
    }

    /// Drains up to |budget| completion entries from |endpoint|'s completion ring.
    template <typename Fn>
    [[nodiscard]]
    auto drain_completions(RingEndpointHandle const endpoint, usize const budget,
                           Fn &&consume) noexcept -> std::expected<usize, ours::RingErr> {
        auto const pages = resolve_pages(endpoint.ring_id);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        ours::SpscRingView<ours::CompletionEntry> cq{(*pages)->cq_ctrl, (*pages)->cq_entries};
        return cq.drain(budget, std::forward<Fn>(consume));
    }

    /// Delivers a hardware interrupt completion directly into |target_ring| (authorized to use
    /// reserved asynchronous Oneshot CQ slots).
    [[nodiscard]]
    auto post_irq(EventRingId const target_ring, u64 const irq_vector, u64 const timestamp) noexcept
        -> std::expected<void, ours::RingErr> {
        auto const pages = resolve_pages(target_ring);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        ours::CompletionEntry cqe{
            .kind = ours::CompletionKind::IrqFired,
            .mode = ours::PayloadMode::Inline,
            .inline_size = sizeof(u64),
            .status = 0,
            .correlation_id = 0,
            .sender_badge = irq_vector,
            .reply = ours::Uandle::Invalid,
            .ordinal = 0,
        };
        std::memcpy(cqe.payload.data(), &timestamp, sizeof(timestamp));
        ours::SpscRingView<ours::CompletionEntry> cq{(*pages)->cq_ctrl, (*pages)->cq_entries};
        return cq.try_push(cqe);
    }

    /// Delivers a monotonic timer expiration completion directly into |target_ring|.
    [[nodiscard]]
    auto post_timer(EventRingId const target_ring, u64 const timer_badge,
                    u64 const timestamp) noexcept -> std::expected<void, ours::RingErr> {
        auto const pages = resolve_pages(target_ring);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        ours::CompletionEntry cqe{
            .kind = ours::CompletionKind::TimerExpired,
            .mode = ours::PayloadMode::Inline,
            .inline_size = sizeof(u64),
            .status = 0,
            .correlation_id = 0,
            .sender_badge = timer_badge,
            .reply = ours::Uandle::Invalid,
            .ordinal = 0,
        };
        std::memcpy(cqe.payload.data(), &timestamp, sizeof(timestamp));
        ours::SpscRingView<ours::CompletionEntry> cq{(*pages)->cq_ctrl, (*pages)->cq_entries};
        return cq.try_push(cqe);
    }

    /// Delivers an observed object-signal completion directly into |target_ring|.
    [[nodiscard]]
    auto post_signal(EventRingId const target_ring, u64 const signal_badge,
                     ours::SignalObservedPayload const &obs) noexcept
        -> std::expected<void, ours::RingErr> {
        auto const pages = resolve_pages(target_ring);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        ours::CompletionEntry cqe{
            .kind = ours::CompletionKind::SignalObserved,
            .mode = ours::PayloadMode::Inline,
            .inline_size = sizeof(ours::SignalObservedPayload),
            .status = 0,
            .correlation_id = 0,
            .sender_badge = signal_badge,
            .reply = ours::Uandle::Invalid,
            .ordinal = 0,
        };
        std::memcpy(cqe.payload.data(), &obs, sizeof(obs));
        ours::SpscRingView<ours::CompletionEntry> cq{(*pages)->cq_ctrl, (*pages)->cq_entries};
        return cq.try_push(cqe);
    }

    /// Revokes |quota|, sweeps all derived capabilities, rings, and pending one-shot reply handles,
    /// and posts a BadgeRevoked event onto |server_ring|.
    [[nodiscard]]
    auto revoke_quota_and_notify(ecs_cap::QuotaId const quota, EventRingId const server_ring,
                                 u64 const revoked_badge) noexcept
        -> std::expected<void, ours::RingErr> {
        if (!m_quotas.revoke(quota).has_value()) {
            return std::unexpected(ours::RingErr::CapError);
        }
        for (auto &table: m_cap_tables) {
            table.sweep_revoked(m_quotas);
        }
        m_replies.sweep_revoked(m_quotas);
        m_rings.sweep_revoked(m_quotas);
        m_endpoints.sweep_revoked(m_quotas);
        m_sandboxes.sweep_revoked(m_quotas);
        auto _ = m_quotas.reclaim_inactive();

        auto const pages = resolve_pages(server_ring);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        ours::CompletionEntry const notice{
            .kind = ours::CompletionKind::BadgeRevoked,
            .mode = ours::PayloadMode::Inline,
            .inline_size = 0,
            .status = 0,
            .correlation_id = 0,
            .sender_badge = revoked_badge,
            .reply = ours::Uandle::Invalid,
            .ordinal = 0,
        };
        ours::SpscRingView<ours::CompletionEntry> cq{(*pages)->cq_ctrl, (*pages)->cq_entries};
        return cq.try_push(notice);
    }

  private:
    enum class RouteOutcome : u8 {
        Delivered = 0,
        Rejected = 1,
        Backpressured = 2,
    };

    struct DelegatedCapCleanup {
        SandboxId src_sb{};
        SandboxId dst_sb{};
        u8 count = 0;
        bool was_move = false;
        std::array<ecs_cap::CapSlotId, ours::HANDLE_XFER_MAX> installed_slots{};
        std::array<ecs_cap::Capability, ours::HANDLE_XFER_MAX> moved_caps{};
        ecs_cap::QuotaId minted_quota{};
    };

    struct PreparedStep {
        bool control_only = false;
        ours::SubmissionEntry control_sqe{};
        EventRingId dst_ring{};
        ours::CompletionEntry cqe{};
        ReplyRouteId minted_reply{};
        ReplyRouteId consumed_reply{};
        DelegatedCapCleanup cleanup{};
    };

    [[nodiscard]]
    auto resolve_pages(EventRingId const ring_id) noexcept
        -> std::expected<RingPages *, ours::RingErr> {
        if (!m_rings.template column<RingMeta>(ring_id).has_value()) {
            return std::unexpected(ours::RingErr::InvalidRing);
        }
        return &m_ring_pages[ring_id.index];
    }

    [[nodiscard]]
    auto resolve_owned_pages(SandboxId const sb, EventRingId const ring_id) noexcept
        -> std::expected<RingPages *, ours::RingErr> {
        auto const meta = m_rings.template column<RingMeta>(ring_id);
        if (!meta.has_value() || (*meta)->owner != sb) {
            return std::unexpected(ours::RingErr::InvalidRing);
        }
        return &m_ring_pages[ring_id.index];
    }

    [[nodiscard]]
    auto cq_unreserved_free(EventRingId const ring_id) noexcept -> u32 {
        auto const meta = m_rings.template column<RingMeta>(ring_id);
        if (!meta.has_value()) {
            return 0u;
        }
        auto &pages = m_ring_pages[ring_id.index];
        auto const head = pages.cq_ctrl.head.load(std::memory_order_acquire);
        auto const tail = pages.cq_ctrl.tail.load(std::memory_order_relaxed);
        auto const used = tail - head;
        if (used >= RingCapacity) {
            return 0u;
        }
        auto const total_free = static_cast<u32>(RingCapacity) - used;
        auto const reserved = (*meta)->reserved_async_slots;
        return total_free > reserved ? (total_free - reserved) : 0u;
    }

    auto rollback_delegated_cap(DelegatedCapCleanup const &cleanup) noexcept -> void {
        for (u8 i = 0; i < cleanup.count; ++i) {
            if (cleanup.installed_slots[i].alive()) {
                auto _ = m_cap_tables[cleanup.dst_sb.index].remove(cleanup.installed_slots[i]);
            }
            if (cleanup.was_move && cleanup.moved_caps[i].kind != ecs_cap::PrimitiveKind::None) {
                auto _ = m_cap_tables[cleanup.src_sb.index].insert(cleanup.moved_caps[i]);
            }
        }
        if (cleanup.minted_quota.alive()) {
            auto _ = m_quotas.revoke(cleanup.minted_quota);
            auto _ = m_quotas.reclaim_inactive();
        }
    }

    [[nodiscard]]
    auto prepare_delegated_payload(SandboxId const sender_sb, ecs_cap::CapTable<64> &sender_caps,
                                   SandboxId const dst_sb, ours::SubmissionEntry const &sqe,
                                   ours::CompletionEntry &cqe,
                                   DelegatedCapCleanup &cleanup) noexcept -> bool {
        if (sqe.mode == ours::PayloadMode::Inline) {
            return true;
        }

        if (sqe.mode == ours::PayloadMode::FrameSlice) {
            auto const slice = sqe.read_frame_slice();
            if (!slice.has_value()) {
                return false;
            }
            auto const required = (sender_sb == dst_sb)
                                      ? ecs_cap::Rights::Read
                                      : (ecs_cap::Rights::Read | ecs_cap::Rights::Grant);
            auto const src_frame = sender_caps.resolve(uandle_to_slot(slice->frame), required);
            if (!src_frame.has_value() || src_frame->kind != ecs_cap::PrimitiveKind::FrameObject ||
                !m_quotas.is_active(src_frame->quota)) {
                return false;
            }
            auto ro_frame = src_frame->attenuate(ecs_cap::Rights::Read, /*new_badge=*/0);
            if (!ro_frame.has_value()) {
                return false;
            }
            auto const installed = m_cap_tables[dst_sb.index].insert(*ro_frame);
            if (!installed.has_value()) {
                return false;
            }
            cleanup = DelegatedCapCleanup{
                .src_sb = sender_sb,
                .dst_sb = dst_sb,
                .count = 1,
                .was_move = false,
                .installed_slots = {*installed},
            };
            ours::FrameSliceDesc delivered = *slice;
            delivered.frame = slot_to_uandle(*installed);
            std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
            return true;
        }

        if (sqe.mode == ours::PayloadMode::HandleTransfer) {
            auto const xfer = sqe.read_handle_transfer();
            constexpr u8 KNOWN_FLAGS = ours::HANDLE_XFER_MINT_BADGE | ours::HANDLE_XFER_FRAME_SLICE;
            if (!xfer.has_value() || xfer->count == 0u || xfer->count > ours::HANDLE_XFER_MAX ||
                (xfer->flags & ~KNOWN_FLAGS) != 0u ||
                (xfer->op != ours::HandleTransferOp::Move &&
                 xfer->op != ours::HandleTransferOp::Duplicate)) {
                return false;
            }
            bool const is_move = (xfer->op == ours::HandleTransferOp::Move);
            bool const mint_badge = (xfer->flags & ours::HANDLE_XFER_MINT_BADGE) != 0u;
            bool const frame_slice = (xfer->flags & ours::HANDLE_XFER_FRAME_SLICE) != 0u;
            if (mint_badge &&
                (is_move || frame_slice || xfer->count != 1u || xfer->aux_badge == 0u)) {
                return false;
            }

            cleanup = DelegatedCapCleanup{
                .src_sb = sender_sb,
                .dst_sb = dst_sb,
                .count = 0,
                .was_move = is_move,
            };
            ours::HandleTransferDesc delivered = *xfer;

            for (u8 i = 0; i < xfer->count; ++i) {
                auto const src_slot = uandle_to_slot(xfer->handles[i]);
                auto required =
                    (sender_sb == dst_sb) ? ecs_cap::Rights::None : ecs_cap::Rights::Grant;
                if (!is_move && !mint_badge) {
                    required = required | ecs_cap::Rights::Duplicate;
                }
                auto const src_cap = sender_caps.resolve(src_slot, required);
                if (!src_cap.has_value() || !m_quotas.is_active(src_cap->quota)) {
                    rollback_delegated_cap(cleanup);
                    return false;
                }
                if (frame_slice && (src_cap->kind != ecs_cap::PrimitiveKind::FrameObject ||
                                    !ecs_cap::has_all(src_cap->rights, ecs_cap::Rights::Read))) {
                    rollback_delegated_cap(cleanup);
                    return false;
                }
                if (xfer->rights_mask != ours::Rights::SameRights) {
                    auto const held = ecs_to_user_rights(src_cap->rights);
                    if (!mint_badge &&
                        (std::to_underlying(xfer->rights_mask) & ~std::to_underlying(held)) != 0u) {
                        rollback_delegated_cap(cleanup);
                        return false;
                    }
                }
                auto const ecs_mask = user_rights_to_ecs(src_cap->kind, xfer->rights_mask);
                auto const new_badge = mint_badge ? xfer->aux_badge : u64{0};
                auto derived = src_cap->attenuate(ecs_mask, new_badge);
                if (!derived.has_value()) {
                    rollback_delegated_cap(cleanup);
                    return false;
                }

                if (is_move) {
                    auto const removed = sender_caps.remove(src_slot);
                    if (!removed.has_value()) {
                        rollback_delegated_cap(cleanup);
                        return false;
                    }
                    cleanup.moved_caps[i] = *removed;
                }

                if (new_badge != 0u) {
                    auto sub_q = m_quotas.derive(src_cap->quota, 16);
                    if (!sub_q.has_value()) {
                        auto _ = m_quotas.reclaim_inactive();
                        sub_q = m_quotas.derive(src_cap->quota, 16);
                        if (!sub_q.has_value()) {
                            cleanup.count = i + 1u;
                            rollback_delegated_cap(cleanup);
                            return false;
                        }
                    }
                    cleanup.minted_quota = *sub_q;
                    derived->quota = *sub_q;
                }

                auto const installed = m_cap_tables[dst_sb.index].insert(*derived);
                if (!installed.has_value()) {
                    cleanup.count = i + 1u;
                    rollback_delegated_cap(cleanup);
                    return false;
                }
                cleanup.installed_slots[i] = *installed;
                cleanup.count = i + 1u;
                delivered.handles[i] = slot_to_uandle(*installed);
                if (xfer->count == 1u) {
                    delivered.rights_mask = ecs_to_user_rights(derived->rights);
                }
            }
            std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
            return true;
        }

        return false;
    }

    [[nodiscard]]
    auto handle_endpoint_control(ecs_cap::CapTable<64> &sender_caps,
                                 ours::SubmissionEntry const &sqe) noexcept -> bool {
        auto const ep_cap = sender_caps.resolve(uandle_to_slot(sqe.target),
                                                ecs_cap::Rights::Manage | ecs_cap::Rights::Receive);
        if (!ep_cap.has_value() || ep_cap->kind != ecs_cap::PrimitiveKind::Endpoint ||
            !m_quotas.is_active(ep_cap->quota)) {
            return false;
        }
        ServiceEndpointId const ep_id{
            .index = ep_cap->entity_index,
            .generation = ep_cap->entity_generation,
        };
        auto const ep_meta = m_endpoints.template column<EndpointMeta>(ep_id);
        if (!ep_meta.has_value()) {
            return false;
        }
        auto const ring_cap =
            sender_caps.resolve(uandle_to_slot(sqe.aux), ecs_cap::Rights::Receive);
        if (!ring_cap.has_value() || ring_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
            !m_quotas.is_active(ring_cap->quota)) {
            return false;
        }
        EventRingId const worker_id{
            .index = ring_cap->entity_index,
            .generation = ring_cap->entity_generation,
        };
        if (!m_rings.template column<RingMeta>(worker_id).has_value()) {
            return false;
        }

        auto &meta = **ep_meta;
        if (sqe.ordinal == static_cast<u64>(ours::EndpointOp::AttachRing)) {
            for (u32 i = 0; i < meta.worker_count; ++i) {
                if (meta.workers[i] == worker_id) {
                    return true;
                }
            }
            if (meta.worker_count >= MAX_WORKERS_PER_ENDPOINT) {
                return false;
            }
            meta.workers[meta.worker_count++] = worker_id;
            return true;
        }
        if (sqe.ordinal == static_cast<u64>(ours::EndpointOp::DetachRing)) {
            for (u32 i = 0; i < meta.worker_count; ++i) {
                if (meta.workers[i] == worker_id) {
                    for (u32 j = i + 1u; j < meta.worker_count; ++j) {
                        meta.workers[j - 1u] = meta.workers[j];
                    }
                    meta.workers[--meta.worker_count] = {};
                    return true;
                }
            }
            return false;
        }
        return false;
    }

    [[nodiscard]]
    auto select_endpoint_worker(ServiceEndpointId const ep_id, u64 const badge) noexcept
        -> std::expected<EventRingId, RouteOutcome> {
        auto const ep_meta = m_endpoints.template column<EndpointMeta>(ep_id);
        if (!ep_meta.has_value()) {
            return std::unexpected(RouteOutcome::Rejected);
        }
        auto &meta = **ep_meta;
        if (meta.worker_count == 0u) {
            return std::unexpected(RouteOutcome::Backpressured);
        }
        if (meta.worker_count == 1u) {
            auto const single = meta.workers[0];
            if (!m_rings.template column<RingMeta>(single).has_value()) {
                meta.workers[0] = {};
                meta.worker_count = 0u;
                return std::unexpected(RouteOutcome::Backpressured);
            }
            return single;
        }
        u32 const start = badge != 0u
                              ? static_cast<u32>((badge ^ (badge >> 32u)) % meta.worker_count)
                              : (meta.rr_cursor++ % meta.worker_count);
        for (u32 off = 0; off < meta.worker_count; ++off) {
            auto const candidate = meta.workers[(start + off) % meta.worker_count];
            if (m_rings.template column<RingMeta>(candidate).has_value() &&
                cq_unreserved_free(candidate) > 0u) {
                return candidate;
            }
        }
        return std::unexpected(RouteOutcome::Backpressured);
    }

    [[nodiscard]]
    auto prepare_step(SandboxId const sender_sb, ecs_cap::QuotaId const sender_quota,
                      ecs_cap::CapTable<64> &sender_caps, EventRingId const source_ring,
                      ours::SubmissionEntry const &sqe,
                      std::span<PreparedStep const> const prior_steps, PreparedStep &out) noexcept
        -> RouteOutcome {
        auto const count_prior_to = [&](EventRingId const dst) noexcept -> u32 {
            u32 n = 0;
            for (auto const &p: prior_steps) {
                if (!p.control_only && p.dst_ring == dst) {
                    ++n;
                }
            }
            return n;
        };

        if (sqe.op == ours::SubmissionOp::Reply) {
            auto const token = uandle_to_reply(sqe.target);
            if (!token.alive()) {
                return RouteOutcome::Rejected;
            }
            for (auto const &p: prior_steps) {
                if (p.consumed_reply == token) {
                    return RouteOutcome::Rejected;
                }
            }
            auto const route = m_replies.template column<ReplyRoute>(token);
            if (!route.has_value() || (*route)->server_ring != source_ring) {
                return RouteOutcome::Rejected;
            }
            auto const dst_ring_id = (*route)->client_reply_ring;
            auto const corr = (*route)->correlation_id;
            auto const dst_meta = m_rings.template column<RingMeta>(dst_ring_id);
            if (!dst_meta.has_value()) {
                return RouteOutcome::Rejected;
            }
            if (cq_unreserved_free(dst_ring_id) <= count_prior_to(dst_ring_id)) {
                return RouteOutcome::Backpressured;
            }
            ours::CompletionEntry cqe{
                .kind = ours::CompletionKind::RpcResponse,
                .mode = sqe.mode,
                .inline_size = sqe.inline_size,
                .status = 0,
                .correlation_id = corr,
                .sender_badge = 0,
                .reply = ours::Uandle::Invalid,
                .ordinal = sqe.ordinal,
                .payload = sqe.payload,
            };
            DelegatedCapCleanup cleanup{};
            if (!prepare_delegated_payload(sender_sb, sender_caps, (*dst_meta)->owner, sqe, cqe,
                                           cleanup)) {
                return RouteOutcome::Rejected;
            }
            out = PreparedStep{
                .control_only = false,
                .dst_ring = dst_ring_id,
                .cqe = cqe,
                .consumed_reply = token,
                .cleanup = cleanup,
            };
            return RouteOutcome::Delivered;
        }

        if (sqe.op != ours::SubmissionOp::Send && sqe.op != ours::SubmissionOp::OneWay) {
            return RouteOutcome::Rejected;
        }

        if (sqe.op == ours::SubmissionOp::OneWay &&
            (sqe.ordinal == static_cast<u64>(ours::EndpointOp::AttachRing) ||
             sqe.ordinal == static_cast<u64>(ours::EndpointOp::DetachRing))) {
            auto const maybe_ep = sender_caps.resolve(
                uandle_to_slot(sqe.target), ecs_cap::Rights::Manage | ecs_cap::Rights::Receive);
            if (maybe_ep.has_value() && maybe_ep->kind == ecs_cap::PrimitiveKind::Endpoint) {
                out = PreparedStep{.control_only = true, .control_sqe = sqe};
                return RouteOutcome::Delivered;
            }
        }

        auto const target_cap =
            sender_caps.resolve(uandle_to_slot(sqe.target), ecs_cap::Rights::Send);
        if (!target_cap.has_value() || !m_quotas.is_active(target_cap->quota)) {
            return RouteOutcome::Rejected;
        }

        EventRingId dst_ring_id{};
        if (target_cap->kind == ecs_cap::PrimitiveKind::EventRing) {
            dst_ring_id = EventRingId{
                .index = target_cap->entity_index,
                .generation = target_cap->entity_generation,
            };
        } else if (target_cap->kind == ecs_cap::PrimitiveKind::Endpoint) {
            auto const chosen = select_endpoint_worker(
                ServiceEndpointId{
                    .index = target_cap->entity_index,
                    .generation = target_cap->entity_generation,
                },
                target_cap->badge);
            if (!chosen.has_value()) {
                return chosen.error();
            }
            dst_ring_id = *chosen;
        } else {
            return RouteOutcome::Rejected;
        }

        auto const dst_meta = m_rings.template column<RingMeta>(dst_ring_id);
        if (!dst_meta.has_value()) {
            return RouteOutcome::Rejected;
        }
        if (cq_unreserved_free(dst_ring_id) <= count_prior_to(dst_ring_id)) {
            return RouteOutcome::Backpressured;
        }

        ReplyRouteId minted_reply{};
        if (sqe.op == ours::SubmissionOp::Send) {
            auto const reply_cap =
                sender_caps.resolve(uandle_to_slot(sqe.aux), ecs_cap::Rights::Receive);
            if (!reply_cap.has_value() || reply_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
                !m_quotas.is_active(reply_cap->quota)) {
                return RouteOutcome::Rejected;
            }
            auto const reply_quota = (target_cap->badge != 0) ? target_cap->quota : sender_quota;
            auto const allocated =
                m_replies.allocate(m_quotas, reply_quota,
                                   ReplyRoute{
                                       .server_ring = dst_ring_id,
                                       .client_reply_ring =
                                           EventRingId{
                                               .index = reply_cap->entity_index,
                                               .generation = reply_cap->entity_generation,
                                           },
                                       .client_badge = target_cap->badge,
                                       .correlation_id = sqe.correlation_id,
                                   });
            if (!allocated.has_value()) {
                return RouteOutcome::Rejected;
            }
            minted_reply = *allocated;
        }

        ours::CompletionEntry cqe{
            .kind = sqe.op == ours::SubmissionOp::Send ? ours::CompletionKind::RpcRequest
                                                       : ours::CompletionKind::OneWayMessage,
            .mode = sqe.mode,
            .inline_size = sqe.inline_size,
            .status = 0,
            .correlation_id = sqe.correlation_id,
            .sender_badge = target_cap->badge,
            .reply = reply_to_uandle(minted_reply),
            .ordinal = sqe.ordinal,
            .payload = sqe.payload,
        };

        DelegatedCapCleanup cleanup{};
        if (!prepare_delegated_payload(sender_sb, sender_caps, (*dst_meta)->owner, sqe, cqe,
                                       cleanup)) {
            if (minted_reply.alive()) {
                auto _ = m_replies.destroy(m_quotas, minted_reply);
            }
            return RouteOutcome::Rejected;
        }

        out = PreparedStep{
            .control_only = false,
            .dst_ring = dst_ring_id,
            .cqe = cqe,
            .minted_reply = minted_reply,
            .cleanup = cleanup,
        };
        return RouteOutcome::Delivered;
    }

    [[nodiscard]]
    auto commit_chain(SandboxId const sender_sb, ecs_cap::QuotaId const sender_quota,
                      ecs_cap::CapTable<64> &sender_caps, EventRingId const source_ring,
                      std::span<ours::SubmissionEntry const> const chain) noexcept -> RouteOutcome {
        std::array<PreparedStep, ours::MAX_CHAIN_LENGTH> steps{};
        usize prepared = 0;
        for (usize i = 0; i < chain.size(); ++i) {
            auto const outcome =
                prepare_step(sender_sb, sender_quota, sender_caps, source_ring, chain[i],
                             std::span<PreparedStep const>{steps.data(), prepared}, steps[i]);
            if (outcome != RouteOutcome::Delivered) {
                for (usize rev = prepared; rev > 0; --rev) {
                    auto const &st = steps[rev - 1u];
                    rollback_delegated_cap(st.cleanup);
                    if (st.minted_reply.alive()) {
                        auto _ = m_replies.destroy(m_quotas, st.minted_reply);
                    }
                }
                return outcome;
            }
            ++prepared;
        }

        for (usize i = 0; i < prepared; ++i) {
            auto const &st = steps[i];
            if (st.control_only) {
                if (!handle_endpoint_control(sender_caps, st.control_sqe)) {
                    return RouteOutcome::Rejected;
                }
                continue;
            }
            auto &dst_pages = m_ring_pages[st.dst_ring.index];
            ours::SpscRingView<ours::CompletionEntry> cq{dst_pages.cq_ctrl, dst_pages.cq_entries};
            auto _ = cq.try_push(st.cqe);
            if (st.consumed_reply.alive()) {
                auto _ = m_replies.destroy(m_quotas, st.consumed_reply);
            }
        }
        return RouteOutcome::Delivered;
    }

    ecs_cap::QuotaLedger<MaxSandboxes * 4> m_quotas{};
    ecs_cap::SoaObjectPool<SandboxTag, MaxSandboxes, SandboxMeta> m_sandboxes{};
    std::array<ecs_cap::CapTable<64>, MaxSandboxes> m_cap_tables{};
    ecs_cap::SoaObjectPool<EventRingTag, MaxRings, RingMeta> m_rings{};
    ecs_cap::SoaObjectPool<ServiceEndpointTag, MaxEndpoints, EndpointMeta> m_endpoints{};
    std::array<RingPages, MaxRings> m_ring_pages{};
    ecs_cap::SoaObjectPool<ReplyRouteTag, MaxReplies, ReplyRoute> m_replies{};
};
} // namespace event_ring

#endif // #ifndef EVENT_RING_ROUTER_HPP
