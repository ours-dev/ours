/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <array>
#include <type_traits>

#include <cstddef>

#include <ecs_cap/capability.hpp>
#include <ecs_cap/quota_pool.hpp>
#include <event_ring/descriptor.hpp>
#include <event_ring/ring_buffer.hpp>
#include <event_ring/router.hpp>
#include <gtest/gtest.h>

namespace {
using ecs_cap::Capability;
using ecs_cap::PrimitiveKind;
using ecs_cap::Rights;
using event_ring::CompletionEntry;
using event_ring::CompletionKind;
using event_ring::FrameSliceDesc;
using event_ring::PayloadMode;
using event_ring::RingControl;
using event_ring::RingErr;
using event_ring::RingRouter;
using event_ring::SpscRingView;
using event_ring::SubmissionEntry;
using event_ring::SubmissionOp;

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

TEST(EventRingDescriptorSpec, EncodesAndDecodesTypedInlineAndFrameSlicePayloads) {
    auto sqe = SubmissionEntry::make_send(
        /*target=*/{.index = 1, .generation = 1},
        /*reply_ring=*/{.index = 2, .generation = 1},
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
            {.index = 1, .generation = 1}, /*ordinal=*/100u + i, /*correlation_id=*/i, i));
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
        router.grant_badged_send(*server_sb, server_ring->cap_slot, *client_a_sb, 0xA001ull);
    auto const cap_for_b =
        router.grant_badged_send(*server_sb, server_ring->cap_slot, *client_b_sb, 0xB002ull);
    ASSERT_TRUE(cap_for_a.has_value());
    ASSERT_TRUE(cap_for_b.has_value());

    // Client A and Client B submit requests concurrently.
    ASSERT_TRUE(router
                    .submit(*client_a_sb, *client_a_ring,
                            SubmissionEntry::make_send(*cap_for_a, client_a_ring->cap_slot,
                                                       /*ordinal=*/1, /*correlation_id=*/11,
                                                       ReadBlockReq{.lba = 100, .block_count = 2}))
                    .has_value());
    ASSERT_TRUE(router
                    .submit(*client_b_sb, *client_b_ring,
                            SubmissionEntry::make_send(*cap_for_b, client_b_ring->cap_slot,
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
    EXPECT_EQ(received[1].sender_badge, 0xB002ull);
    EXPECT_EQ(received[1].correlation_id, 22u);

    // Server replies out-of-order: Client B first, then Client A.
    ASSERT_TRUE(router
                    .submit(*server_sb, *server_ring,
                            SubmissionEntry::make_reply(
                                received[1].reply_token, /*ordinal=*/1, received[1].correlation_id,
                                ReadBlockResp{.bytes_transferred = 16384, .checksum = 0xBB}))
                    .has_value());
    ASSERT_TRUE(router
                    .submit(*server_sb, *server_ring,
                            SubmissionEntry::make_reply(
                                received[0].reply_token, /*ordinal=*/1, received[0].correlation_id,
                                ReadBlockResp{.bytes_transferred = 8192, .checksum = 0xAA}))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*server_sb, *server_ring), 2u);

    // Reusing a consumed one-shot ReplyToken must fail and deliver nothing more to Client B.
    ASSERT_TRUE(router
                    .submit(*server_sb, *server_ring,
                            SubmissionEntry::make_reply(
                                received[1].reply_token, /*ordinal=*/1, received[1].correlation_id,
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
        router.grant_badged_send(*server_sb, server_ring->cap_slot, *client_sb, 0x7777ull);
    ASSERT_TRUE(send_cap.has_value());

    // Client owns a read-write FrameObject capability and sends a zero-copy slice of it.
    auto const client_frame_slot =
        router.cap_table(*client_sb)
            ->insert(Capability::make(PrimitiveKind::FrameObject,
                                      Rights::Read | Rights::Write | Rights::Grant,
                                      /*entity_index=*/9, /*entity_generation=*/1, *client_q));
    ASSERT_TRUE(client_frame_slot.has_value());

    ASSERT_TRUE(router
                    .submit(*client_sb, *client_ring,
                            SubmissionEntry::make_frame_slice_send(
                                *send_cap, client_ring->cap_slot, *client_frame_slot,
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

    auto const transferred = router.cap_table(*server_sb)->resolve(slice->frame_slot, Rights::Read);
    ASSERT_TRUE(transferred.has_value());
    EXPECT_EQ(transferred->entity_index, 9u);
    EXPECT_EQ(router.cap_table(*server_sb)->resolve(slice->frame_slot, Rights::Write).error(),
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
    // cross-domain use-after-free), invalidates the pending ReplyToken, and delivers BadgeRevoked.
    EXPECT_EQ(events[1].kind, CompletionKind::BadgeRevoked);
    EXPECT_EQ(events[1].sender_badge, 0x7777ull);
    EXPECT_EQ(router.cap_table(*server_sb)->resolve(slice->frame_slot, Rights::Read).error(),
              ecs_cap::Err::InvalidCap);

    ASSERT_TRUE(router
                    .submit(*server_sb, *server_ring,
                            SubmissionEntry::make_reply(first_event.reply_token, /*ordinal=*/55,
                                                        901, u32{1}))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*server_sb, *server_ring), 0u);
}
} // namespace
