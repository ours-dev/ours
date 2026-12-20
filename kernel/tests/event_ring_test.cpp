/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/event_ring.hpp>
#include <ours/interrupt.hpp>
#include <ours/irq/mod.hpp>
#include <ours/object/channel_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/platform/isa.hpp>
#include <ours/rights.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/types.hpp>
#include <ours/vmo.hpp>

#include <atomic>
#include <utility>

#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>
#include <event_ring_k/engine.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using event_ring_k::KernelRingEngine;
    using object::KernelHandle;
    using object::VmoDispatcher;
    using task::Thread;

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

        // Simulate untrusted shared-memory tampering pushing SQ tail past capacity.
        auto const saved_sq_head = ring_page->sq_ctrl.head.load(std::memory_order_relaxed);
        ring_page->sq_ctrl.tail.store(static_cast<u32>(EVENT_RING_CAPACITY + 5),
                                      std::memory_order_release);
        EXPECT_EQ(Status::BadState,
                  engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        ring_page->sq_ctrl.tail.store(saved_sq_head, std::memory_order_release);

        // Simulate untrusted shared-memory tampering altering kernel-owned CQ tail.
        auto const saved_cq_tail = ring_page->cq_ctrl.tail.load(std::memory_order_relaxed);
        ring_page->cq_ctrl.tail.store(saved_cq_tail + 7u, std::memory_order_release);
        EXPECT_EQ(Status::BadState,
                  engine.enter_ring(SERVER_DOMAIN, ring_cap, 0, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(Status::BadState, engine.post_irq(SERVER_DOMAIN, ring_cap, 43, 123ull));
        ring_page->cq_ctrl.tail.store(saved_cq_tail, std::memory_order_release);

        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(0u, submitted);
        EXPECT_EQ(0u, cq_ready);
    }

    KTEST(EventRing, InBandCapabilityTransferAndFullCqRollback) {
        ScopedDomainCleanup const cleanup{CLIENT_DOMAIN, SERVER_DOMAIN};
        auto &engine = KernelRingEngine::global();

        CapToken broker_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> broker_vmo;
        Rights broker_rights = Rights::None;
        KernelRingEngine::SharedPage *broker_page = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &broker_cap,
                                     &broker_vmo, &broker_rights, &broker_page));

        CapToken session_ring_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> session_vmo;
        Rights session_rights = Rights::None;
        KernelRingEngine::SharedPage *session_page = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &session_ring_cap,
                                     &session_vmo, &session_rights, &session_page));

        CapToken client_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_rights = Rights::None;
        KernelRingEngine::SharedPage *client_page = nullptr;
        ASSERT_OK(engine.create_ring(CLIENT_DOMAIN, RingCreateOptions::None, &client_cap,
                                     &client_vmo, &client_rights, &client_page));

        CapToken client_to_broker = CapToken::Invalid;
        ASSERT_OK(engine.grant_cap(SERVER_DOMAIN, broker_cap, CapRights::Send, 0xCA11ull,
                                   CLIENT_DOMAIN, &client_to_broker));

        // Client registers a FrameObject and transfers Read+Write authority in-band to SERVER_DOMAIN.
        KernelHandle<VmoDispatcher> payload_vmo;
        Rights payload_rights = Rights::None;
        ASSERT_OK(VmoDispatcher::create_paged(EVENT_RING_VMO_BYTES, payload_vmo, payload_rights));
        constexpr u64 SEED = 0x1122'3344'5566'7788ull;
        ASSERT_OK(payload_vmo.dispatcher()->write(&SEED, 0, sizeof(SEED)));

        CapToken client_frame_cap = CapToken::Invalid;
        ASSERT_OK(engine.register_frame_vmo(CLIENT_DOMAIN, payload_vmo.dispatcher()->vmo(),
                                            CapRights::Read | CapRights::Write | CapRights::Grant,
                                            &client_frame_cap));

        ::event_ring::MappedRingEndpoint client_ep{*client_page, client_cap};
        ::event_ring::MappedRingEndpoint broker_ep{*broker_page, broker_cap};
        ::event_ring::MappedRingEndpoint session_ep{*session_page, session_ring_cap};

        ASSERT_TRUE(client_ep
                        .push_sq(::event_ring::SubmissionEntry::make_cap_transfer_send(
                            ::event_ring::slot_from_token(client_to_broker), client_ep.slot(),
                            ::event_ring::CapTransferDesc{
                                .cap_slot = ::event_ring::slot_from_token(client_frame_cap),
                                .rights_mask = ecs_cap::Rights::Read | ecs_cap::Rights::Write,
                                .expected_kind = ecs_cap::PrimitiveKind::FrameObject,
                                .tag = 0x42u,
                            },
                            /*ordinal=*/300, /*correlation_id=*/77))
                        .has_value());

        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        ::event_ring::ReplyToken reply_tok{};
        CapToken server_rw_frame = CapToken::Invalid;
        auto const req_drained =
            broker_ep.drain_cq(16, [&](::event_ring::CompletionEntry const &cqe) {
                EXPECT_EQ(::event_ring::PayloadMode::CapTransfer, cqe.mode);
                reply_tok = cqe.reply_token;
                auto const xfer = cqe.read_cap_transfer();
                ASSERT_TRUE(xfer.has_value());
                EXPECT_EQ(0x42u, xfer->tag);
                server_rw_frame = ::event_ring::token_from_slot(xfer->cap_slot);
            });
        ASSERT_TRUE(req_drained.has_value());
        EXPECT_EQ(1u, *req_drained);

        // Server resolves the transferred Read+Write FrameObject and mutates it in place.
        ustl::Arc<mm::VmObject> resolved_vmo;
        ASSERT_OK(engine.resolve_frame_vmo(SERVER_DOMAIN, server_rw_frame,
                                           CapRights::Read | CapRights::Write, &resolved_vmo));
        constexpr u64 UPDATED = 0x99AA'BBCC'DDEE'FF00ull;
        ASSERT_OK(resolved_vmo->write(&UPDATED, 0, sizeof(UPDATED)));

        // Fill client_ep's CQ to capacity so the broker's CapTransfer reply triggers atomic
        // rollback without burning reply_tok!
        for (usize i = 0; i < EVENT_RING_CAPACITY; ++i) {
            ASSERT_OK(engine.post_irq(CLIENT_DOMAIN, client_cap, 100u + i, 5000ull + i));
        }
        auto const session_reply_desc = ::event_ring::CapTransferDesc{
            .cap_slot = ::event_ring::slot_from_token(session_ring_cap),
            .rights_mask = ecs_cap::Rights::Send,
            .expected_kind = ecs_cap::PrimitiveKind::EventRing,
            .tag = 0x84u,
            .badge_or_offset = 0x5E55ull,
        };
        ASSERT_TRUE(broker_ep
                        .push_sq(::event_ring::SubmissionEntry::make_cap_transfer_reply(
                            reply_tok, session_reply_desc, /*ordinal=*/300, /*correlation_id=*/77))
                        .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, broker_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(0u, submitted);

        // Drain 1 IRQ from client_ep's CQ and retry the reply: must succeed on the preserved token!
        ASSERT_TRUE(
            client_ep.drain_cq(1, [](::event_ring::CompletionEntry const &) {}).has_value());
        ASSERT_TRUE(broker_ep
                        .push_sq(::event_ring::SubmissionEntry::make_cap_transfer_reply(
                            reply_tok, session_reply_desc, /*ordinal=*/300, /*correlation_id=*/77))
                        .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, broker_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        CapToken client_session_send = CapToken::Invalid;
        ASSERT_TRUE(client_ep
                        .drain_cq(EVENT_RING_CAPACITY,
                                  [&](::event_ring::CompletionEntry const &cqe) {
                                      if (cqe.kind == ::event_ring::CompletionKind::RpcResponse) {
                                          auto const xfer = cqe.read_cap_transfer();
                                          ASSERT_TRUE(xfer.has_value());
                                          EXPECT_EQ(0x84u, xfer->tag);
                                          client_session_send =
                                              ::event_ring::token_from_slot(xfer->cap_slot);
                                      }
                                  })
                        .has_value());
        ASSERT_NE(CapToken::Invalid, client_session_send);

        u64 observed_vmo_word = 0;
        ASSERT_OK(payload_vmo.dispatcher()->read(&observed_vmo_word, 0, sizeof(observed_vmo_word)));
        EXPECT_EQ(UPDATED, observed_vmo_word);

        // Send a one-way message over the in-band delegated session capability!
        ASSERT_TRUE(client_ep
                        .push_sq(::event_ring::SubmissionEntry::make_one_way(
                            ::event_ring::slot_from_token(client_session_send), /*ordinal=*/301,
                            /*correlation_id=*/1, u64{777ull}))
                        .has_value());
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        u64 session_badge = 0;
        ASSERT_TRUE(session_ep
                        .drain_cq(16,
                                  [&](::event_ring::CompletionEntry const &cqe) {
                                      session_badge = cqe.sender_badge;
                                  })
                        .has_value());
        EXPECT_EQ(0x5E55ull, session_badge);
    }

    struct WaiterArgs {
        KoId domain = 0;
        CapToken ring_cap = CapToken::Invalid;
        sync::Event about_to_enter{};
        std::atomic<u32> cq_ready{0};
        std::atomic<Status> status{Status::InternalError};
    };

    auto ring_waiter_thread(void *const arg) -> i32 {
        auto &w = *static_cast<WaiterArgs *>(arg);
        u32 submitted = 0;
        u32 ready = 0;
        w.about_to_enter.signal();
        auto const st = KernelRingEngine::global().enter_ring(
            w.domain, w.ring_cap, /*max_submit=*/0, RingEnterOptions::Wait, &submitted, &ready);
        w.cq_ready.store(ready, std::memory_order_relaxed);
        w.status.store(st, std::memory_order_release);
        return 0;
    }

    KTEST(EventRing, BlockingWaitWakeupAndTeardownCancellation) {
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

        CapToken client_send = CapToken::Invalid;
        ASSERT_OK(engine.grant_cap(SERVER_DOMAIN, server_cap, CapRights::Send, 0xABCDull,
                                   CLIENT_DOMAIN, &client_send));

        // 1. Spawn a server thread blocking in enter_ring(RingEnterOptions::Wait) on an empty CQ.
        WaiterArgs wake_case{.domain = SERVER_DOMAIN, .ring_cap = server_cap};
        auto *const t1 =
            Thread::spawn("er-wait-wake", &ring_waiter_thread, &wake_case, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(t1);
        auto _ = t1->resume();
        ASSERT_OK(wake_case.about_to_enter.wait());
        auto _ = Thread::Current::sleep_for(Milliseconds(5), task::Interruptible::No);

        // Client submits an RPC from CLIENT_DOMAIN (proving m_lock is NOT held by the sleeper!).
        ::event_ring::MappedRingEndpoint client_ep{*client_page, client_cap};
        ::event_ring::MappedRingEndpoint server_ep{*server_page, server_cap};
        ASSERT_TRUE(client_ep
                        .push_sq(::event_ring::SubmissionEntry::make_one_way(
                            ::event_ring::slot_from_token(client_send), /*ordinal=*/9,
                            /*correlation_id=*/1, u64{1234ull}))
                        .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        i32 retcode = 0;
        ASSERT_OK(t1->join(&retcode, time::Deadline::at(time::SteadyClock::now() + Seconds(3))));
        EXPECT_EQ(Status::Ok, wake_case.status.load(std::memory_order_acquire));
        EXPECT_EQ(1u, wake_case.cq_ready.load(std::memory_order_relaxed));
        ASSERT_TRUE(
            server_ep.drain_cq(16, [](::event_ring::CompletionEntry const &) {}).has_value());

        // 2. Spawn a second waiter on an empty CQ, then revoke server_cap (Manage) and confirm the
        // parked thread wakes cleanly with Status::Cancelled!
        WaiterArgs cancel_case{.domain = SERVER_DOMAIN, .ring_cap = server_cap};
        auto *const t2 = Thread::spawn("er-wait-cancel", &ring_waiter_thread, &cancel_case,
                                       task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(t2);
        auto _ = t2->resume();
        ASSERT_OK(cancel_case.about_to_enter.wait());
        auto _ = Thread::Current::sleep_for(Milliseconds(5), task::Interruptible::No);

        ASSERT_OK(engine.revoke_cap(SERVER_DOMAIN, server_cap, CapToken::Invalid));
        ASSERT_OK(t2->join(&retcode, time::Deadline::at(time::SteadyClock::now() + Seconds(3))));
        EXPECT_EQ(Status::Cancelled, cancel_case.status.load(std::memory_order_acquire));
    }

    KTEST(EventRing, CapImportVmoAndRingBridge) {
        ScopedDomainCleanup const cleanup{CLIENT_DOMAIN, SERVER_DOMAIN};
        auto &engine = KernelRingEngine::global();

        CapToken server_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> server_vmo;
        Rights server_rights = Rights::None;
        KernelRingEngine::SharedPage *server_page = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &server_cap,
                                     &server_vmo, &server_rights, &server_page));

        auto const ring_vmo_arc = server_vmo.dispatcher()->vmo();
        constexpr auto FULL_IMPORT_RIGHTS =
            CapRights::Receive | CapRights::Send | CapRights::Mint | CapRights::Grant;

        // Manage authority over an EventRing cannot be escalated via VMO handle import, and
        // importing an EventRing VMO requires Read|Write|Map on the bootstrap handle.
        EXPECT_EQ(Status::AccessDenied,
                  engine.precheck_import_vmo(ring_vmo_arc, server_rights, CapRights::Manage));
        EXPECT_EQ(Status::AccessDenied,
                  engine.precheck_import_vmo(ring_vmo_arc, Rights::Read | Rights::Map,
                                             CapRights::Receive));

        CapToken worker_ring_cap = CapToken::Invalid;
        ASSERT_OK(engine.import_vmo(CLIENT_DOMAIN, ring_vmo_arc, server_rights, FULL_IMPORT_RIGHTS,
                                    &worker_ring_cap));
        ASSERT_OK(engine.validate_enter_cap(CLIENT_DOMAIN, worker_ring_cap));

        // Non-ring VMOs import as FrameObject capabilities bounded by the handle's Read/Write/Exec.
        KernelHandle<VmoDispatcher> vault_vmo;
        Rights vault_rights = Rights::None;
        ASSERT_OK(VmoDispatcher::create_paged(EVENT_RING_VMO_BYTES, vault_vmo, vault_rights));
        EXPECT_EQ(Status::AccessDenied,
                  engine.precheck_import_vmo(vault_vmo.dispatcher()->vmo(), Rights::Read,
                                             CapRights::Read | CapRights::Write));

        CapToken imported_frame = CapToken::Invalid;
        ASSERT_OK(engine.import_vmo(
            CLIENT_DOMAIN, vault_vmo.dispatcher()->vmo(), Rights::Read | Rights::Write,
            CapRights::Read | CapRights::Write | CapRights::Grant, &imported_frame));
        ustl::Arc<mm::VmObject> resolved;
        CapRights resolved_rights = CapRights::None;
        ASSERT_OK(engine.resolve_frame_vmo(CLIENT_DOMAIN, imported_frame,
                                           CapRights::Read | CapRights::Write, &resolved,
                                           &resolved_rights));
        EXPECT_EQ(CapRights::Read | CapRights::Write | CapRights::Grant, resolved_rights);

        // Once CLIENT_DOMAIN imports Receive authority on server_vmo, in-band CapTransfer sent by
        // SERVER_DOMAIN lands in CLIENT_DOMAIN's capability table (and requires Grant).
        CapToken sup_ring_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> sup_ring_vmo;
        Rights sup_ring_rights = Rights::None;
        KernelRingEngine::SharedPage *sup_ring_page = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &sup_ring_cap,
                                     &sup_ring_vmo, &sup_ring_rights, &sup_ring_page));

        CapToken no_grant_hw = CapToken::Invalid;
        ASSERT_OK(engine.create_virtual_hw_token(SERVER_DOMAIN, CapRights::Receive, &no_grant_hw));
        CapToken grantable_hw = CapToken::Invalid;
        ASSERT_OK(engine.create_virtual_hw_token(
            SERVER_DOMAIN, CapRights::Receive | CapRights::Grant, &grantable_hw));

        ::event_ring::MappedRingEndpoint sup_ep{*sup_ring_page, sup_ring_cap};
        ::event_ring::MappedRingEndpoint worker_ep{*server_page, worker_ring_cap};

        // Without Grant, delegating to a ring whose active receiver is CLIENT_DOMAIN is refused.
        ASSERT_TRUE(sup_ep
                        .push_sq(::event_ring::SubmissionEntry::make_cap_transfer_one_way(
                            ::event_ring::slot_from_token(server_cap),
                            ::event_ring::CapTransferDesc{
                                .cap_slot = ::event_ring::slot_from_token(no_grant_hw),
                                .rights_mask = ecs_cap::Rights::Receive,
                                .expected_kind = ecs_cap::PrimitiveKind::HwToken,
                            },
                            /*ordinal=*/55, /*correlation_id=*/1))
                        .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, sup_ring_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(0u, submitted);

        // With Grant, the delegated HwToken is installed in CLIENT_DOMAIN and binds cleanly!
        ASSERT_TRUE(sup_ep
                        .push_sq(::event_ring::SubmissionEntry::make_cap_transfer_one_way(
                            ::event_ring::slot_from_token(server_cap),
                            ::event_ring::CapTransferDesc{
                                .cap_slot = ::event_ring::slot_from_token(grantable_hw),
                                .rights_mask = ecs_cap::Rights::Receive,
                                .expected_kind = ecs_cap::PrimitiveKind::HwToken,
                            },
                            /*ordinal=*/56, /*correlation_id=*/2))
                        .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, sup_ring_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        ecs_cap::CapSlotId worker_hw_slot{};
        ASSERT_TRUE(worker_ep
                        .drain_cq(16,
                                  [&](::event_ring::CompletionEntry const &cqe) {
                                      auto const xfer = cqe.read_cap_transfer();
                                      ASSERT_TRUE(xfer.has_value());
                                      worker_hw_slot = xfer->cap_slot;
                                  })
                        .has_value());
        ASSERT_TRUE(worker_hw_slot.alive());
        ASSERT_TRUE(worker_ep
                        .push_sq(::event_ring::SubmissionEntry::make_hw_bind(
                            worker_hw_slot, worker_ep.slot(), 0x99ull))
                        .has_value());
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, worker_ring_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);
    }

    KTEST(EventRing, PhysicalAndVirtualHwTokenSqeLifecycle) {
        ScopedDomainCleanup const cleanup{CLIENT_DOMAIN, SERVER_DOMAIN};
        auto &engine = KernelRingEngine::global();

        CapToken ring_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> ring_vmo;
        Rights ring_rights = Rights::None;
        KernelRingEngine::SharedPage *ring_page = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &ring_cap, &ring_vmo,
                                     &ring_rights, &ring_page));
        ::event_ring::MappedRingEndpoint ep{*ring_page, ring_cap};

        // 1. Virtual HwToken: pre-bind coalescing, Bind flush, in-flight coalescing, and Ack.
        CapToken virt_hw = CapToken::Invalid;
        ASSERT_OK(engine.create_virtual_hw_token(
            SERVER_DOMAIN,
            CapRights::Receive | CapRights::Send | CapRights::Grant | CapRights::Manage, &virt_hw));
        auto const virt_slot = ::event_ring::slot_from_token(virt_hw);

        ASSERT_TRUE(ep.push_sq(::event_ring::SubmissionEntry::make_hw_trigger(virt_slot, 1111ull))
                        .has_value());
        ASSERT_TRUE(
            ep.push_sq(::event_ring::SubmissionEntry::make_hw_bind(virt_slot, ep.slot(), 0x77ull))
                .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(2u, submitted);
        EXPECT_EQ(1u, cq_ready);

        u64 seen_vec = 0;
        u64 seen_ts = 0;
        ASSERT_TRUE(ep.drain_cq(16, [&](::event_ring::CompletionEntry const &cqe) {
                          EXPECT_EQ(::event_ring::CompletionKind::IrqFired, cqe.kind);
                          seen_vec = cqe.sender_badge;
                          seen_ts = cqe.read_inline<u64>().value_or(0u);
                      }).has_value());
        EXPECT_EQ(0x77ull, seen_vec);
        EXPECT_EQ(1111ull, seen_ts);

        // Two triggers while in-flight coalesce into the earlier timestamp until Ack arrives.
        ASSERT_TRUE(ep.push_sq(::event_ring::SubmissionEntry::make_hw_trigger(virt_slot, 2222ull))
                        .has_value());
        ASSERT_TRUE(ep.push_sq(::event_ring::SubmissionEntry::make_hw_trigger(virt_slot, 3333ull))
                        .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(2u, submitted);
        EXPECT_EQ(0u, cq_ready);

        ASSERT_TRUE(ep.push_sq(::event_ring::SubmissionEntry::make_hw_ack(virt_slot)).has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(1u, cq_ready);
        seen_ts = 0;
        ASSERT_TRUE(ep.drain_cq(16, [&](::event_ring::CompletionEntry const &cqe) {
                          seen_ts = cqe.read_inline<u64>().value_or(0u);
                      }).has_value());
        EXPECT_EQ(2222ull, seen_ts);

        ASSERT_TRUE(ep.push_sq(::event_ring::SubmissionEntry::make_hw_ack(virt_slot)).has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(0u, cq_ready);

        // 2. Physical HwToken on ISA_IRQ_SERIAL2: Oneshot level-triggered IO-APIC masking, Ack
        // unmasking via finalize_oneshot, and restoration to platform default Edge+Masked.
        auto const timer_line = platform::isa_irq_line(ISA_IRQ_PIT);
        auto const free_line = platform::isa_irq_line(ISA_IRQ_SERIAL2);
        CapToken bad_hw = CapToken::Invalid;
        EXPECT_EQ(Status::AccessDenied,
                  engine.create_physical_hw_token(SERVER_DOMAIN, timer_line, CapRights::Receive,
                                                  &bad_hw));
        EXPECT_EQ(Status::AccessDenied,
                  engine.create_physical_hw_token(SERVER_DOMAIN, free_line,
                                                  CapRights::Receive | CapRights::Send, &bad_hw));

        CapToken phys_hw = CapToken::Invalid;
        ASSERT_OK(engine.create_physical_hw_token(
            SERVER_DOMAIN, free_line, CapRights::Receive | CapRights::Manage, &phys_hw));
        auto const phys_slot = ::event_ring::slot_from_token(phys_hw);

        ASSERT_TRUE(ep.push_sq(::event_ring::SubmissionEntry::make_hw_bind(
                                   phys_slot, ep.slot(), 0x33ull,
                                   std::to_underlying(InterruptOptions::ModeLevelHigh)))
                        .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, submitted);
        auto mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(mask_state.is_ok() && !*mask_state);

        // Dispatch two hard interrupts before Ack: first delivers CQE and holds line masked; second
        // coalesces while keeping line masked.
        {
            task::AutoPreemptDisabler const no_preemption;
            EXPECT_EQ(irq::IrqReturn::WakeThread, irq::handle_irq_for_test(free_line));
        }
        mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(mask_state.is_ok() && *mask_state);
        {
            task::AutoPreemptDisabler const no_preemption;
            EXPECT_EQ(irq::IrqReturn::WakeThread, irq::handle_irq_for_test(free_line));
        }

        u32 phys_cqe_count = 0;
        ASSERT_TRUE(ep.drain_cq(16, [&](::event_ring::CompletionEntry const &cqe) {
                          EXPECT_EQ(::event_ring::CompletionKind::IrqFired, cqe.kind);
                          EXPECT_EQ(0x33ull, cqe.sender_badge);
                          EXPECT_GT(cqe.read_inline<u64>().value_or(0u), 0ull);
                          ++phys_cqe_count;
                      }).has_value());
        EXPECT_EQ(1u, phys_cqe_count);

        // First Ack flushes the coalesced interrupt and keeps the level line masked.
        ASSERT_TRUE(ep.push_sq(::event_ring::SubmissionEntry::make_hw_ack(phys_slot)).has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(1u, cq_ready);
        mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(mask_state.is_ok() && *mask_state);
        ASSERT_TRUE(ep.drain_cq(16, [](::event_ring::CompletionEntry const &) {}).has_value());

        // Second Ack with nothing pending calls finalize_oneshot and unmasks the physical line.
        ASSERT_TRUE(ep.push_sq(::event_ring::SubmissionEntry::make_hw_ack(phys_slot)).has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, submitted);
        mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(mask_state.is_ok() && !*mask_state);

        // Unbind and restore free_line to Edge + ActiveHigh + Masked for subsequent IRQ suites.
        ASSERT_TRUE(
            ep.push_sq(::event_ring::SubmissionEntry::make_hw_unbind(phys_slot)).has_value());
        ASSERT_TRUE(ep.push_sq(::event_ring::SubmissionEntry::make_hw_bind(
                                   phys_slot, ep.slot(), 0x33ull,
                                   std::to_underlying(InterruptOptions::ModeEdgeHigh)))
                        .has_value());
        ASSERT_TRUE(
            ep.push_sq(::event_ring::SubmissionEntry::make_hw_unbind(phys_slot)).has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 16, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(3u, submitted);
        ASSERT_OK(engine.revoke_cap(SERVER_DOMAIN, phys_hw, CapToken::Invalid));

        auto const restored_mode = irq::trigger_mode(free_line);
        mask_state = irq::is_masked_for_test(free_line);
        EXPECT_TRUE(restored_mode.is_ok() && *restored_mode == irq::TriggerMode::Edge);
        EXPECT_TRUE(mask_state.is_ok() && *mask_state);
    }

    KTEST(EventRing, EndpointMpmcWorkersHotRebindAndMultiPageCapacity) {
        ScopedDomainCleanup const cleanup{CLIENT_DOMAIN, SERVER_DOMAIN};
        auto &engine = KernelRingEngine::global();

        CapToken ep_cap = CapToken::Invalid;
        ASSERT_OK(engine.create_endpoint(SERVER_DOMAIN, EndpointCreateOptions::None, &ep_cap));
        ASSERT_NE(CapToken::Invalid, ep_cap);

        // Allocate two 64-entry (3-page contiguous 12 KiB VMO) worker rings + one control ring.
        CapToken w0_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> w0_vmo;
        Rights w0_rights = Rights::None;
        KernelRingEngine::SharedPage *w0_base = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::Cap64, &w0_cap, &w0_vmo,
                                     &w0_rights, &w0_base));
        EXPECT_EQ(ring_vmo_bytes_for_capacity(64), w0_vmo.dispatcher()->size());

        CapToken w1_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> w1_vmo;
        Rights w1_rights = Rights::None;
        KernelRingEngine::SharedPage *w1_base = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::Cap64, &w1_cap, &w1_vmo,
                                     &w1_rights, &w1_base));

        CapToken client_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> client_vmo;
        Rights client_rights = Rights::None;
        KernelRingEngine::SharedPage *client_base = nullptr;
        ASSERT_OK(engine.create_ring(CLIENT_DOMAIN, RingCreateOptions::Cap64, &client_cap,
                                     &client_vmo, &client_rights, &client_base));

        ::event_ring::DynamicMappedRing w0_ring{w0_base, 64, w0_cap};
        ::event_ring::DynamicMappedRing w1_ring{w1_base, 64, w1_cap};
        ::event_ring::DynamicMappedRing client_ring{client_base, 64, client_cap};

        // Attach both worker rings to the logical Endpoint via SQEs.
        auto const ep_slot = ::event_ring::slot_from_token(ep_cap);
        ASSERT_TRUE(w0_ring
                        .push_sq(::event_ring::SubmissionEntry::make_endpoint_attach(
                            ep_slot, w0_ring.slot()))
                        .has_value());
        ASSERT_TRUE(w0_ring
                        .push_sq(::event_ring::SubmissionEntry::make_endpoint_attach(
                            ep_slot, w1_ring.slot()))
                        .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, w0_cap, 8, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(2u, submitted);

        // Grant two badged client capabilities whose low bits hash to worker 0 and worker 1.
        CapToken c_even = CapToken::Invalid;
        CapToken c_odd = CapToken::Invalid;
        ASSERT_OK(engine.grant_cap(SERVER_DOMAIN, ep_cap, CapRights::Send, /*badge=*/0x200ull,
                                   CLIENT_DOMAIN, &c_even));
        ASSERT_OK(engine.grant_cap(SERVER_DOMAIN, ep_cap, CapRights::Send, /*badge=*/0x201ull,
                                   CLIENT_DOMAIN, &c_odd));

        // Push 20 pipelined requests (> 16 default capacity, exercising Cap64!) across both badges.
        for (u32 i = 0; i < 20; ++i) {
            auto const dst_tok = ((i & 1u) == 0u) ? c_even : c_odd;
            ASSERT_TRUE(
                client_ring
                    .push_sq(::event_ring::SubmissionEntry::make_send(
                        ::event_ring::slot_from_token(dst_tok), client_ring.slot(),
                        /*ordinal=*/400, /*correlation_id=*/i + 1u, EchoReq{.lhs = i, .rhs = 100}))
                    .has_value());
        }
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 32, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(20u, submitted);

        u32 w0_count = 0;
        u32 w1_count = 0;
        auto service_worker = [&](::event_ring::DynamicMappedRing &w_ring, CapToken const w_cap,
                                  u32 &counter) {
            auto const drained = w_ring.drain_cq(32, [&](::event_ring::CompletionEntry const &cqe) {
                ++counter;
                auto const req = cqe.read_inline<EchoReq>().value_or(EchoReq{});
                EXPECT_TRUE(
                    w_ring
                        .push_sq(::event_ring::SubmissionEntry::make_reply(
                            cqe.reply_token, cqe.ordinal, cqe.correlation_id,
                            EchoResp{.sum = req.lhs + req.rhs, .echoed_badge = cqe.sender_badge}))
                        .has_value());
            });
            ASSERT_TRUE(drained.has_value());
            u32 w_sub = 0;
            u32 w_rdy = 0;
            ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, w_cap, 32, RingEnterOptions::None, &w_sub,
                                        &w_rdy));
            EXPECT_EQ(*drained, w_sub);
        };
        service_worker(w0_ring, w0_cap, w0_count);
        service_worker(w1_ring, w1_cap, w1_count);
        EXPECT_EQ(10u, w0_count);
        EXPECT_EQ(10u, w1_count);

        u32 replies_seen = 0;
        ASSERT_TRUE(client_ring
                        .drain_cq(32,
                                  [&](::event_ring::CompletionEntry const &cqe) {
                                      EXPECT_EQ(::event_ring::CompletionKind::RpcResponse,
                                                cqe.kind);
                                      ++replies_seen;
                                  })
                        .has_value());
        EXPECT_EQ(20u, replies_seen);

        // Simulate worker crash / replacement: detach w1, revoke w0, attach a fresh w2 ring, and
        // verify existing client capabilities route seamlessly to w2 without re-granting!
        ASSERT_TRUE(w0_ring
                        .push_sq(::event_ring::SubmissionEntry::make_endpoint_detach(
                            ep_slot, w1_ring.slot()))
                        .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, w0_cap, 4, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, submitted);
        ASSERT_OK(engine.revoke_cap(SERVER_DOMAIN, w0_cap, CapToken::Invalid));

        CapToken w2_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> w2_vmo;
        Rights w2_rights = Rights::None;
        KernelRingEngine::SharedPage *w2_base = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &w2_cap, &w2_vmo,
                                     &w2_rights, &w2_base));
        ::event_ring::MappedRingEndpoint w2_ep{*w2_base, w2_cap};
        ASSERT_TRUE(
            w2_ep
                .push_sq(::event_ring::SubmissionEntry::make_endpoint_attach(ep_slot, w2_ep.slot()))
                .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, w2_cap, 4, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, submitted);

        ASSERT_TRUE(client_ring
                        .push_sq(::event_ring::SubmissionEntry::make_one_way(
                            ::event_ring::slot_from_token(c_odd), /*ordinal=*/401,
                            /*correlation_id=*/99, u64{0xCAFEull}))
                        .has_value());
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 4, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        u64 hot_rebound_badge = 0;
        ASSERT_TRUE(w2_ep
                        .drain_cq(8,
                                  [&](::event_ring::CompletionEntry const &cqe) {
                                      hot_rebound_badge = cqe.sender_badge;
                                  })
                        .has_value());
        EXPECT_EQ(0x201ull, hot_rebound_badge);
    }

    struct WaitSendArgs {
        KoId domain = 0;
        CapToken ring_cap = CapToken::Invalid;
        sync::Event started{};
        std::atomic<u32> submitted{0};
        std::atomic<Status> status{Status::InternalError};
    };

    auto ring_wait_send_thread(void *const arg) -> i32 {
        auto &w = *static_cast<WaitSendArgs *>(arg);
        u32 sub = 0;
        u32 rdy = 0;
        w.started.signal();
        auto const st = KernelRingEngine::global().enter_ring(
            w.domain, w.ring_cap, /*max_submit=*/16, RingEnterOptions::WaitSend, INSTANT_INFINITE,
            &sub, &rdy);
        w.submitted.store(sub, std::memory_order_relaxed);
        w.status.store(st, std::memory_order_release);
        return 0;
    }

    KTEST(EventRing, ReservedAsyncIrqUnderRpcFloodInPlaceBackpressureAndWaitSend) {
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

        CapToken client_send = CapToken::Invalid;
        ASSERT_OK(engine.grant_cap(SERVER_DOMAIN, server_cap, CapRights::Send, 0x700ull,
                                   CLIENT_DOMAIN, &client_send));

        CapToken virt_hw = CapToken::Invalid;
        ASSERT_OK(engine.create_virtual_hw_token(
            SERVER_DOMAIN, CapRights::Receive | CapRights::Send | CapRights::Manage, &virt_hw));

        ::event_ring::MappedRingEndpoint server_ep{*server_page, server_cap};
        ::event_ring::MappedRingEndpoint client_ep{*client_page, client_cap};

        // Bind 1 Oneshot HwToken onto the 16-slot server ring -> 1 reserved async slot, leaving
        // exactly 15 unreserved user RPC slots.
        auto const hw_slot = ::event_ring::slot_from_token(virt_hw);
        ASSERT_TRUE(server_ep
                        .push_sq(::event_ring::SubmissionEntry::make_hw_bind(
                            hw_slot, server_ep.slot(), 0x88ull))
                        .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 4, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);

        // Deadline timeout check on an empty CQ with RingEnterOptions::Wait.
        auto const past_deadline = static_cast<Instant>(
            (time::SteadyClock::now() + Milliseconds(2)).time_since_epoch().count());
        EXPECT_EQ(Status::TimeOut,
                  engine.enter_ring(SERVER_DOMAIN, server_cap, 0, RingEnterOptions::Wait,
                                    past_deadline, &submitted, &cq_ready));

        // Client floods all 16 SQ slots toward server_ring.
        for (u32 i = 0; i < EVENT_RING_CAPACITY; ++i) {
            ASSERT_TRUE(client_ep
                            .push_sq(::event_ring::SubmissionEntry::make_one_way(
                                ::event_ring::slot_from_token(client_send), /*ordinal=*/500,
                                /*correlation_id=*/i + 1u, static_cast<u64>(i + 10u)))
                            .has_value());
        }
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 16, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        // Exactly 15 user RPCs fit; the 16th remains intact in place at client sq_ctrl.head!
        EXPECT_EQ(15u, submitted);
        EXPECT_EQ(15u, client_page->sq_ctrl.head.load(std::memory_order_acquire));
        EXPECT_EQ(16u, client_page->sq_ctrl.tail.load(std::memory_order_acquire));

        // Non-blocking / immediate-deadline WaitSend times out while preserving the 16th SQE.
        EXPECT_EQ(Status::TimeOut,
                  engine.enter_ring(CLIENT_DOMAIN, client_cap, 16, RingEnterOptions::WaitSend,
                                    /*deadline=*/0, &submitted, &cq_ready));
        EXPECT_EQ(0u, submitted);
        EXPECT_EQ(15u, client_page->sq_ctrl.head.load(std::memory_order_acquire));

        // Fire the bound HwToken while user RPCs have 100% saturated their 15-slot quota: the IRQ
        // MUST land in its pre-reserved 16th CQ slot with zero dropped interrupts!
        ASSERT_TRUE(
            server_ep
                .push_sq(::event_ring::SubmissionEntry::make_hw_trigger(hw_slot, 0x9999'1234ull))
                .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 4, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(16u, cq_ready);

        // Spawn a sender thread blocked in WaitSend waiting for server CQ room.
        WaitSendArgs ws{.domain = CLIENT_DOMAIN, .ring_cap = client_cap};
        auto *const sender =
            Thread::spawn("er-wait-send", &ring_wait_send_thread, &ws, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(sender);
        auto _ = sender->resume();
        ASSERT_OK(ws.started.wait());
        auto _ = Thread::Current::sleep_for(Milliseconds(5), task::Interruptible::No);

        // Server drains all 16 CQEs (15 RPCs + 1 IrqFired) and re-enters kernel to wake WaitSend!
        u32 rpc_seen = 0;
        u32 irq_seen = 0;
        ASSERT_TRUE(server_ep
                        .drain_cq(16,
                                  [&](::event_ring::CompletionEntry const &cqe) {
                                      if (cqe.kind == ::event_ring::CompletionKind::IrqFired) {
                                          EXPECT_EQ(0x88ull, cqe.sender_badge);
                                          EXPECT_EQ(0x9999'1234ull,
                                                    cqe.read_inline<u64>().value_or(0u));
                                          ++irq_seen;
                                      } else {
                                          ++rpc_seen;
                                      }
                                  })
                        .has_value());
        EXPECT_EQ(15u, rpc_seen);
        EXPECT_EQ(1u, irq_seen);
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 0, RingEnterOptions::None,
                                    &submitted, &cq_ready));

        i32 retcode = 0;
        ASSERT_OK(
            sender->join(&retcode, time::Deadline::at(time::SteadyClock::now() + Seconds(3))));
        EXPECT_EQ(Status::Ok, ws.status.load(std::memory_order_acquire));
        EXPECT_EQ(1u, ws.submitted.load(std::memory_order_relaxed));
        EXPECT_EQ(16u, client_page->sq_ctrl.head.load(std::memory_order_acquire));

        u64 last_val = 0;
        ASSERT_TRUE(server_ep
                        .drain_cq(4,
                                  [&](::event_ring::CompletionEntry const &cqe) {
                                      last_val = cqe.read_inline<u64>().value_or(0u);
                                  })
                        .has_value());
        EXPECT_EQ(25ull, last_val);
    }

    KTEST(EventRing, TimerTokenSignalTokenAndAtomicSqeChain) {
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

        ::event_ring::MappedRingEndpoint server_ep{*server_page, server_cap};
        ::event_ring::MappedRingEndpoint client_ep{*client_page, client_cap};

        // 1. TimerToken: ArmAbsolute fires CompletionKind::TimerExpired; Arm + Cancel disarms.
        CapToken timer_cap = CapToken::Invalid;
        ASSERT_OK(engine.create_timer_token(SERVER_DOMAIN, CapRights::Receive | CapRights::Manage,
                                            &timer_cap));
        auto const timer_slot = ::event_ring::slot_from_token(timer_cap);
        auto const fire_at = static_cast<Instant>(
            (time::SteadyClock::now() + Milliseconds(4)).time_since_epoch().count());
        auto const wait_limit = static_cast<Instant>(
            (time::SteadyClock::now() + Seconds(2)).time_since_epoch().count());

        ASSERT_TRUE(server_ep
                        .push_sq(::event_ring::SubmissionEntry::make_timer_arm(
                            timer_slot, server_ep.slot(), /*timer_badge=*/0x5150ull, fire_at))
                        .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 4, RingEnterOptions::Wait,
                                    wait_limit, &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(1u, cq_ready);

        u64 timer_badge_seen = 0;
        u64 timer_ts_seen = 0;
        ASSERT_TRUE(server_ep
                        .drain_cq(4,
                                  [&](::event_ring::CompletionEntry const &cqe) {
                                      EXPECT_EQ(::event_ring::CompletionKind::TimerExpired,
                                                cqe.kind);
                                      timer_badge_seen = cqe.sender_badge;
                                      timer_ts_seen = cqe.read_inline<u64>().value_or(0u);
                                  })
                        .has_value());
        EXPECT_EQ(0x5150ull, timer_badge_seen);
        EXPECT_GE(timer_ts_seen, static_cast<u64>(fire_at));

        auto const far_future = static_cast<Instant>(
            (time::SteadyClock::now() + Seconds(30)).time_since_epoch().count());
        ASSERT_TRUE(server_ep
                        .push_sq(::event_ring::SubmissionEntry::make_timer_arm(
                            timer_slot, server_ep.slot(), 0x5151ull, far_future))
                        .has_value());
        ASSERT_TRUE(server_ep.push_sq(::event_ring::SubmissionEntry::make_timer_cancel(timer_slot))
                        .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 4, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(2u, submitted);
        EXPECT_EQ(0u, cq_ready);

        // 2. SignalToken: watch a live Dispatcher for Signals::PeerClosed -> SignalObserved CQE.
        KernelHandle<object::ChannelDispatcher> ch_a;
        KernelHandle<object::ChannelDispatcher> ch_b;
        Rights ch_rights = Rights::None;
        ASSERT_OK(object::ChannelDispatcher::create(&ch_a, &ch_b, &ch_rights));
        auto const watched_koid = ch_b.dispatcher()->koid();

        CapToken sig_cap = CapToken::Invalid;
        ASSERT_OK(engine.create_signal_token(SERVER_DOMAIN, ch_b.dispatcher(), Signals::PeerClosed,
                                             CapRights::Receive | CapRights::Manage, &sig_cap));
        auto const sig_slot = ::event_ring::slot_from_token(sig_cap);
        ASSERT_TRUE(server_ep
                        .push_sq(::event_ring::SubmissionEntry::make_signal_bind(
                            sig_slot, server_ep.slot(), /*signal_badge=*/0xDEAD'0001ull))
                        .has_value());
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 4, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(0u, cq_ready);

        // Simulate peer handle closure -> raises Signals::PeerClosed on ch_b -> posts SignalObserved!
        ch_a.dispatcher()->on_zero_handles();
        ch_a.reset(ustl::Arc<object::ChannelDispatcher>());

        ::event_ring::SignalObservedPayload sig_payload{};
        u64 sig_badge_seen = 0;
        ASSERT_TRUE(
            server_ep
                .drain_cq(4,
                          [&](::event_ring::CompletionEntry const &cqe) {
                              EXPECT_EQ(::event_ring::CompletionKind::SignalObserved, cqe.kind);
                              sig_badge_seen = cqe.sender_badge;
                              sig_payload =
                                  cqe.read_inline<::event_ring::SignalObservedPayload>().value_or(
                                      ::event_ring::SignalObservedPayload{});
                          })
                .has_value());
        EXPECT_EQ(0xDEAD'0001ull, sig_badge_seen);
        EXPECT_NE(0u, sig_payload.asserted_signals & std::to_underlying(Signals::PeerClosed));
        EXPECT_EQ(0u, sig_payload.canceled);
        EXPECT_EQ(static_cast<i64>(watched_koid), sig_payload.aux_code);

        // 3. SQE_FLAG_CHAIN: all-or-nothing multi-capability transaction.
        CapToken client_to_server = CapToken::Invalid;
        ASSERT_OK(engine.grant_cap(SERVER_DOMAIN, server_cap, CapRights::Send, 0xCA77ull,
                                   CLIENT_DOMAIN, &client_to_server));

        KernelHandle<VmoDispatcher> vmo1;
        KernelHandle<VmoDispatcher> vmo2;
        Rights r1 = Rights::None;
        Rights r2 = Rights::None;
        ASSERT_OK(VmoDispatcher::create_paged(EVENT_RING_VMO_BYTES, vmo1, r1));
        ASSERT_OK(VmoDispatcher::create_paged(EVENT_RING_VMO_BYTES, vmo2, r2));
        CapToken f1 = CapToken::Invalid;
        CapToken f2 = CapToken::Invalid;
        ASSERT_OK(engine.register_frame_vmo(CLIENT_DOMAIN, vmo1.dispatcher()->vmo(),
                                            CapRights::Read | CapRights::Write | CapRights::Grant,
                                            &f1));
        ASSERT_OK(engine.register_frame_vmo(CLIENT_DOMAIN, vmo2.dispatcher()->vmo(),
                                            CapRights::Read | CapRights::Write | CapRights::Grant,
                                            &f2));

        // Chain [good f1 (CHAIN), bogus slot]: entire transaction MUST roll back (0 CQEs!).
        ASSERT_TRUE(client_ep
                        .push_sq(::event_ring::SubmissionEntry::make_cap_transfer_one_way(
                                     ::event_ring::slot_from_token(client_to_server),
                                     ::event_ring::CapTransferDesc{
                                         .cap_slot = ::event_ring::slot_from_token(f1),
                                         .rights_mask = ecs_cap::Rights::Read,
                                         .expected_kind = ecs_cap::PrimitiveKind::FrameObject,
                                         .tag = 1u,
                                     },
                                     /*ordinal=*/600, /*correlation_id=*/1)
                                     .with_chain())
                        .has_value());
        ASSERT_TRUE(client_ep
                        .push_sq(::event_ring::SubmissionEntry::make_cap_transfer_one_way(
                            ::event_ring::slot_from_token(client_to_server),
                            ::event_ring::CapTransferDesc{
                                .cap_slot = ecs_cap::CapSlotId{.index = 99, .generation = 99},
                                .rights_mask = ecs_cap::Rights::Read,
                                .expected_kind = ecs_cap::PrimitiveKind::FrameObject,
                                .tag = 2u,
                            },
                            /*ordinal=*/600, /*correlation_id=*/2))
                        .has_value());
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 8, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(0u, submitted);
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, server_cap, 0, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(0u, cq_ready);

        // Chain [good f1 (CHAIN), good f2]: both commit atomically in order!
        ASSERT_TRUE(client_ep
                        .push_sq(::event_ring::SubmissionEntry::make_cap_transfer_one_way(
                                     ::event_ring::slot_from_token(client_to_server),
                                     ::event_ring::CapTransferDesc{
                                         .cap_slot = ::event_ring::slot_from_token(f1),
                                         .rights_mask = ecs_cap::Rights::Read,
                                         .expected_kind = ecs_cap::PrimitiveKind::FrameObject,
                                         .tag = 11u,
                                     },
                                     /*ordinal=*/601, /*correlation_id=*/11)
                                     .with_chain())
                        .has_value());
        ASSERT_TRUE(client_ep
                        .push_sq(::event_ring::SubmissionEntry::make_cap_transfer_one_way(
                            ::event_ring::slot_from_token(client_to_server),
                            ::event_ring::CapTransferDesc{
                                .cap_slot = ::event_ring::slot_from_token(f2),
                                .rights_mask = ecs_cap::Rights::Read | ecs_cap::Rights::Write,
                                .expected_kind = ecs_cap::PrimitiveKind::FrameObject,
                                .tag = 22u,
                            },
                            /*ordinal=*/601, /*correlation_id=*/22))
                        .has_value());
        ASSERT_OK(engine.enter_ring(CLIENT_DOMAIN, client_cap, 8, RingEnterOptions::None,
                                    &submitted, &cq_ready));
        EXPECT_EQ(2u, submitted);

        u32 xfer_tags = 0;
        ASSERT_TRUE(server_ep
                        .drain_cq(8,
                                  [&](::event_ring::CompletionEntry const &cqe) {
                                      auto const xfer = cqe.read_cap_transfer();
                                      ASSERT_TRUE(xfer.has_value());
                                      xfer_tags = xfer_tags * 100u + xfer->tag;
                                  })
                        .has_value());
        EXPECT_EQ(1122u, xfer_tags);
    }

    KTEST(EventRing, PhysicalHwTokenImmediateExclusivityAndSessionOneshotLifecycle) {
        ScopedDomainCleanup const cleanup{CLIENT_DOMAIN, SERVER_DOMAIN};
        auto &engine = KernelRingEngine::global();

        // 1. Physical HwToken claims exclusive line ownership at creation time (AlreadyBound on
        // concurrent claim, released upon revoke_cap).
        auto const free_line = platform::isa_irq_line(ISA_IRQ_SERIAL2);
        if (free_line != VIrqNum::Invalid && !irq::is_kernel_owned(free_line)) {
            CapToken hw1 = CapToken::Invalid;
            CapToken hw2 = CapToken::Invalid;
            ASSERT_OK(engine.create_physical_hw_token(
                SERVER_DOMAIN, free_line, CapRights::Receive | CapRights::Manage, &hw1));
            EXPECT_EQ(Status::AlreadyBound,
                      engine.create_physical_hw_token(
                          CLIENT_DOMAIN, free_line, CapRights::Receive | CapRights::Manage, &hw2));
            ASSERT_OK(engine.revoke_cap(SERVER_DOMAIN, hw1, CapToken::Invalid));
            ASSERT_OK(engine.create_physical_hw_token(
                CLIENT_DOMAIN, free_line, CapRights::Receive | CapRights::Manage, &hw2));
            ASSERT_OK(engine.revoke_cap(CLIENT_DOMAIN, hw2, CapToken::Invalid));
        }

        // 2. Session creation, cross-domain transfer, Oneshot EventRing SessionReady delivery,
        // zero-syscall Suspend/Rearm, and domain-exit PeerClosed propagation.
        ours::Uandle s_client = ours::Uandle::Invalid;
        ours::Uandle s_server_in_client = ours::Uandle::Invalid;
        ASSERT_OK(engine.create_session(CLIENT_DOMAIN, SessionCreateOptions::None, &s_client,
                                        &s_server_in_client));
        EXPECT_TRUE(ours::is_cap_uandle(s_client));
        EXPECT_TRUE(ours::is_cap_uandle(s_server_in_client));

        ecs_cap::Capability extracted{};
        bool had_grant = false;
        ASSERT_OK(engine.extract_cap_for_transfer(
            CLIENT_DOMAIN, ours::uandle_to_cap(s_server_in_client), &extracted, &had_grant));
        EXPECT_TRUE(had_grant);
        CapToken server_sess_tok = CapToken::Invalid;
        ASSERT_OK(
            engine.install_extracted_cap(SERVER_DOMAIN, {}, extracted, &server_sess_tok, nullptr));
        auto const s_server = ours::cap_to_uandle(server_sess_tok);

        CapToken ring_cap = CapToken::Invalid;
        KernelHandle<VmoDispatcher> ring_vmo;
        Rights ring_rights = Rights::None;
        KernelRingEngine::SharedPage *ring_page = nullptr;
        ASSERT_OK(engine.create_ring(SERVER_DOMAIN, RingCreateOptions::None, &ring_cap, &ring_vmo,
                                     &ring_rights, &ring_page));
        ::event_ring::MappedRingEndpoint server_ring{*ring_page, ring_cap};

        // Bind server Session half to server_ring watching Readable | PeerClosed.
        auto const watch_mask = std::to_underlying(Signals::Readable | Signals::PeerClosed);
        ASSERT_TRUE(server_ring
                        .push_sq(::event_ring::SubmissionEntry::make_session_bind(
                            ::event_ring::slot_from_token(server_sess_tok), server_ring.slot(),
                            0xABCDull, watch_mask))
                        .has_value());
        u32 submitted = 0;
        u32 cq_ready = 0;
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 4, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, submitted);
        EXPECT_EQ(0u, cq_ready);

        Signals observed = Signals::None;
        EXPECT_EQ(Status::TimeOut,
                  engine.wait_session_one(SERVER_DOMAIN, server_sess_tok,
                                          Signals::Readable | Signals::PeerClosed, 0, &observed));
        EXPECT_EQ(Signals::Writable, observed);

        // Reclaiming CLIENT_DOMAIN closes s_client and delivers SessionReady(PeerClosed) to
        // SERVER_DOMAIN's armed EventRing while keeping s_server valid in SERVER_DOMAIN!
        engine.reclaim_domain(CLIENT_DOMAIN);
        ASSERT_OK(engine.enter_ring(SERVER_DOMAIN, ring_cap, 0, RingEnterOptions::None, &submitted,
                                    &cq_ready));
        EXPECT_EQ(1u, cq_ready);

        u32 seen_signals = 0;
        ASSERT_TRUE(
            server_ring
                .drain_cq(4,
                          [&](::event_ring::CompletionEntry const &cqe) {
                              EXPECT_EQ(::event_ring::CompletionKind::SessionReady, cqe.kind);
                              EXPECT_EQ(0xABCDull, cqe.sender_badge);
                              auto const p = cqe.read_inline<::event_ring::SessionReadyPayload>();
                              ASSERT_TRUE(p.has_value());
                              seen_signals = p->asserted_signals;
                          })
                .has_value());
        EXPECT_EQ(std::to_underlying(Signals::PeerClosed), seen_signals);
        EXPECT_EQ(Status::Ok, engine.wait_session_one(SERVER_DOMAIN, ours::uandle_to_cap(s_server),
                                                      Signals::PeerClosed, 0, &observed));
        ASSERT_OK(engine.revoke_cap(SERVER_DOMAIN, server_sess_tok, CapToken::Invalid));
    }
} // namespace
} // namespace ours
