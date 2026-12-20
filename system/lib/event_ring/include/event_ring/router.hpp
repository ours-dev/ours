/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_ROUTER_HPP
#define EVENT_RING_ROUTER_HPP 1

#include <ours/types.hpp>

#include <array>
#include <expected>

#include <cstring>

#include <ecs_cap/capability.hpp>
#include <ecs_cap/entity_id.hpp>
#include <ecs_cap/quota_pool.hpp>
#include <ecs_cap/soa_pool.hpp>
#include <event_ring/descriptor.hpp>
#include <event_ring/ring_buffer.hpp>

namespace event_ring {
struct SandboxTag {};
struct EventRingTag {};

using SandboxId = ecs_cap::EntityId<SandboxTag>;
using EventRingId = ecs_cap::EntityId<EventRingTag>;

struct RingEndpointHandle {
    EventRingId ring_id{};
    ecs_cap::CapSlotId cap_slot{};
};

/// Unified capability-checked event-ring router multiplexing badged RPCs, zero-copy FrameObject
/// slices, one-shot reply tokens, hardware IRQs, and quota revocation notices onto EventRings.
template <usize MaxSandboxes = 16, usize MaxRings = 32, usize MaxReplies = 64,
          usize RingCapacity = 16>
class RingRouter final {
    static_assert((RingCapacity & (RingCapacity - 1u)) == 0u);

    struct SandboxMeta {
        ecs_cap::QuotaId quota{};
    };

    /// Compact hot column in the EventRing SoA pool; large shared-memory ring pages live separately
    /// in |m_ring_pages| indexed by `ring_id.index` so pool scans stay cache-dense.
    struct RingMeta {
        SandboxId owner{};
    };

    struct RingPages {
        RingControl sq_ctrl{.capacity = static_cast<u32>(RingCapacity)};
        RingControl cq_ctrl{.capacity = static_cast<u32>(RingCapacity)};
        std::array<SubmissionEntry, RingCapacity> sq_entries{};
        std::array<CompletionEntry, RingCapacity> cq_entries{};

        auto reset() noexcept -> void {
            sq_ctrl.capacity = static_cast<u32>(RingCapacity);
            sq_ctrl.flags = 0;
            sq_ctrl.head.store(0u, std::memory_order_relaxed);
            sq_ctrl.tail.store(0u, std::memory_order_relaxed);
            sq_ctrl.dropped.store(0u, std::memory_order_relaxed);

            cq_ctrl.capacity = static_cast<u32>(RingCapacity);
            cq_ctrl.flags = 0;
            cq_ctrl.head.store(0u, std::memory_order_relaxed);
            cq_ctrl.tail.store(0u, std::memory_order_relaxed);
            cq_ctrl.dropped.store(0u, std::memory_order_relaxed);
        }
    };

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
    auto quotas() noexcept -> ecs_cap::QuotaLedger<MaxSandboxes * 2> & {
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

    /// Allocates an EventRing owned by |sb| and installs full Send|Receive|Mint|Grant authority
    /// into |sb|'s capability table.
    [[nodiscard]]
    auto create_ring(SandboxId const sb) noexcept -> std::expected<RingEndpointHandle, RingErr> {
        auto const meta = m_sandboxes.template column<SandboxMeta>(sb);
        if (!meta.has_value()) {
            return std::unexpected(RingErr::InvalidSandbox);
        }
        auto const quota = (*meta)->quota;
        auto const ring_id = m_rings.allocate(m_quotas, quota, RingMeta{.owner = sb});
        if (!ring_id.has_value()) {
            return std::unexpected(RingErr::CapError);
        }
        m_ring_pages[ring_id->index].reset();

        auto const cap =
            ecs_cap::Capability::make(ecs_cap::PrimitiveKind::EventRing,
                                      ecs_cap::Rights::Receive | ecs_cap::Rights::Send |
                                          ecs_cap::Rights::Mint | ecs_cap::Rights::Grant,
                                      ring_id->index, ring_id->generation, quota);
        auto const slot = m_cap_tables[sb.index].insert(cap);
        if (!slot.has_value()) {
            auto _ = m_rings.destroy(m_quotas, *ring_id);
            return std::unexpected(RingErr::CapError);
        }
        return RingEndpointHandle{.ring_id = *ring_id, .cap_slot = *slot};
    }

    /// Attenuates |server_ring_slot| in |server_sb| into a one-way badged Send capability and
    /// installs it into |client_sb|'s capability table.
    [[nodiscard]]
    auto grant_badged_send(SandboxId const server_sb, ecs_cap::CapSlotId const server_ring_slot,
                           SandboxId const client_sb, u64 const client_badge) noexcept
        -> std::expected<ecs_cap::CapSlotId, RingErr> {
        auto *const server_caps = cap_table(server_sb);
        auto *const client_caps = cap_table(client_sb);
        auto const client_meta = m_sandboxes.template column<SandboxMeta>(client_sb);
        if (server_caps == nullptr || client_caps == nullptr || !client_meta.has_value()) {
            return std::unexpected(RingErr::InvalidSandbox);
        }
        auto const base =
            server_caps->resolve(server_ring_slot, ecs_cap::Rights::Send | ecs_cap::Rights::Mint);
        if (!base.has_value()) {
            return std::unexpected(RingErr::CapError);
        }
        auto badged = base->attenuate(ecs_cap::Rights::Send, client_badge);
        if (!badged.has_value()) {
            return std::unexpected(RingErr::CapError);
        }
        badged->quota = (*client_meta)->quota;
        auto const installed = client_caps->insert(*badged);
        if (!installed.has_value()) {
            return std::unexpected(RingErr::CapError);
        }
        return *installed;
    }

    /// Enqueues a submission entry into |endpoint|'s user-writable submission ring.
    [[nodiscard]]
    auto submit(SandboxId const sb, RingEndpointHandle const endpoint,
                SubmissionEntry const &sqe) noexcept -> std::expected<void, RingErr> {
        auto const pages = resolve_owned_pages(sb, endpoint.ring_id);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        SpscRingView<SubmissionEntry> sq{(*pages)->sq_ctrl, (*pages)->sq_entries};
        return sq.try_push(sqe);
    }

    /// Drains |endpoint|'s submission ring, verifies capabilities, mints one-shot ReplyTokens
    /// charged against the caller's quota, transfers zero-copy read-only FrameSlices, and delivers
    /// completions into destination rings.
    [[nodiscard]]
    auto flush_submissions(SandboxId const sb, RingEndpointHandle const endpoint,
                           usize const budget = RingCapacity) noexcept
        -> std::expected<usize, RingErr> {
        auto const sender_meta = m_sandboxes.template column<SandboxMeta>(sb);
        auto const pages = resolve_owned_pages(sb, endpoint.ring_id);
        if (!sender_meta.has_value() || !pages.has_value()) {
            return std::unexpected(RingErr::InvalidRing);
        }
        auto const sender_quota = (*sender_meta)->quota;
        auto &sender_caps = m_cap_tables[sb.index];

        SpscRingView<SubmissionEntry> sq{(*pages)->sq_ctrl, (*pages)->sq_entries};
        usize delivered = 0;
        auto const drained = sq.drain(budget, [&](SubmissionEntry const &sqe) {
            if (route_one(sb, sender_quota, sender_caps, endpoint.ring_id, sqe)) {
                ++delivered;
            }
        });
        if (!drained.has_value()) {
            return std::unexpected(drained.error());
        }
        return delivered;
    }

    /// Drains up to |budget| completion entries from |endpoint|'s completion ring.
    template <typename Fn>
    [[nodiscard]]
    auto drain_completions(RingEndpointHandle const endpoint, usize const budget,
                           Fn &&consume) noexcept -> std::expected<usize, RingErr> {
        auto const pages = resolve_pages(endpoint.ring_id);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        SpscRingView<CompletionEntry> cq{(*pages)->cq_ctrl, (*pages)->cq_entries};
        return cq.drain(budget, std::forward<Fn>(consume));
    }

    /// Delivers a hardware interrupt completion directly into |target_ring|.
    [[nodiscard]]
    auto post_irq(EventRingId const target_ring, u64 const irq_vector, u64 const timestamp) noexcept
        -> std::expected<void, RingErr> {
        auto const pages = resolve_pages(target_ring);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        CompletionEntry cqe{
            .kind = CompletionKind::IrqFired,
            .mode = PayloadMode::Inline,
            .inline_size = sizeof(u64),
            .status = 0,
            .correlation_id = 0,
            .sender_badge = irq_vector,
            .reply_token = {},
            .ordinal = 0,
        };
        std::memcpy(cqe.payload.data(), &timestamp, sizeof(timestamp));
        SpscRingView<CompletionEntry> cq{(*pages)->cq_ctrl, (*pages)->cq_entries};
        return cq.try_push(cqe);
    }

    /// Revokes |quota|, sweeps all derived capabilities, rings, and pending one-shot reply tokens,
    /// and posts a BadgeRevoked event onto |server_ring|.
    [[nodiscard]]
    auto revoke_quota_and_notify(ecs_cap::QuotaId const quota, EventRingId const server_ring,
                                 u64 const revoked_badge) noexcept -> std::expected<void, RingErr> {
        if (!m_quotas.revoke(quota).has_value()) {
            return std::unexpected(RingErr::CapError);
        }
        for (auto &table: m_cap_tables) {
            table.sweep_revoked(m_quotas);
        }
        m_replies.sweep_revoked(m_quotas);
        m_rings.sweep_revoked(m_quotas);
        m_sandboxes.sweep_revoked(m_quotas);

        auto const pages = resolve_pages(server_ring);
        if (!pages.has_value()) {
            return std::unexpected(pages.error());
        }
        CompletionEntry const notice{
            .kind = CompletionKind::BadgeRevoked,
            .mode = PayloadMode::Inline,
            .inline_size = 0,
            .status = 0,
            .correlation_id = 0,
            .sender_badge = revoked_badge,
            .reply_token = {},
            .ordinal = 0,
        };
        SpscRingView<CompletionEntry> cq{(*pages)->cq_ctrl, (*pages)->cq_entries};
        return cq.try_push(notice);
    }

  private:
    [[nodiscard]]
    auto resolve_pages(EventRingId const ring_id) noexcept -> std::expected<RingPages *, RingErr> {
        if (!m_rings.template column<RingMeta>(ring_id).has_value()) {
            return std::unexpected(RingErr::InvalidRing);
        }
        return &m_ring_pages[ring_id.index];
    }

    [[nodiscard]]
    auto resolve_owned_pages(SandboxId const sb, EventRingId const ring_id) noexcept
        -> std::expected<RingPages *, RingErr> {
        auto const meta = m_rings.template column<RingMeta>(ring_id);
        if (!meta.has_value() || (*meta)->owner != sb) {
            return std::unexpected(RingErr::InvalidRing);
        }
        return &m_ring_pages[ring_id.index];
    }

    [[nodiscard]]
    auto route_one(SandboxId const sender_sb, ecs_cap::QuotaId const sender_quota,
                   ecs_cap::CapTable<64> &sender_caps, EventRingId const source_ring,
                   SubmissionEntry const &sqe) noexcept -> bool {
        if (sqe.op == SubmissionOp::Reply) {
            ReplyToken const token{
                .index = sqe.target_slot.index,
                .generation = sqe.target_slot.generation,
            };
            auto const route = m_replies.template column<ReplyRoute>(token);
            if (!route.has_value() || (*route)->server_ring != source_ring) {
                return false;
            }
            auto const dst_ring_id = (*route)->client_reply_ring;
            auto const corr = (*route)->correlation_id;
            if (!m_replies.destroy(m_quotas, token).has_value()) {
                return false;
            }
            auto const dst_pages = resolve_pages(dst_ring_id);
            if (!dst_pages.has_value()) {
                return false;
            }
            CompletionEntry cqe{
                .kind = CompletionKind::RpcResponse,
                .mode = sqe.mode,
                .inline_size = sqe.inline_size,
                .status = 0,
                .correlation_id = corr,
                .sender_badge = 0,
                .reply_token = {},
                .ordinal = sqe.ordinal,
                .payload = sqe.payload,
            };
            SpscRingView<CompletionEntry> cq{(*dst_pages)->cq_ctrl, (*dst_pages)->cq_entries};
            return cq.try_push(cqe).has_value();
        }

        auto const target_cap = sender_caps.resolve(sqe.target_slot, ecs_cap::Rights::Send);
        if (!target_cap.has_value() || target_cap->kind != ecs_cap::PrimitiveKind::EventRing) {
            return false;
        }
        EventRingId const dst_ring_id{
            .index = target_cap->entity_index,
            .generation = target_cap->entity_generation,
        };
        auto const dst_meta = m_rings.template column<RingMeta>(dst_ring_id);
        if (!dst_meta.has_value()) {
            return false;
        }
        auto &dst_pages = m_ring_pages[dst_ring_id.index];

        ReplyToken minted_reply{};
        if (sqe.op == SubmissionOp::Send) {
            auto const reply_cap = sender_caps.resolve(sqe.aux_slot, ecs_cap::Rights::Receive);
            if (!reply_cap.has_value() || reply_cap->kind != ecs_cap::PrimitiveKind::EventRing) {
                return false;
            }
            auto const allocated =
                m_replies.allocate(m_quotas, sender_quota,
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
                return false;
            }
            minted_reply = *allocated;
        }

        CompletionEntry cqe{
            .kind = sqe.op == SubmissionOp::Send ? CompletionKind::RpcRequest
                                                 : CompletionKind::OneWayMessage,
            .mode = sqe.mode,
            .inline_size = sqe.inline_size,
            .status = 0,
            .correlation_id = sqe.correlation_id,
            .sender_badge = target_cap->badge,
            .reply_token = minted_reply,
            .ordinal = sqe.ordinal,
            .payload = sqe.payload,
        };

        if (sqe.mode == PayloadMode::FrameSlice) {
            auto const slice = sqe.read_frame_slice();
            if (!slice.has_value()) {
                if (minted_reply.alive()) {
                    auto _ = m_replies.destroy(m_quotas, minted_reply);
                }
                return false;
            }
            auto const src_frame = sender_caps.resolve(
                slice->frame_slot, ecs_cap::Rights::Read | ecs_cap::Rights::Grant);
            if (!src_frame.has_value() || src_frame->kind != ecs_cap::PrimitiveKind::FrameObject) {
                if (minted_reply.alive()) {
                    auto _ = m_replies.destroy(m_quotas, minted_reply);
                }
                return false;
            }
            auto ro_frame = src_frame->attenuate(ecs_cap::Rights::Read, /*new_badge=*/0);
            if (!ro_frame.has_value()) {
                if (minted_reply.alive()) {
                    auto _ = m_replies.destroy(m_quotas, minted_reply);
                }
                return false;
            }
            auto const dst_sb = (*dst_meta)->owner;
            if (dst_sb == sender_sb) {
                if (minted_reply.alive()) {
                    auto _ = m_replies.destroy(m_quotas, minted_reply);
                }
                return false;
            }
            auto const installed = m_cap_tables[dst_sb.index].insert(*ro_frame);
            if (!installed.has_value()) {
                if (minted_reply.alive()) {
                    auto _ = m_replies.destroy(m_quotas, minted_reply);
                }
                return false;
            }
            FrameSliceDesc delivered_slice = *slice;
            delivered_slice.frame_slot = *installed;
            std::memcpy(cqe.payload.data(), &delivered_slice, sizeof(delivered_slice));
        }

        SpscRingView<CompletionEntry> cq{dst_pages.cq_ctrl, dst_pages.cq_entries};
        if (!cq.try_push(cqe).has_value()) {
            if (minted_reply.alive()) {
                auto _ = m_replies.destroy(m_quotas, minted_reply);
            }
            return false;
        }
        return true;
    }

    ecs_cap::QuotaLedger<MaxSandboxes * 2> m_quotas{};
    ecs_cap::SoaObjectPool<SandboxTag, MaxSandboxes, SandboxMeta> m_sandboxes{};
    std::array<ecs_cap::CapTable<64>, MaxSandboxes> m_cap_tables{};
    ecs_cap::SoaObjectPool<EventRingTag, MaxRings, RingMeta> m_rings{};
    std::array<RingPages, MaxRings> m_ring_pages{};
    ecs_cap::SoaObjectPool<ReplyTag, MaxReplies, ReplyRoute> m_replies{};
};
} // namespace event_ring

#endif // #ifndef EVENT_RING_ROUTER_HPP
