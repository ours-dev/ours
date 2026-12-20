/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/event_ring.hpp>
#include <ours/interrupt.hpp>
#include <ours/irq/mod.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/platform/isa.hpp>
#include <ours/rights.hpp>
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
} // namespace
} // namespace ours
