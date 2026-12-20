/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/event_ring.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vmo.hpp>

#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>
#include <event_ring_k/engine.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using event_ring_k::KernelRingEngine;
    using object::KernelHandle;
    using object::VmoDispatcher;

    constexpr KoId SERVER_DOMAIN = 0xE710'0001ull;
    constexpr KoId CLIENT_DOMAIN = 0xE710'0002ull;

    struct EchoReq {
        u64 lhs = 0;
        u64 rhs = 0;
    };

    struct EchoResp {
        u64 sum = 0;
        u64 echoed_badge = 0;
    };

    class ScopedDomainCleanup final {
      public:
        ScopedDomainCleanup(KoId const first, KoId const second) noexcept
            : m_first(first), m_second(second) {}

        ScopedDomainCleanup(ScopedDomainCleanup const &) = delete;
        auto operator=(ScopedDomainCleanup const &) -> ScopedDomainCleanup & = delete;

        ~ScopedDomainCleanup() {
            auto &engine = KernelRingEngine::global();
            engine.reclaim_domain(m_first);
            engine.reclaim_domain(m_second);
        }

      private:
        KoId m_first;
        KoId m_second;
    };

    KTEST(EventRing, PinnedSharedVmoAndCrossDomainBadgedRpc) {
        ScopedDomainCleanup const cleanup{CLIENT_DOMAIN, SERVER_DOMAIN};
        auto &engine = KernelRingEngine::global();

        CapToken server_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_vmo_rights = Rights::None;
        KernelRingEngine::SharedPage *server_page = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_vmo_rights, &server_page));
        ASSERT_NE(CapToken::Invalid, server_cap);
        ASSERT_NONNULL(server_page);
        EXPECT_EQ(EVENT_RING_VMO_BYTES, server_vmo.dispatcher()->size());

        // Pinned EventRing VMOs refuse decommit and resize so shared physical frames never move.
        EXPECT_EQ(Status::BadState,
                  server_vmo.dispatcher()->op_range(VmoOp::Decommit, 0, EVENT_RING_VMO_BYTES));
        EXPECT_EQ(Status::NotSupported,
                  server_vmo.dispatcher()->set_size(2 * EVENT_RING_VMO_BYTES));

        CapToken client_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_vmo_rights = Rights::None;
        KernelRingEngine::SharedPage *client_page = nullptr;
        ASSERT_OK(engine.create_ring(CLIENT_DOMAIN, RingCreateOptions::None, &client_cap,
                                     &client_vmo, &client_vmo_rights, &client_page));
        ASSERT_NONNULL(client_page);

        // Server grants a one-way badged Send capability to the isolated client domain.
        constexpr u64 ALICE_BADGE = 0xA11CEull;
        CapToken client_send_cap = CapToken::Invalid;
        ASSERT_OK(engine.grant_cap(SERVER_DOMAIN, server_cap, CapRights::Send, ALICE_BADGE,
                                   CLIENT_DOMAIN, &client_send_cap));

        // Client cannot forge or alter its kernel-stamped sender badge because Mint was stripped.
        CapToken forged = CapToken::Invalid;
        EXPECT_EQ(Status::AccessDenied, engine.attenuate_cap(CLIENT_DOMAIN, client_send_cap,
                                                             CapRights::Send, 0xFA4Eull, &forged));
        EXPECT_EQ(Status::AccessDenied, engine.validate_enter_cap(CLIENT_DOMAIN, client_send_cap));

        ::event_ring::MappedRingEndpoint client_ep{*client_page, client_cap};
        ::event_ring::MappedRingEndpoint server_ep{*server_page, server_cap};

        ASSERT_TRUE(client_ep
                        .push_sq(::event_ring::SubmissionEntry::make_send(
                            ::event_ring::slot_from_token(client_send_cap), client_ep.slot(),
                            /*ordinal=*/7, /*correlation_id=*/99, EchoReq{.lhs = 19, .rhs = 23}))
                        .has_value());

        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(0u, cq_ready);

        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 0, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(0u, submitted);
        EXPECT_EQ(1u, cq_ready);

        ::event_ring::ReplyToken captured_reply{};
        auto const server_drained =
            server_ep.drain_cq(16, [&](::event_ring::CompletionEntry const &cqe) {
                EXPECT_EQ(::event_ring::CompletionKind::RpcRequest, cqe.kind);
                EXPECT_EQ(ALICE_BADGE, cqe.sender_badge);
                EXPECT_EQ(7ull, cqe.ordinal);
                EXPECT_EQ(99u, cqe.correlation_id);
                captured_reply = cqe.reply_token;
                auto const req = cqe.read_inline<EchoReq>();
                ASSERT_TRUE(req.has_value());
                EchoResp const resp{
                    .sum = req->lhs + req->rhs,
                    .echoed_badge = cqe.sender_badge,
                };
                EXPECT_TRUE(server_ep
                                .push_sq(::event_ring::SubmissionEntry::make_reply(
                                    cqe.reply_token, cqe.ordinal, cqe.correlation_id, resp))
                                .has_value());
            });
        ASSERT_TRUE(server_drained.has_value());
        EXPECT_EQ(1u, *server_drained);

        // Push a duplicate replay of the same one-shot ReplyToken; only the first may route.
        ASSERT_TRUE(server_ep
                        .push_sq(::event_ring::SubmissionEntry::make_reply(
                            captured_reply, /*ordinal=*/7, /*correlation_id=*/99,
                            EchoResp{.sum = 999, .echoed_badge = 0}))
                        .has_value());

        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        EchoResp observed{};
        auto const client_drained =
            client_ep.drain_cq(16, [&](::event_ring::CompletionEntry const &cqe) {
                EXPECT_EQ(::event_ring::CompletionKind::RpcResponse, cqe.kind);
                EXPECT_EQ(99u, cqe.correlation_id);
                auto const resp = cqe.read_inline<EchoResp>();
                ASSERT_TRUE(resp.has_value());
                observed = *resp;
            });
        ASSERT_TRUE(client_drained.has_value());
        EXPECT_EQ(1u, *client_drained);
        EXPECT_EQ(42ull, observed.sum);
        EXPECT_EQ(ALICE_BADGE, observed.echoed_badge);
    }

    KTEST(EventRing, ZeroCopyFrameSliceBorrowingAndSessionRevocation) {
        ScopedDomainCleanup const cleanup{CLIENT_DOMAIN, SERVER_DOMAIN};
        auto &engine = KernelRingEngine::global();

        CapToken server_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_rights = Rights::None;
        KernelRingEngine::SharedPage *server_page = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_rights, &server_page));

        CapToken client_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_rights = Rights::None;
        KernelRingEngine::SharedPage *client_page = nullptr;
        ASSERT_OK(engine.create_ring(CLIENT_DOMAIN, RingCreateOptions::None, &client_cap,
                                     &client_vmo, &client_rights, &client_page));

        // Mint a badged session capability in SERVER_DOMAIN and grant a copy to CLIENT_DOMAIN.
        constexpr u64 BOB_BADGE = 0xB0Bull;
        CapToken server_session_cap = CapToken::Invalid;
        ASSERT_OK(engine.attenuate_cap(SERVER_DOMAIN, server_cap,
                                       CapRights::Send | CapRights::Grant, BOB_BADGE,
                                       &server_session_cap));
        CapToken client_send_cap = CapToken::Invalid;
        ASSERT_OK(engine.grant_cap(SERVER_DOMAIN, server_session_cap, CapRights::Send, /*badge=*/0,
                                   CLIENT_DOMAIN, &client_send_cap));

        // Allocate a bulk payload VMO in CLIENT_DOMAIN and register it as an ECS FrameObject.
        KernelHandle<VmoDispatcher> bulk_vmo_disp;
        Rights bulk_rights = Rights::None;
        ASSERT_OK(VmoDispatcher::create_paged(EVENT_RING_VMO_BYTES, bulk_vmo_disp, bulk_rights));
        constexpr u64 MAGIC_PAYLOAD = 0xC0DE'CAFE'1234'5678ull;
        constexpr u64 SLICE_OFFSET = 128;
        ASSERT_OK(
            bulk_vmo_disp.dispatcher()->write(&MAGIC_PAYLOAD, SLICE_OFFSET, sizeof(MAGIC_PAYLOAD)));

        CapToken client_frame_cap = CapToken::Invalid;
        ASSERT_OK(engine.register_frame_vmo(CLIENT_DOMAIN, bulk_vmo_disp.dispatcher()->vmo(),
                                            CapRights::Read | CapRights::Write | CapRights::Grant |
                                                CapRights::Manage,
                                            &client_frame_cap));

        ::event_ring::MappedRingEndpoint client_ep{*client_page, client_cap};
        ::event_ring::MappedRingEndpoint server_ep{*server_page, server_cap};

        ASSERT_TRUE(client_ep
                        .push_sq(::event_ring::SubmissionEntry::make_frame_slice_send(
                            ::event_ring::slot_from_token(client_send_cap), client_ep.slot(),
                            ::event_ring::slot_from_token(client_frame_cap), SLICE_OFFSET,
                            sizeof(MAGIC_PAYLOAD), /*ordinal=*/11, /*correlation_id=*/501))
                        .has_value());

        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        CapToken borrowed_ro_cap = CapToken::Invalid;
        ::event_ring::ReplyToken pending_reply{};
        auto const drained = server_ep.drain_cq(16, [&](::event_ring::CompletionEntry const &cqe) {
            EXPECT_EQ(::event_ring::CompletionKind::RpcRequest, cqe.kind);
            EXPECT_EQ(::event_ring::PayloadMode::FrameSlice, cqe.mode);
            EXPECT_EQ(BOB_BADGE, cqe.sender_badge);
            pending_reply = cqe.reply_token;
            auto const slice = cqe.read_frame_slice();
            ASSERT_TRUE(slice.has_value());
            EXPECT_EQ(SLICE_OFFSET, slice->offset);
            EXPECT_EQ(sizeof(MAGIC_PAYLOAD), slice->length);
            borrowed_ro_cap = ::event_ring::token_from_slot(slice->frame_slot);
        });
        ASSERT_TRUE(drained.has_value());
        EXPECT_EQ(1u, *drained);

        // Server reads the exact physical VMO bytes zero-copy, but Write and Grant are denied.
        ustl::Arc<mm::VmObject> borrowed_vmo;
        CapRights granted_rights = CapRights::None;
        ASSERT_OK(engine.resolve_frame_vmo(SERVER_DOMAIN, borrowed_ro_cap, CapRights::Read,
                                           &borrowed_vmo, &granted_rights));
        EXPECT_EQ(CapRights::Read, granted_rights);
        u64 observed_payload = 0;
        ASSERT_OK(borrowed_vmo->read(&observed_payload, SLICE_OFFSET, sizeof(observed_payload)));
        EXPECT_EQ(MAGIC_PAYLOAD, observed_payload);
        EXPECT_EQ(Status::AccessDenied, engine.resolve_frame_vmo(SERVER_DOMAIN, borrowed_ro_cap,
                                                                 CapRights::Write, &borrowed_vmo));
        EXPECT_EQ(Status::AccessDenied, engine.resolve_frame_vmo(SERVER_DOMAIN, borrowed_ro_cap,
                                                                 CapRights::Grant, &borrowed_vmo));

        // Revoking the badged session capability sweeps client_send_cap, invalidates the pending
        // one-shot ReplyToken, and posts BadgeRevoked onto server_ring.
        ASSERT_OK(engine.revoke_cap(SERVER_DOMAIN, server_session_cap, server_cap));

        u64 revoked_notice_badge = 0;
        auto const notice_drained =
            server_ep.drain_cq(16, [&](::event_ring::CompletionEntry const &cqe) {
                EXPECT_EQ(::event_ring::CompletionKind::BadgeRevoked, cqe.kind);
                revoked_notice_badge = cqe.sender_badge;
            });
        ASSERT_TRUE(notice_drained.has_value());
        EXPECT_EQ(1u, *notice_drained);
        EXPECT_EQ(BOB_BADGE, revoked_notice_badge);

        // Attempting to reply to the swept ReplyToken now drops cleanly without delivery.
        ASSERT_TRUE(server_ep
                        .push_sq(::event_ring::SubmissionEntry::make_reply(
                            pending_reply, /*ordinal=*/11, /*correlation_id=*/501, u64{1}))
                        .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(0u, submitted);

        // Reclaiming CLIENT_DOMAIN revokes its root quota and sweeps borrowed_ro_cap in
        // SERVER_DOMAIN as well.
        borrowed_vmo.reset();
        engine.reclaim_domain(CLIENT_DOMAIN);
        EXPECT_EQ(Status::BadHandle, engine.resolve_frame_vmo(SERVER_DOMAIN, borrowed_ro_cap,
                                                              CapRights::Read, &borrowed_vmo));
    }

    KTEST(EventRing, UnifiedIrqDeliveryAndCorruptedRingDefense) {
        ScopedDomainCleanup const cleanup{CLIENT_DOMAIN, SERVER_DOMAIN};
        auto &engine = KernelRingEngine::global();

        CapToken ring_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> ring_vmo;
        Rights vmo_rights = Rights::None;
        KernelRingEngine::SharedPage *ring_page = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &ring_cap, &ring_vmo,
                                     &vmo_rights, &ring_page));

        ASSERT_OK(engine.post_irq(SERVER_DOMAIN, ring_cap, /*irq_vector=*/42,
                                  /*timestamp=*/987'654'321ull));

        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 0, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, cq_ready);

        ::event_ring::MappedRingEndpoint ep{*ring_page, ring_cap};
        u64 irq_ts = 0;
        u64 irq_vec = 0;
        auto const drained = ep.drain_cq(16, [&](::event_ring::CompletionEntry const &cqe) {
            EXPECT_EQ(::event_ring::CompletionKind::IrqFired, cqe.kind);
            irq_vec = cqe.sender_badge;
            irq_ts = cqe.read_inline<u64>().value_or(0u);
        });
        ASSERT_TRUE(drained.has_value());
        EXPECT_EQ(1u, *drained);
        EXPECT_EQ(42ull, irq_vec);
        EXPECT_EQ(987'654'321ull, irq_ts);

        // Simulate untrusted shared-memory tampering pushing tail past capacity.
        ring_page->sq_ctrl.tail.store(static_cast<u32>(EVENT_RING_CAPACITY + 5),
                                      std::memory_order_release);
        EXPECT_EQ(Status::BadState,
                  engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));

        ring_page->reset();
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(0u, submitted);
        EXPECT_EQ(0u, cq_ready);
    }
} // namespace
} // namespace ours
