/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/event_ring.hpp>

#include <array>
#include <type_traits>

#include <cstddef>

#include <ecs_cap/capability.hpp>
#include <ecs_cap/quota_pool.hpp>
#include <event_ring/ring_client.hpp>
#include <event_ring/router.hpp>
#include <gtest/gtest.h>

namespace {
using ecs_cap::Capability;
using ecs_cap::PrimitiveKind;
using ecs_cap::Rights;
using event_ring::RingRouter;
using ours::CompletionEntry;
using ours::CompletionKind;
using ours::FrameSliceDesc;
using ours::HandleTransferDesc;
using ours::HandleTransferOp;
using ours::PayloadMode;
using ours::RingControl;
using ours::RingErr;
using ours::SpscRingView;
using ours::SubmissionEntry;
using ours::SubmissionOp;

struct ReadBlockReq {
    u64 lba = 0;
    u32 block_count = 0;
    u32 flags = 0;

    constexpr auto operator==(ReadBlockReq const &) const noexcept -> bool = default;
};

struct ReadBlockResp {
    u64 bytes_transferred = 0;
    u32 checksum = 0;

    constexpr auto operator==(ReadBlockResp const &) const noexcept -> bool = default;
};

static_assert(sizeof(SubmissionEntry) == 64);
static_assert(alignof(SubmissionEntry) == 64);
static_assert(std::is_trivially_copyable_v<SubmissionEntry>);
static_assert(sizeof(CompletionEntry) == 64);
static_assert(alignof(CompletionEntry) == 64);
static_assert(std::is_trivially_copyable_v<CompletionEntry>);
static_assert(sizeof(FrameSliceDesc) == 32);
static_assert(sizeof(HandleTransferDesc) == 32);

TEST(EventRingDescriptorSpec, EncodesAndDecodesTypedInlineAndFrameSlicePayloads) {
    auto sqe = SubmissionEntry::make_send(
        /*target=*/RingRouter<>::slot_to_uandle({.index = 1, .generation = 1}),
        /*reply_ring=*/RingRouter<>::slot_to_uandle({.index = 2, .generation = 1}),
        /*ordinal=*/0xABCD'1234ull,
        /*correlation_id=*/42u, ReadBlockReq{.lba = 1024, .block_count = 8, .flags = 3});

    EXPECT_EQ(sqe.op, SubmissionOp::Send);
    EXPECT_EQ(sqe.mode, PayloadMode::Inline);
    EXPECT_EQ(sqe.inline_size, sizeof(ReadBlockReq));

    auto const decoded = sqe.read_inline<ReadBlockReq>();
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(*decoded, (ReadBlockReq{.lba = 1024, .block_count = 8, .flags = 3}));

    // Reading as a larger type than inline_size must fail rather than reading uninitialized bytes.
    struct TooWide {
        u64 a;
        u64 b;
        u64 c;
    };
    EXPECT_EQ(sqe.read_inline<TooWide>().error(), RingErr::PayloadMismatch);
}

TEST(EventRingBufferSpec, BatchesEntriesAndRejectsCorruptedSharedPointers) {
    RingControl ctrl{.capacity = 4};
    std::array<SubmissionEntry, 4> storage{};
    SpscRingView<SubmissionEntry> ring{ctrl, storage};

    for (u32 i = 0; i < 4; ++i) {
        auto const pushed = ring.try_push(SubmissionEntry::make_one_way(
            RingRouter<>::slot_to_uandle({.index = 1, .generation = 1}), /*ordinal=*/100u + i,
            /*correlation_id=*/i, i));
        ASSERT_TRUE(pushed.has_value());
    }
    EXPECT_EQ(ring.try_push(SubmissionEntry{}).error(), RingErr::RingFull);

    u32 seen = 0;
    auto const drained = ring.drain(/*budget=*/2, [&](SubmissionEntry const &copy) {
        auto const val = copy.read_inline<u32>();
        ASSERT_TRUE(val.has_value());
        EXPECT_EQ(*val, seen);
        ++seen;
    });
    ASSERT_TRUE(drained.has_value());
    EXPECT_EQ(*drained, 2u);
    EXPECT_EQ(seen, 2u);

    // Simulate an untrusted peer corrupting shared-memory tail beyond ring capacity.
    ctrl.tail.store(ctrl.head.load() + 99u, std::memory_order_release);
    EXPECT_EQ(ring.drain(/*budget=*/4, [](SubmissionEntry const &) {}).error(),
              RingErr::CorruptedRing);
}

TEST(EventRingRouterSpec, MultiplexesBadgedClientsOntoOneServerRingWithOneShotReplies) {
    RingRouter<8, 8, 16, 8> router;

    auto const server_quota = router.quotas().create_root(16);
    auto const client_a_quota = router.quotas().create_root(8);
    auto const client_b_quota = router.quotas().create_root(8);
    ASSERT_TRUE(server_quota.has_value());
    ASSERT_TRUE(client_a_quota.has_value());
    ASSERT_TRUE(client_b_quota.has_value());

    auto const server_sb = router.create_sandbox(*server_quota);
    auto const client_a_sb = router.create_sandbox(*client_a_quota);
    auto const client_b_sb = router.create_sandbox(*client_b_quota);
    ASSERT_TRUE(server_sb.has_value());
    ASSERT_TRUE(client_a_sb.has_value());
    ASSERT_TRUE(client_b_sb.has_value());

    // One server EventRing serves both clients; each client also owns its own completion ring.
    auto const server_ring = router.create_ring(*server_sb);
    auto const client_a_ring = router.create_ring(*client_a_sb);
    auto const client_b_ring = router.create_ring(*client_b_sb);
    ASSERT_TRUE(server_ring.has_value());
    ASSERT_TRUE(client_a_ring.has_value());
    ASSERT_TRUE(client_b_ring.has_value());

    // Mint differently badged Send capabilities to the single server ring into Client A and B.
    auto const cap_for_a =
        router.grant_badged_send(*server_sb, server_ring->handle, *client_a_sb, 0xA001ull);
    auto const cap_for_b =
        router.grant_badged_send(*server_sb, server_ring->handle, *client_b_sb, 0xB002ull);
    ASSERT_TRUE(cap_for_a.has_value());
    ASSERT_TRUE(cap_for_b.has_value());

    // Client A and Client B submit requests concurrently.
    ASSERT_TRUE(router
                    .submit(*client_a_sb, *client_a_ring,
                            SubmissionEntry::make_send(*cap_for_a, client_a_ring->handle,
                                                       /*ordinal=*/1, /*correlation_id=*/11,
                                                       ReadBlockReq{.lba = 100, .block_count = 2}))
                    .has_value());
    ASSERT_TRUE(router
                    .submit(*client_b_sb, *client_b_ring,
                            SubmissionEntry::make_send(*cap_for_b, client_b_ring->handle,
                                                       /*ordinal=*/1, /*correlation_id=*/22,
                                                       ReadBlockReq{.lba = 200, .block_count = 4}))
                    .has_value());

    EXPECT_EQ(*router.flush_submissions(*client_a_sb, *client_a_ring), 1u);
    EXPECT_EQ(*router.flush_submissions(*client_b_sb, *client_b_ring), 1u);

    // Server drains both requests from its single CQ, seeing kernel-stamped badges and reply tokens.
    std::array<CompletionEntry, 2> received{};
    usize rx_count = 0;
    ASSERT_TRUE(
        router
            .drain_completions(*server_ring, 8,
                               [&](CompletionEntry const &cqe) { received[rx_count++] = cqe; })
            .has_value());
    ASSERT_EQ(rx_count, 2u);
    EXPECT_EQ(received[0].kind, CompletionKind::RpcRequest);
    EXPECT_EQ(received[0].sender_badge, 0xA001ull);
    EXPECT_EQ(received[0].correlation_id, 11u);
    EXPECT_EQ(received[1].kind, CompletionKind::RpcRequest);
    EXPECT_EQ(received[1].sender_badge, 0xB002ull);
    EXPECT_EQ(received[1].correlation_id, 22u);

    // Server replies out-of-order: Client B first, then Client A.
    ASSERT_TRUE(router
                    .submit(*server_sb, *server_ring,
                            SubmissionEntry::make_reply(
                                received[1].reply, /*ordinal=*/1, received[1].correlation_id,
                                ReadBlockResp{.bytes_transferred = 16384, .checksum = 0xBB}))
                    .has_value());
    ASSERT_TRUE(router
                    .submit(*server_sb, *server_ring,
                            SubmissionEntry::make_reply(
                                received[0].reply, /*ordinal=*/1, received[0].correlation_id,
                                ReadBlockResp{.bytes_transferred = 8192, .checksum = 0xAA}))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*server_sb, *server_ring), 2u);

    // Reusing a consumed one-shot reply handle must fail and deliver nothing more to Client B.
    ASSERT_TRUE(router
                    .submit(*server_sb, *server_ring,
                            SubmissionEntry::make_reply(
                                received[1].reply, /*ordinal=*/1, received[1].correlation_id,
                                ReadBlockResp{.bytes_transferred = 99999, .checksum = 0xFF}))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*server_sb, *server_ring), 0u);

    usize b_replies = 0;
    ASSERT_TRUE(router
                    .drain_completions(*client_b_ring, 4,
                                       [&](CompletionEntry const &cqe) {
                                           ++b_replies;
                                           EXPECT_EQ(cqe.kind, CompletionKind::RpcResponse);
                                           EXPECT_EQ(cqe.correlation_id, 22u);
                                           EXPECT_EQ(cqe.read_inline<ReadBlockResp>()->checksum,
                                                     0xBBu);
                                       })
                    .has_value());
    EXPECT_EQ(b_replies, 1u);

    usize a_replies = 0;
    ASSERT_TRUE(router
                    .drain_completions(*client_a_ring, 4,
                                       [&](CompletionEntry const &cqe) {
                                           ++a_replies;
                                           EXPECT_EQ(cqe.kind, CompletionKind::RpcResponse);
                                           EXPECT_EQ(cqe.correlation_id, 11u);
                                           EXPECT_EQ(cqe.read_inline<ReadBlockResp>()->checksum,
                                                     0xAAu);
                                       })
                    .has_value());
    EXPECT_EQ(a_replies, 1u);
}

TEST(EventRingRouterSpec, TransfersZeroCopyReadOnlyFrameSliceAndDeliversIrqAndRevocation) {
    RingRouter<8, 8, 16, 8> router;

    auto const server_q = router.quotas().create_root(16);
    auto const client_q = router.quotas().create_root(16);
    ASSERT_TRUE(server_q.has_value());
    ASSERT_TRUE(client_q.has_value());

    auto const server_sb = router.create_sandbox(*server_q);
    auto const client_sb = router.create_sandbox(*client_q);
    auto const server_ring = router.create_ring(*server_sb);
    auto const client_ring = router.create_ring(*client_sb);
    ASSERT_TRUE(server_ring.has_value());
    ASSERT_TRUE(client_ring.has_value());

    auto const send_cap =
        router.grant_badged_send(*server_sb, server_ring->handle, *client_sb, 0x7777ull);
    ASSERT_TRUE(send_cap.has_value());

    // Client owns a read-write FrameObject handle and sends a zero-copy slice of it.
    auto const client_frame = router.insert_cap(
        *client_sb,
        Capability::make(PrimitiveKind::FrameObject, Rights::Read | Rights::Write | Rights::Grant,
                         /*entity_index=*/9, /*entity_generation=*/1, *client_q));
    ASSERT_TRUE(client_frame.has_value());

    ASSERT_TRUE(router
                    .submit(*client_sb, *client_ring,
                            SubmissionEntry::make_frame_slice_send(
                                *send_cap, client_ring->handle, *client_frame,
                                /*offset=*/4096, /*length=*/8192, /*ordinal=*/55,
                                /*correlation_id=*/901))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 1u);

    // 1. Drain the zero-copy FrameSlice RPC while client quota is active: server gets Read, not Write.
    CompletionEntry first_event{};
    usize first_count = 0;
    ASSERT_TRUE(router
                    .drain_completions(*server_ring, 1,
                                       [&](CompletionEntry const &cqe) {
                                           first_event = cqe;
                                           ++first_count;
                                       })
                    .has_value());
    ASSERT_EQ(first_count, 1u);
    EXPECT_EQ(first_event.kind, CompletionKind::RpcRequest);
    EXPECT_EQ(first_event.mode, PayloadMode::FrameSlice);
    auto const slice = first_event.read_frame_slice();
    ASSERT_TRUE(slice.has_value());
    EXPECT_EQ(slice->offset, 4096u);
    EXPECT_EQ(slice->length, 8192u);

    auto const transferred = router.resolve_cap(*server_sb, slice->frame, Rights::Read);
    ASSERT_TRUE(transferred.has_value());
    EXPECT_EQ(transferred->entity_index, 9u);
    EXPECT_EQ(router.resolve_cap(*server_sb, slice->frame, Rights::Write).error(),
              ecs_cap::Err::AccessDenied);

    // 2. Kernel posts a hardware IRQ and revokes the client's quota before the server replies.
    ASSERT_TRUE(router.post_irq(server_ring->ring_id, /*irq_vector=*/33, /*timestamp=*/123456ull)
                    .has_value());
    ASSERT_TRUE(
        router.revoke_quota_and_notify(*client_q, server_ring->ring_id, 0x7777ull).has_value());

    std::array<CompletionEntry, 4> events{};
    usize count = 0;
    ASSERT_TRUE(router
                    .drain_completions(*server_ring, 8,
                                       [&](CompletionEntry const &cqe) { events[count++] = cqe; })
                    .has_value());
    ASSERT_EQ(count, 2u);

    EXPECT_EQ(events[0].kind, CompletionKind::IrqFired);
    EXPECT_EQ(events[0].sender_badge, 33u);
    EXPECT_EQ(*events[0].read_inline<u64>(), 123456ull);

    // 3. Revoking client quota sweeps the server's borrowed FrameSlice capability (preventing
    // cross-domain use-after-free), invalidates the pending reply handle, and delivers BadgeRevoked.
    EXPECT_EQ(events[1].kind, CompletionKind::BadgeRevoked);
    EXPECT_EQ(events[1].sender_badge, 0x7777ull);
    EXPECT_EQ(router.resolve_cap(*server_sb, slice->frame, Rights::Read).error(),
              ecs_cap::Err::InvalidCap);

    ASSERT_TRUE(
        router
            .submit(*server_sb, *server_ring,
                    SubmissionEntry::make_reply(first_event.reply, /*ordinal=*/55, 901, u32{1}))
            .has_value());
    EXPECT_EQ(*router.flush_submissions(*server_sb, *server_ring), 0u);
}

TEST(EventRingRouterSpec, DelegatesCapabilitiesInBandAcrossSendAndReplyWithFullCqRollback) {
    // Use RingCapacity = 4 so filling a destination CQ to trigger transactional rollback is compact.
    RingRouter<8, 8, 16, 4> router;

    auto const broker_q = router.quotas().create_root(32);
    auto const client_q = router.quotas().create_root(16);
    ASSERT_TRUE(broker_q.has_value());
    ASSERT_TRUE(client_q.has_value());

    auto const broker_sb = router.create_sandbox(*broker_q);
    auto const client_sb = router.create_sandbox(*client_q);
    ASSERT_TRUE(broker_sb.has_value());
    ASSERT_TRUE(client_sb.has_value());

    auto const broker_ring = router.create_ring(*broker_sb);
    auto const session_ring = router.create_ring(*broker_sb);
    auto const client_ring = router.create_ring(*client_sb);
    ASSERT_TRUE(broker_ring.has_value());
    ASSERT_TRUE(session_ring.has_value());
    ASSERT_TRUE(client_ring.has_value());

    auto const broker_send =
        router.grant_badged_send(*broker_sb, broker_ring->handle, *client_sb, 0xBEEFull);
    ASSERT_TRUE(broker_send.has_value());

    // Client owns an ungrantable handle (no Rights::Grant / Transfer): in-band transfer across
    // domains must be rejected without mutating broker_sb's CapTable.
    auto const ungrantable_hw = router.insert_cap(
        *client_sb, Capability::make(PrimitiveKind::HwToken, Rights::Receive | Rights::Duplicate,
                                     /*entity_index=*/5, /*entity_generation=*/1, *client_q));
    ASSERT_TRUE(ungrantable_hw.has_value());
    ASSERT_TRUE(
        router
            .submit(*client_sb, *client_ring,
                    SubmissionEntry::make_handle_transfer_one_way(
                        *broker_send,
                        HandleTransferDesc::single(*ungrantable_hw, HandleTransferOp::Duplicate,
                                                   ours::Rights::Read),
                        /*ordinal=*/1, /*correlation_id=*/10))
            .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 0u);
    EXPECT_EQ(router.cap_table(*broker_sb)->live_count(), 2u);

    // Client grants an interrupt source handle WITH Transfer+Duplicate in a Send request, and
    // broker replies with a badged Write handle to session_ring via make_handle_transfer_reply!
    auto const grantable_hw = router.insert_cap(
        *client_sb, Capability::make(PrimitiveKind::HwToken,
                                     Rights::Receive | Rights::Grant | Rights::Duplicate,
                                     /*entity_index=*/7, /*entity_generation=*/1, *client_q));
    ASSERT_TRUE(grantable_hw.has_value());
    ASSERT_TRUE(
        router
            .submit(*client_sb, *client_ring,
                    SubmissionEntry::make_handle_transfer_send(
                        *broker_send, client_ring->handle,
                        HandleTransferDesc::single(*grantable_hw, HandleTransferOp::Duplicate,
                                                   ours::Rights::Read, 0x34u),
                        /*ordinal=*/77, /*correlation_id=*/301))
            .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 1u);
    EXPECT_EQ(router.cap_table(*broker_sb)->live_count(), 3u);

    CompletionEntry req_cqe{};
    ASSERT_TRUE(
        router.drain_completions(*broker_ring, 4, [&](CompletionEntry const &c) { req_cqe = c; })
            .has_value());
    EXPECT_EQ(req_cqe.mode, PayloadMode::HandleTransfer);
    auto const rx_hw = req_cqe.read_handle_transfer();
    ASSERT_TRUE(rx_hw.has_value());
    EXPECT_EQ(rx_hw->user_tag, 0x34u);
    ASSERT_EQ(rx_hw->count, 1u);
    EXPECT_TRUE(router.resolve_cap(*broker_sb, rx_hw->handles[0], Rights::Receive).has_value());

    // Fill client_ring's CQ (capacity 4) with synthetic IRQs so the broker's HandleTransfer reply
    // hits RingFull and must atomically roll back both the installed slot AND preserve reply handle!
    for (u32 i = 0; i < 4; ++i) {
        ASSERT_TRUE(router.post_irq(client_ring->ring_id, 50u + i, 1000ull + i).has_value());
    }
    auto const client_caps_before = router.cap_table(*client_sb)->live_count();

    auto const reply_desc = HandleTransferDesc::mint_badged(
        session_ring->handle, ours::Rights::Write, 0x5E55'104Full, 99u);
    ASSERT_TRUE(
        router
            .submit(*broker_sb, *broker_ring,
                    SubmissionEntry::make_handle_transfer_reply(req_cqe.reply, reply_desc, 77, 301))
            .has_value());
    EXPECT_EQ(*router.flush_submissions(*broker_sb, *broker_ring), 0u);
    // Zero leaked capability slots in client_sb when CQ was full!
    EXPECT_EQ(router.cap_table(*client_sb)->live_count(), client_caps_before);

    // Drain 1 IRQ from client_ring's CQ and retry the reply using the preserved reply handle.
    ASSERT_TRUE(
        router.drain_completions(*client_ring, 1, [](CompletionEntry const &) {}).has_value());
    ASSERT_TRUE(
        router
            .submit(*broker_sb, *broker_ring,
                    SubmissionEntry::make_handle_transfer_reply(req_cqe.reply, reply_desc, 77, 301))
            .has_value());
    EXPECT_EQ(*router.flush_submissions(*broker_sb, *broker_ring), 1u);
    EXPECT_EQ(router.cap_table(*client_sb)->live_count(), client_caps_before + 1u);

    // Drain remaining completions on client_ring and use the newly delegated session handle!
    ours::Uandle delegated_session_handle = ours::Uandle::Invalid;
    ASSERT_TRUE(router
                    .drain_completions(*client_ring, 4,
                                       [&](CompletionEntry const &cqe) {
                                           if (cqe.kind == CompletionKind::RpcResponse) {
                                               auto const xfer = cqe.read_handle_transfer();
                                               ASSERT_TRUE(xfer.has_value());
                                               EXPECT_EQ(xfer->user_tag, 99u);
                                               ASSERT_EQ(xfer->count, 1u);
                                               delegated_session_handle = xfer->handles[0];
                                           }
                                       })
                    .has_value());
    ASSERT_NE(delegated_session_handle, ours::Uandle::Invalid);

    ASSERT_TRUE(router
                    .submit(*client_sb, *client_ring,
                            SubmissionEntry::make_one_way(delegated_session_handle, /*ordinal=*/88,
                                                          /*correlation_id=*/404, u64{0xCAFEull}))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 1u);

    u64 observed_session_badge = 0;
    ASSERT_TRUE(router
                    .drain_completions(*session_ring, 4,
                                       [&](CompletionEntry const &cqe) {
                                           observed_session_badge = cqe.sender_badge;
                                       })
                    .has_value());
    EXPECT_EQ(observed_session_badge, 0x5E55'104Full);
}

TEST(EventRingV2Spec, DecouplesLogicalEndpointAcrossMultiWorkerRingsAndHotRebind) {
    RingRouter<8, 8, 16, 8, 8> router;
    auto const server_q = router.quotas().create_root(32);
    auto const client_q = router.quotas().create_root(16);

    auto const server_sb = router.create_sandbox(*server_q);
    auto const client_sb = router.create_sandbox(*client_q);

    auto const endpoint = router.create_endpoint(*server_sb);
    auto const worker_a = router.create_ring(*server_sb);
    auto const worker_b = router.create_ring(*server_sb);
    auto const worker_rebind = router.create_ring(*server_sb);
    auto const client_ring = router.create_ring(*client_sb);
    ASSERT_TRUE(endpoint.has_value());
    ASSERT_TRUE(worker_a.has_value());
    ASSERT_TRUE(worker_b.has_value());
    ASSERT_TRUE(worker_rebind.has_value());
    ASSERT_TRUE(client_ring.has_value());

    // Client holds badged Send capabilities to the logical Endpoint, NOT any physical worker ring.
    auto const send_a =
        router.grant_badged_send(*server_sb, endpoint->handle, *client_sb, 0x1000ull);
    auto const send_b =
        router.grant_badged_send(*server_sb, endpoint->handle, *client_sb, 0x1001ull);
    ASSERT_TRUE(send_a.has_value());
    ASSERT_TRUE(send_b.has_value());

    // Attach worker_a and worker_b via batched EndpointOp::AttachRing SQEs.
    ASSERT_TRUE(
        router
            .submit(*server_sb, *worker_a,
                    SubmissionEntry::make_endpoint_attach(endpoint->handle, worker_a->handle))
            .has_value());
    ASSERT_TRUE(
        router
            .submit(*server_sb, *worker_a,
                    SubmissionEntry::make_endpoint_attach(endpoint->handle, worker_b->handle))
            .has_value());
    EXPECT_EQ(*router.flush_submissions(*server_sb, *worker_a), 2u);

    // Client sends two differently badged requests; Endpoint hashes them across the 2 workers.
    ASSERT_TRUE(
        router
            .submit(*client_sb, *client_ring,
                    SubmissionEntry::make_one_way(*send_a, /*ordinal=*/1, /*corr=*/1, u32{11}))
            .has_value());
    ASSERT_TRUE(
        router
            .submit(*client_sb, *client_ring,
                    SubmissionEntry::make_one_way(*send_b, /*ordinal=*/1, /*corr=*/2, u32{22}))
            .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 2u);

    usize a_rx = 0;
    usize b_rx = 0;
    ASSERT_TRUE(router.drain_completions(*worker_a, 8, [&](CompletionEntry const &) { ++a_rx; })
                    .has_value());
    ASSERT_TRUE(router.drain_completions(*worker_b, 8, [&](CompletionEntry const &) { ++b_rx; })
                    .has_value());
    EXPECT_EQ(a_rx, 1u);
    EXPECT_EQ(b_rx, 1u);

    // Hot-rebind: detach both old workers and attach worker_rebind without re-granting client caps!
    ASSERT_TRUE(
        router
            .submit(*server_sb, *worker_rebind,
                    SubmissionEntry::make_endpoint_detach(endpoint->handle, worker_a->handle))
            .has_value());
    ASSERT_TRUE(
        router
            .submit(*server_sb, *worker_rebind,
                    SubmissionEntry::make_endpoint_detach(endpoint->handle, worker_b->handle))
            .has_value());
    ASSERT_TRUE(
        router
            .submit(*server_sb, *worker_rebind,
                    SubmissionEntry::make_endpoint_attach(endpoint->handle, worker_rebind->handle))
            .has_value());
    EXPECT_EQ(*router.flush_submissions(*server_sb, *worker_rebind), 3u);

    ASSERT_TRUE(
        router
            .submit(*client_sb, *client_ring,
                    SubmissionEntry::make_one_way(*send_a, /*ordinal=*/9, /*corr=*/3, u32{99}))
            .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 1u);

    u32 rebound_val = 0;
    ASSERT_TRUE(router
                    .drain_completions(
                        *worker_rebind, 4,
                        [&](CompletionEntry const &cqe) { rebound_val = *cqe.read_inline<u32>(); })
                    .has_value());
    EXPECT_EQ(rebound_val, 99u);
}

TEST(EventRingV2Spec, ReservesAsyncIrqCreditsPreservesBackpressuredSqeAndCommitsAtomicChain) {
    // Capacity = 4, reserve 1 slot for async Oneshot IRQ so user RPCs can only consume 3 CQ slots.
    RingRouter<8, 8, 16, 4, 4> router;
    auto const server_q = router.quotas().create_root(32);
    auto const client_q = router.quotas().create_root(32);

    auto const server_sb = router.create_sandbox(*server_q);
    auto const client_sb = router.create_sandbox(*client_q);
    auto const server_ring = router.create_ring(*server_sb);
    auto const client_ring = router.create_ring(*client_sb);
    ASSERT_TRUE(router.reserve_async_slots(server_ring->ring_id, 1u).has_value());

    auto const send_cap =
        router.grant_badged_send(*server_sb, server_ring->handle, *client_sb, 0x7070ull);
    ASSERT_TRUE(send_cap.has_value());

    // Push 4 user RPCs into client's SQ; flushing can only commit 3 because 1 CQ slot is reserved!
    for (u32 i = 0; i < 4; ++i) {
        ASSERT_TRUE(
            router
                .submit(*client_sb, *client_ring,
                        SubmissionEntry::make_one_way(*send_cap, /*ordinal=*/10, i, 100u + i))
                .has_value());
    }
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 3u);

    // Even under 100% user RPC flood, the reserved async slot guarantees IRQ delivery NEVER drops!
    ASSERT_TRUE(router.post_irq(server_ring->ring_id, /*irq_vector=*/42, /*timestamp=*/8888ull)
                    .has_value());

    // Drain server CQ: 3 RPCs + 1 IRQ.
    usize seen_rpc = 0;
    usize seen_irq = 0;
    ASSERT_TRUE(router
                    .drain_completions(*server_ring, 4,
                                       [&](CompletionEntry const &cqe) {
                                           if (cqe.kind == CompletionKind::IrqFired) {
                                               ++seen_irq;
                                           } else {
                                               ++seen_rpc;
                                           }
                                       })
                    .has_value());
    EXPECT_EQ(seen_rpc, 3u);
    EXPECT_EQ(seen_irq, 1u);

    // The 4th RPC was NOT dropped from client SQ; flushing again now delivers it losslessly!
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 1u);
    u32 fourth_val = 0;
    ASSERT_TRUE(router
                    .drain_completions(
                        *server_ring, 4,
                        [&](CompletionEntry const &cqe) { fourth_val = *cqe.read_inline<u32>(); })
                    .has_value());
    EXPECT_EQ(fourth_val, 103u);

    // Atomic SQE_FLAG_CHAIN multi-handle transaction: if step #2 targets an invalid handle, step
    // #1's delegated handle is rolled back so server_sb sees zero partial state!
    auto const frame_a = router.insert_cap(
        *client_sb, Capability::make(PrimitiveKind::FrameObject,
                                     Rights::Read | Rights::Grant | Rights::Duplicate,
                                     /*entity_index=*/1, /*entity_generation=*/1, *client_q));
    auto const frame_b = router.insert_cap(
        *client_sb, Capability::make(PrimitiveKind::FrameObject,
                                     Rights::Read | Rights::Grant | Rights::Duplicate,
                                     /*entity_index=*/2, /*entity_generation=*/1, *client_q));
    auto const server_caps_before = router.cap_table(*server_sb)->live_count();

    ASSERT_TRUE(router
                    .submit(*client_sb, *client_ring,
                            SubmissionEntry::make_handle_transfer_one_way(
                                *send_cap,
                                HandleTransferDesc::single(*frame_a, HandleTransferOp::Duplicate,
                                                           ours::Rights::Read),
                                /*ordinal=*/50, /*corr=*/1)
                                .with_chain())
                    .has_value());
    ASSERT_TRUE(router
                    .submit(*client_sb, *client_ring,
                            SubmissionEntry::make_handle_transfer_one_way(
                                *send_cap,
                                HandleTransferDesc::single(
                                    RingRouter<>::slot_to_uandle({.index = 63, .generation = 99}),
                                    HandleTransferOp::Duplicate, ours::Rights::Read),
                                /*ordinal=*/51, /*corr=*/2))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 0u);
    EXPECT_EQ(router.cap_table(*server_sb)->live_count(), server_caps_before);

    // Valid 2-handle SQE_FLAG_CHAIN commits both handles and both messages atomically!
    ASSERT_TRUE(router
                    .submit(*client_sb, *client_ring,
                            SubmissionEntry::make_handle_transfer_one_way(
                                *send_cap,
                                HandleTransferDesc::single(*frame_a, HandleTransferOp::Duplicate,
                                                           ours::Rights::Read),
                                /*ordinal=*/50, /*corr=*/3)
                                .with_chain())
                    .has_value());
    ASSERT_TRUE(router
                    .submit(*client_sb, *client_ring,
                            SubmissionEntry::make_handle_transfer_one_way(
                                *send_cap,
                                HandleTransferDesc::single(*frame_b, HandleTransferOp::Duplicate,
                                                           ours::Rights::Read),
                                /*ordinal=*/51, /*corr=*/4))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 2u);
    EXPECT_EQ(router.cap_table(*server_sb)->live_count(), server_caps_before + 2u);
}

struct EchoMethod {
    static constexpr u64 ORDINAL = 0xEC40'0001ull;
    using Request = u64;
    using Response = u64;
};

TEST(EventRingV2Spec, DynamicRingViewAndRingClientFilterStaleResponsesAndEnforceDeadline) {
    constexpr u32 CAP = 32;
    alignas(64) std::array<std::byte, ours::event_ring_vmo_bytes_for_capacity(CAP)> raw_storage{};
    ours::DynamicRingView dyn_view{raw_storage.data(), CAP};
    dyn_view.reset();

    auto const ring_tok = RingRouter<>::slot_to_uandle({.index = 3, .generation = 1});
    auto const target_tok = RingRouter<>::slot_to_uandle({.index = 9, .generation = 1});
    ours::EventRingView mapped{raw_storage.data(), CAP, ring_tok};

    bool simulate_timeout = false;
    bool simulate_refusal = false;
    auto fake_enter = [&](ours::Uandle const /*ring*/, u32 const max_submit,
                          ours::EventRingEnterOptions const /*opts*/, ours::Instant const deadline,
                          u32 *const sub_out, u32 *const cq_out) noexcept -> ours::Status {
        if (simulate_timeout && deadline != ours::INSTANT_INFINITE) {
            *sub_out = 0;
            *cq_out = 0;
            return ours::Status::TimeOut;
        }
        u32 sub = 0;
        auto _ = dyn_view.sq_view().drain(max_submit, [&](SubmissionEntry const &sqe) {
            ++sub;
            if (simulate_refusal) {
                CompletionEntry const failed{
                    .kind = CompletionKind::RpcResponse,
                    .mode = PayloadMode::Inline,
                    .status = static_cast<u8>(ours::Status::PeerClosed),
                    .correlation_id = sqe.correlation_id,
                };
                auto _ = dyn_view.cq_view().try_push(failed);
                return;
            }
            // Push a stale completion with wrong correlation_id first, then the matching reply!
            CompletionEntry stale{
                .kind = CompletionKind::RpcResponse,
                .mode = PayloadMode::Inline,
                .inline_size = sizeof(u64),
                .correlation_id = 0xDEADu,
                .ordinal = sqe.ordinal,
            };
            u64 const wrong = 999999ull;
            std::memcpy(stale.payload.data(), &wrong, sizeof(wrong));
            auto _ = dyn_view.cq_view().try_push(stale);

            CompletionEntry good{
                .kind = CompletionKind::RpcResponse,
                .mode = PayloadMode::Inline,
                .inline_size = sizeof(u64),
                .correlation_id = sqe.correlation_id,
                .ordinal = sqe.ordinal,
            };
            u64 const ans = *sqe.read_inline<u64>() * 3ull;
            std::memcpy(good.payload.data(), &ans, sizeof(ans));
            auto _ = dyn_view.cq_view().try_push(good);
        });
        *sub_out = sub;
        *cq_out = dyn_view.cq_view().available().value_or(0u);
        return ours::Status::Ok;
    };

    event_ring::RingClient client{mapped, fake_enter};
    auto const ok_resp = client.call<EchoMethod>(target_tok, 14ull);
    ASSERT_TRUE(ok_resp.has_value());
    EXPECT_EQ(*ok_resp, 42ull);

    // A completion that carries a failure comes back as that failure, not as a bad payload.
    simulate_refusal = true;
    auto const refused = client.call<EchoMethod>(target_tok, 3ull);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ours::Status::PeerClosed);
    simulate_refusal = false;

    CompletionEntry const failed{.kind = CompletionKind::RpcResponse,
                                 .status = static_cast<u8>(ours::Status::Cancelled)};
    EXPECT_EQ(failed.read_inline<u64>().error(), ours::RingErr::CallFailed);

    simulate_timeout = true;
    auto const timed_out = client.call<EchoMethod>(target_tok, 7ull, /*deadline=*/5000);
    ASSERT_FALSE(timed_out.has_value());
    EXPECT_EQ(timed_out.error(), ours::Status::TimeOut);
}

TEST(EventRingV2Spec, UnifiedUandleTagSpaceRoundTripAndDescriptors) {
    EXPECT_FALSE(RingRouter<>::uandle_to_slot(ours::Uandle::Invalid).alive());
    EXPECT_FALSE(RingRouter<>::uandle_to_slot(static_cast<ours::Uandle>(0x0000'0003u)).alive());
    EXPECT_FALSE(RingRouter<>::uandle_to_reply(ours::Uandle::Invalid).alive());
    EXPECT_FALSE(RingRouter<>::uandle_to_reply(static_cast<ours::Uandle>(0x0000'0003u)).alive());

    for (u32 slot: {0u, 1u, 205u, 1023u, 4095u}) {
        for (u32 gen: {1u, 3u, 257u, 0x7'FFFFu}) {
            ecs_cap::CapSlotId const id{.index = slot, .generation = gen};
            auto const u = RingRouter<>::slot_to_uandle(id);
            EXPECT_NE(u, ours::Uandle::Invalid);
            EXPECT_EQ(RingRouter<>::uandle_to_slot(u), id);
            EXPECT_FALSE(RingRouter<>::uandle_to_reply(u).alive());

            event_ring::ReplyRouteId const rep{.index = slot, .generation = gen};
            auto const ru = RingRouter<>::reply_to_uandle(rep);
            EXPECT_NE(ru, ours::Uandle::Invalid);
            EXPECT_EQ(RingRouter<>::uandle_to_reply(ru), rep);
            EXPECT_FALSE(RingRouter<>::uandle_to_slot(ru).alive());
        }
    }

    ecs_cap::CapTable<16> table{};
    ecs_cap::QuotaLedger<4> ledger{};
    auto const root = ledger.create_root(16);
    ASSERT_TRUE(root.has_value());
    auto const inserted =
        table.insert(Capability::make(PrimitiveKind::Endpoint, Rights::Send | Rights::Receive,
                                      /*entity_index=*/7, /*entity_generation=*/1, *root));
    ASSERT_TRUE(inserted.has_value());
    auto const u = RingRouter<>::slot_to_uandle(*inserted);
    EXPECT_EQ(RingRouter<>::uandle_to_slot(u), *inserted);
    EXPECT_EQ(table.drain_all([](Capability const &) {}), 1u);
    EXPECT_EQ(table.live_count(), 0u);

    ours::HandleTransferDesc const hxfer{
        .op = HandleTransferOp::Duplicate,
        .count = 2,
        .flags = 0,
        .user_tag = 0x5Au,
        .rights_mask = ours::Rights::Read | ours::Rights::Transfer,
        .handles = {static_cast<ours::Uandle>(0x13u), static_cast<ours::Uandle>(0x27u),
                    ours::Uandle::Invalid, ours::Uandle::Invalid},
        .aux_badge = 0xCAFEull,
    };
    auto const hx_sqe = SubmissionEntry::make_handle_transfer_one_way(
        RingRouter<>::slot_to_uandle({.index = 2, .generation = 1}), hxfer, /*ordinal=*/99,
        /*correlation_id=*/12);
    ASSERT_TRUE(hx_sqe.read_handle_transfer().has_value());
    EXPECT_EQ(*hx_sqe.read_handle_transfer(), hxfer);
}

// NOLINTNEXTLINE(modernize-use-trailing-return-type): TEST expands to the definition.
TEST(EventRingV2Spec, EventRingViewErgonomicHelpersEncodeAndDrain) {
    ours::SharedRingPage<16> page{};
    auto const ring_handle = RingRouter<>::slot_to_uandle({.index = 4, .generation = 1});
    auto const target = RingRouter<>::slot_to_uandle({.index = 8, .generation = 1});
    auto const irq = RingRouter<>::slot_to_uandle({.index = 10, .generation = 1});
    auto const timer = RingRouter<>::slot_to_uandle({.index = 11, .generation = 1});
    auto const endpoint = RingRouter<>::slot_to_uandle({.index = 12, .generation = 1});
    auto const reply_h = RingRouter<>::reply_to_uandle({.index = 5, .generation = 1});

    ours::EventRingView ring{page, ring_handle};
    ASSERT_TRUE(ring.valid());
    EXPECT_EQ(ring.capacity(), 16u);
    EXPECT_EQ(ring.handle(), ring_handle);

    ASSERT_TRUE(ring.bind_interrupt(irq, 0x55ull).has_value());
    ASSERT_TRUE(ring.ack_interrupt(irq).has_value());
    ASSERT_TRUE(ring.unbind_interrupt(irq).has_value());
    ASSERT_TRUE(ring.trigger_interrupt(irq, 1234ull).has_value());
    ASSERT_TRUE(ring.arm_timer(timer, 0x77ull, 9999).has_value());
    ASSERT_TRUE(ring.cancel_timer(timer).has_value());
    ASSERT_TRUE(ring.attach_endpoint(endpoint).has_value());
    ASSERT_TRUE(ring.detach_endpoint(endpoint).has_value());
    ASSERT_TRUE(ring.send(target, 0xAAull, 7u, u64{42}).has_value());
    ASSERT_TRUE(ring.send_one_way(target, 0xBBull, 8u, u64{99}).has_value());

    CompletionEntry const req{
        .kind = CompletionKind::RpcRequest,
        .mode = PayloadMode::Inline,
        .inline_size = sizeof(u64),
        .correlation_id = 19u,
        .reply = reply_h,
        .ordinal = 0xCCull,
    };
    ASSERT_TRUE(ring.reply(req, u64{777}).has_value());

    std::array<SubmissionEntry, 16> sqes{};
    usize sq_count = 0;
    auto const sq_drained = ring.view().sq_view().drain(
        16, [&](SubmissionEntry const &sqe) { sqes[sq_count++] = sqe; });
    ASSERT_TRUE(sq_drained.has_value());
    ASSERT_EQ(sq_count, 11u);

    EXPECT_EQ(sqes[0].target, irq);
    EXPECT_EQ(sqes[0].aux, ring_handle);
    EXPECT_EQ(sqes[0].ordinal, static_cast<u64>(ours::InterruptOp::Bind));
    EXPECT_EQ(sqes[0].read_inline<ours::InterruptBindPayload>()->vector_badge, 0x55ull);

    EXPECT_EQ(sqes[1].ordinal, static_cast<u64>(ours::InterruptOp::Ack));
    EXPECT_EQ(sqes[2].ordinal, static_cast<u64>(ours::InterruptOp::Unbind));
    EXPECT_EQ(sqes[3].ordinal, static_cast<u64>(ours::InterruptOp::Trigger));
    EXPECT_EQ(*sqes[3].read_inline<u64>(), 1234ull);

    EXPECT_EQ(sqes[4].target, timer);
    EXPECT_EQ(sqes[4].aux, ring_handle);
    EXPECT_EQ(sqes[4].ordinal, static_cast<u64>(ours::TimerOp::ArmAbsolute));
    EXPECT_EQ(sqes[4].read_inline<ours::TimerArmPayload>()->timer_badge, 0x77ull);
    EXPECT_EQ(sqes[4].read_inline<ours::TimerArmPayload>()->deadline, 9999);
    EXPECT_EQ(sqes[5].ordinal, static_cast<u64>(ours::TimerOp::Cancel));

    EXPECT_EQ(sqes[6].target, endpoint);
    EXPECT_EQ(sqes[6].aux, ring_handle);
    EXPECT_EQ(sqes[6].ordinal, static_cast<u64>(ours::EndpointOp::AttachRing));
    EXPECT_EQ(sqes[7].ordinal, static_cast<u64>(ours::EndpointOp::DetachRing));

    EXPECT_EQ(sqes[8].op, SubmissionOp::Send);
    EXPECT_EQ(sqes[8].target, target);
    EXPECT_EQ(sqes[8].aux, ring_handle);
    EXPECT_EQ(sqes[8].ordinal, 0xAAull);
    EXPECT_EQ(sqes[8].correlation_id, 7u);
    EXPECT_EQ(*sqes[8].read_inline<u64>(), 42ull);

    EXPECT_EQ(sqes[9].op, SubmissionOp::OneWay);
    EXPECT_EQ(sqes[9].target, target);
    EXPECT_EQ(*sqes[9].read_inline<u64>(), 99ull);

    EXPECT_EQ(sqes[10].op, SubmissionOp::Reply);
    EXPECT_EQ(sqes[10].target, reply_h);
    EXPECT_EQ(sqes[10].ordinal, 0xCCull);
    EXPECT_EQ(sqes[10].correlation_id, 19u);
    EXPECT_EQ(*sqes[10].read_inline<u64>(), 777ull);

    // Default 1-arg drain_cq drains all queued completions up to capacity.
    ASSERT_TRUE(ring.view().cq_view().try_push(req).has_value());
    usize cq_seen = 0;
    auto const cq_drained = ring.drain_cq([&](CompletionEntry const &cqe) {
        ++cq_seen;
        EXPECT_EQ(cqe.correlation_id, 19u);
    });
    ASSERT_TRUE(cq_drained.has_value());
    EXPECT_EQ(*cq_drained, 1u);
    EXPECT_EQ(cq_seen, 1u);
}
} // namespace
