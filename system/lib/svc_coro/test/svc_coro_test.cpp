/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <array>

#include <cstddef>

#include <event_ring/router.hpp>
#include <gtest/gtest.h>
#include <svc_coro/contract.hpp>
#include <svc_coro/coro_host.hpp>
#include <svc_coro/state_vault.hpp>

namespace {
using event_ring::CapTransferDesc;
using event_ring::RingRouter;
using event_ring::SubmissionEntry;
using svc_coro::CoroServiceHost;
using svc_coro::CoroSlabPool;
using svc_coro::HandlerContext;
using svc_coro::MethodTag;
using svc_coro::Overloaded;
using svc_coro::Protocol;
using svc_coro::RpcMethod;
using svc_coro::ScopedSlabBinding;
using svc_coro::SlabTask;
using svc_coro::StateVault;

struct IoReadReq {
    u32 device_id = 0;
    u32 irq_vector = 0;
};

struct IoReadResp {
    u64 irq_timestamp = 0;
    u32 lease_epoch = 0;
    u32 status_code = 0;

    constexpr auto operator==(IoReadResp const &) const noexcept -> bool = default;
};

using IoReadMethod = RpcMethod<"blk.IoRead", IoReadReq, IoReadResp>;
using LeaseAcquireMethod = RpcMethod<"dev.Acquire", u32, u32>;
using OpenSessionMethod = RpcMethod<"dev.OpenSession", u64, CapTransferDesc>;
using BackendValidateMethod = RpcMethod<"auth.Validate", u64, u64>;
using FrontendProtocol = Protocol<IoReadMethod, OpenSessionMethod>;

static_assert(IoReadMethod::ORDINAL != LeaseAcquireMethod::ORDINAL);
static_assert(FrontendProtocol::METHOD_COUNT == 2);

/// RAII resource guard living on a coroutine's stack frame to prove that destroying a suspended
/// coroutine on BadgeRevoked deterministically unwinds local leases without leaks.
class ScopedDevicePin final {
  public:
    explicit ScopedDevicePin(u32 &counter) noexcept : m_counter(&counter) {
        ++(*m_counter);
    }
    ScopedDevicePin(ScopedDevicePin const &) = delete;
    auto operator=(ScopedDevicePin const &) -> ScopedDevicePin & = delete;

    ~ScopedDevicePin() {
        if (m_counter != nullptr) {
            --(*m_counter);
        }
    }

  private:
    u32 *m_counter;
};

auto sample_sleeping_coro(HandlerContext &ctx, u32 &pin_count, u32 const irq)
    -> SlabTask<IoReadResp> {
    ScopedDevicePin pin{pin_count};
    auto const ts = co_await ctx.wait_for_irq(irq);
    co_return IoReadResp{.irq_timestamp = ts, .lease_epoch = 1, .status_code = 0};
}

TEST(SvcCoroSlabSpec, EnforcesZeroHeapFixedSlabAllocationAndBackpressure) {
    CoroSlabPool<512, 2> pool;
    ScopedSlabBinding bind{pool};

    CoroServiceHost<4, 512> host;
    HandlerContext ctx{host, /*slot=*/0};
    u32 active_pins = 0;

    auto t1 = sample_sleeping_coro(ctx, active_pins, 10);
    auto t2 = sample_sleeping_coro(ctx, active_pins, 11);
    ASSERT_TRUE(t1.valid());
    ASSERT_TRUE(t2.valid());
    EXPECT_EQ(pool.used(), 2u);

    // Pool is at capacity (2 frames): allocation fails gracefully without throwing under
    // -fno-exceptions, returning an invalid SlabTask for clean backpressure.
    auto t3 = sample_sleeping_coro(ctx, active_pins, 12);
    EXPECT_FALSE(t3.valid());
    EXPECT_EQ(pool.used(), 2u);

    // Releasing t1 returns its slab slot immediately so a new coroutine can be spawned.
    t1.reset();
    EXPECT_EQ(pool.used(), 1u);
    auto t4 = sample_sleeping_coro(ctx, active_pins, 13);
    EXPECT_TRUE(t4.valid());
    EXPECT_EQ(pool.used(), 2u);
}

TEST(SvcCoroHostSpec, SuspendsOnIrqCancelsRevokedClientFrameAndDeliversTypedReply) {
    RingRouter<8, 8, 16, 8> router;
    auto const server_q = router.quotas().create_root(16);
    auto const client_a_q = router.quotas().create_root(8);
    auto const client_b_q = router.quotas().create_root(8);

    auto const server_sb = router.create_sandbox(*server_q);
    auto const client_a_sb = router.create_sandbox(*client_a_q);
    auto const client_b_sb = router.create_sandbox(*client_b_q);

    auto const server_ring = router.create_ring(*server_sb);
    auto const client_a_ring = router.create_ring(*client_a_sb);
    auto const client_b_ring = router.create_ring(*client_b_sb);

    auto const cap_a =
        router.grant_badged_send(*server_sb, server_ring->cap_slot, *client_a_sb, 0xA1ull);
    auto const cap_b =
        router.grant_badged_send(*server_sb, server_ring->cap_slot, *client_b_sb, 0xB2ull);
    ASSERT_TRUE(cap_a.has_value());
    ASSERT_TRUE(cap_b.has_value());

    CoroServiceHost<8, 512> host;
    u32 active_pins = 0;
    u64 last_revoked_badge = 0;

    auto dispatch_fn = [&](HandlerContext &ctx, u64 const /*badge*/,
                           IoReadReq const req) -> SlabTask<IoReadResp> {
        ScopedDevicePin pin{active_pins};
        auto const ts = co_await ctx.wait_for_irq(req.irq_vector);
        co_return IoReadResp{.irq_timestamp = ts, .lease_epoch = req.device_id, .status_code = 0};
    };

    // Both Client A and Client B issue IoReadMethod requests that will suspend on IRQ 33.
    ASSERT_TRUE(router
                    .submit(*client_a_sb, *client_a_ring,
                            SubmissionEntry::make_send(*cap_a, client_a_ring->cap_slot,
                                                       IoReadMethod::ORDINAL,
                                                       /*correlation_id=*/101,
                                                       IoReadReq{.device_id = 7, .irq_vector = 33}))
                    .has_value());
    ASSERT_TRUE(router
                    .submit(*client_b_sb, *client_b_ring,
                            SubmissionEntry::make_send(*cap_b, client_b_ring->cap_slot,
                                                       IoReadMethod::ORDINAL,
                                                       /*correlation_id=*/202,
                                                       IoReadReq{.device_id = 8, .irq_vector = 33}))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_a_sb, *client_a_ring), 1u);
    EXPECT_EQ(*router.flush_submissions(*client_b_sb, *client_b_ring), 1u);

    // Pump server ring: both coroutines start, enter ScopedDevicePin, and suspend on IRQ 33.
    host.pump<IoReadMethod>(router, *server_sb, *server_ring, dispatch_fn,
                            [&](u64 const dead) { last_revoked_badge = dead; });
    EXPECT_EQ(active_pins, 2u);
    EXPECT_EQ(host.in_flight_count(), 2u);
    EXPECT_EQ(host.slab_used(), 2u);

    // Client B crashes / has its quota revoked BEFORE IRQ 33 arrives!
    ASSERT_TRUE(
        router.revoke_quota_and_notify(*client_b_q, server_ring->ring_id, 0xB2ull).has_value());
    host.pump<IoReadMethod>(router, *server_sb, *server_ring, dispatch_fn,
                            [&](u64 const dead) { last_revoked_badge = dead; });

    // Client B's coroutine frame was destroyed immediately: its stack-local ScopedDevicePin ran
    // its destructor (active_pins: 2 -> 1) and its slab slot was reclaimed (slab_used: 2 -> 1)!
    EXPECT_EQ(last_revoked_badge, 0xB2ull);
    EXPECT_EQ(active_pins, 1u);
    EXPECT_EQ(host.in_flight_count(), 1u);
    EXPECT_EQ(host.slab_used(), 1u);

    // Now hardware IRQ 33 fires: Client A's coroutine resumes, finishes, releases its pin, and
    // flushes its reply to Client A's completion ring.
    ASSERT_TRUE(router.post_irq(server_ring->ring_id, /*irq_vector=*/33, /*timestamp=*/777888ull)
                    .has_value());
    host.pump<IoReadMethod>(router, *server_sb, *server_ring, dispatch_fn,
                            [&](u64 const dead) { last_revoked_badge = dead; });
    EXPECT_EQ(*router.flush_submissions(*server_sb, *server_ring), 1u);

    EXPECT_EQ(active_pins, 0u);
    EXPECT_EQ(host.in_flight_count(), 0u);
    EXPECT_EQ(host.slab_used(), 0u);

    usize a_got = 0;
    ASSERT_TRUE(router
                    .drain_completions(*client_a_ring, 4,
                                       [&](event_ring::CompletionEntry const &cqe) {
                                           ++a_got;
                                           EXPECT_EQ(cqe.correlation_id, 101u);
                                           auto const resp = cqe.read_inline<IoReadResp>();
                                           ASSERT_TRUE(resp.has_value());
                                           EXPECT_EQ(*resp, (IoReadResp{.irq_timestamp = 777888ull,
                                                                        .lease_epoch = 7,
                                                                        .status_code = 0}));
                                       })
                    .has_value());
    EXPECT_EQ(a_got, 1u);
}

TEST(SvcCoroProtocolSpec, DispatchesMultiMethodProtocolWithNestedSubRpcAndCapTransfer) {
    RingRouter<8, 8, 16, 8> router;
    auto const frontend_q = router.quotas().create_root(32);
    auto const backend_q = router.quotas().create_root(16);
    auto const client_q = router.quotas().create_root(16);

    auto const frontend_sb = router.create_sandbox(*frontend_q);
    auto const backend_sb = router.create_sandbox(*backend_q);
    auto const client_sb = router.create_sandbox(*client_q);

    auto const frontend_ring = router.create_ring(*frontend_sb);
    auto const session_ring = router.create_ring(*frontend_sb);
    auto const backend_ring = router.create_ring(*backend_sb);
    auto const client_ring = router.create_ring(*client_sb);

    auto const client_to_frontend =
        router.grant_badged_send(*frontend_sb, frontend_ring->cap_slot, *client_sb, 0xC11Eull);
    auto const frontend_to_backend =
        router.grant_badged_send(*backend_sb, backend_ring->cap_slot, *frontend_sb, 0xF20Eull);
    ASSERT_TRUE(client_to_frontend.has_value());
    ASSERT_TRUE(frontend_to_backend.has_value());

    CoroServiceHost<8, 512> frontend_host;
    CoroServiceHost<4, 256> backend_host;

    auto frontend_handlers = Overloaded{
        [&](MethodTag<IoReadMethod>, HandlerContext &ctx, u64 const /*badge*/,
            IoReadReq const req) -> SlabTask<IoReadResp> {
            auto const ts = co_await ctx.wait_for_irq(req.irq_vector);
            co_return IoReadResp{
                .irq_timestamp = ts,
                .lease_epoch = req.device_id,
                .status_code = 0,
            };
        },
        [&](MethodTag<OpenSessionMethod>, HandlerContext &ctx, u64 const badge,
            u64 const secret_nonce) -> SlabTask<CapTransferDesc> {
            // Suspend mid-handler on a nested sub-RPC to backend_ring over the exact same CQ!
            auto const derived_badge = co_await ctx.call<BackendValidateMethod>(
                *frontend_to_backend, badge ^ secret_nonce);
            co_return CapTransferDesc{
                .cap_slot = session_ring->cap_slot,
                .rights_mask = ecs_cap::Rights::Send,
                .expected_kind = ecs_cap::PrimitiveKind::EventRing,
                .tag = 0x77u,
                .badge_or_offset = derived_badge.value_or(0u),
            };
        },
    };

    auto backend_handler = [&](HandlerContext & /*ctx*/, u64 const /*badge*/,
                               u64 const token) -> SlabTask<u64> {
        co_return (token << 4u) | 0xFull;
    };

    // Client submits BOTH methods concurrently onto frontend_ring:
    //   1) IoReadMethod (suspends on IRQ 44, returns IoReadResp)
    //   2) OpenSessionMethod (suspends on nested sub-RPC to backend_ring, returns CapTransferDesc)
    ASSERT_TRUE(router
                    .submit(*client_sb, *client_ring,
                            SubmissionEntry::make_send(*client_to_frontend, client_ring->cap_slot,
                                                       IoReadMethod::ORDINAL, /*correlation_id=*/11,
                                                       IoReadReq{.device_id = 3, .irq_vector = 44}))
                    .has_value());
    ASSERT_TRUE(router
                    .submit(*client_sb, *client_ring,
                            SubmissionEntry::make_send(*client_to_frontend, client_ring->cap_slot,
                                                       OpenSessionMethod::ORDINAL,
                                                       /*correlation_id=*/22, u64{0x00AAull}))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*client_sb, *client_ring), 2u);

    // Pump frontend: IoRead suspends on IRQ 44, OpenSession emits sub-RPC SQE to backend_ring.
    frontend_host.pump_protocol<FrontendProtocol>(router, *frontend_sb, *frontend_ring,
                                                  frontend_handlers, [](u64) {});
    EXPECT_EQ(frontend_host.in_flight_count(), 2u);
    EXPECT_EQ(*router.flush_submissions(*frontend_sb, *frontend_ring), 1u);

    // Backend processes BackendValidateMethod and replies to frontend_ring.
    backend_host.pump<BackendValidateMethod>(router, *backend_sb, *backend_ring, backend_handler,
                                             [](u64) {});
    EXPECT_EQ(*router.flush_submissions(*backend_sb, *backend_ring), 1u);

    // Pump frontend: OpenSession resumes from RpcResponse and emits a CapTransfer reply while
    // IoRead remains suspended waiting for IRQ 44!
    frontend_host.pump_protocol<FrontendProtocol>(router, *frontend_sb, *frontend_ring,
                                                  frontend_handlers, [](u64) {});
    EXPECT_EQ(frontend_host.in_flight_count(), 1u);
    EXPECT_EQ(*router.flush_submissions(*frontend_sb, *frontend_ring), 1u);

    // Now fire IRQ 44 and pump frontend to complete IoReadMethod as well.
    ASSERT_TRUE(router.post_irq(frontend_ring->ring_id, /*irq_vector=*/44, /*timestamp=*/999111ull)
                    .has_value());
    frontend_host.pump_protocol<FrontendProtocol>(router, *frontend_sb, *frontend_ring,
                                                  frontend_handlers, [](u64) {});
    EXPECT_EQ(frontend_host.in_flight_count(), 0u);
    EXPECT_EQ(*router.flush_submissions(*frontend_sb, *frontend_ring), 1u);

    ecs_cap::CapSlotId received_session_cap{};
    IoReadResp received_io{};
    ASSERT_TRUE(router
                    .drain_completions(*client_ring, 4,
                                       [&](event_ring::CompletionEntry const &cqe) {
                                           if (cqe.correlation_id == 22u) {
                                               auto const xfer = cqe.read_cap_transfer();
                                               ASSERT_TRUE(xfer.has_value());
                                               EXPECT_EQ(xfer->tag, 0x77u);
                                               received_session_cap = xfer->cap_slot;
                                           } else if (cqe.correlation_id == 11u) {
                                               auto const io = cqe.read_inline<IoReadResp>();
                                               ASSERT_TRUE(io.has_value());
                                               received_io = *io;
                                           }
                                       })
                    .has_value());
    EXPECT_EQ(received_io,
              (IoReadResp{.irq_timestamp = 999111ull, .lease_epoch = 3, .status_code = 0}));
    ASSERT_TRUE(received_session_cap.alive());

    auto const resolved =
        router.cap_table(*client_sb)->resolve(received_session_cap, ecs_cap::Rights::Send);
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(resolved->badge, ((0xC11Eull ^ 0x00AAull) << 4u) | 0xFull);
}

struct LeaseSoaTable {
    std::array<u64, 16> owner_badges{};
    std::array<u32, 16> renewals{};
};

TEST(StateVaultSpec, HotRecoversPointerFreeServiceStateAcrossCrashWithoutClientReconnect) {
    // Supervisor-owned shared FrameObject page backing the service's pointer-free SoA tables.
    alignas(64) std::array<std::byte, 1024> supervisor_vault_page{};

    RingRouter<8, 8, 16, 8> router;
    auto const server_q = router.quotas().create_root(16);
    auto const client_a_q = router.quotas().create_root(8);
    auto const client_b_q = router.quotas().create_root(8);

    auto const server_sb = router.create_sandbox(*server_q);
    auto const client_a_sb = router.create_sandbox(*client_a_q);
    auto const client_b_sb = router.create_sandbox(*client_b_q);

    auto const server_ring = router.create_ring(*server_sb);
    auto const client_a_ring = router.create_ring(*client_a_sb);
    auto const client_b_ring = router.create_ring(*client_b_sb);

    auto const cap_a =
        router.grant_badged_send(*server_sb, server_ring->cap_slot, *client_a_sb, 0xA1ull);
    auto const cap_b =
        router.grant_badged_send(*server_sb, server_ring->cap_slot, *client_b_sb, 0xB2ull);

    // --- Service Process Generation 1 ---
    {
        auto vault_v1 =
            StateVault<"dev.lease.v1", LeaseSoaTable>::attach_or_init(supervisor_vault_page);
        ASSERT_TRUE(vault_v1.has_value());
        EXPECT_EQ(vault_v1->boot_generation(), 1u);

        CoroServiceHost<4, 512> host_v1;
        auto handler_v1 = [&](HandlerContext &, u64 const badge, u32 const dev) -> SlabTask<u32> {
            auto &s = vault_v1->state();
            if (s.owner_badges[dev] != 0 && s.owner_badges[dev] != badge) {
                co_return 0u; // Denied: owned by another client
            }
            s.owner_badges[dev] = badge;
            co_return ++s.renewals[dev];
        };

        // Client A acquires device #3.
        ASSERT_TRUE(router
                        .submit(*client_a_sb, *client_a_ring,
                                SubmissionEntry::make_send(*cap_a, client_a_ring->cap_slot,
                                                           LeaseAcquireMethod::ORDINAL, 1, u32{3}))
                        .has_value());
        EXPECT_EQ(*router.flush_submissions(*client_a_sb, *client_a_ring), 1u);
        host_v1.pump<LeaseAcquireMethod>(router, *server_sb, *server_ring, handler_v1, [](u64) {});
        EXPECT_EQ(*router.flush_submissions(*server_sb, *server_ring), 1u);

        u32 token = 0;
        ASSERT_TRUE(router
                        .drain_completions(
                            *client_a_ring, 1,
                            [&](auto const &cqe) { token = *cqe.template read_inline<u32>(); })
                        .has_value());
        EXPECT_EQ(token, 1u);
        // Generation 1 process now crashes / exits (host_v1 and vault_v1 wrapper destroyed).
    }

    // --- Service Process Generation 2 (Restarted / Hot-Swapped Binary) ---
    // Supervisor re-injects the exact same vault_page and server_ring. Clients never reconnect!
    {
        auto vault_v2 =
            StateVault<"dev.lease.v1", LeaseSoaTable>::attach_or_init(supervisor_vault_page);
        ASSERT_TRUE(vault_v2.has_value());
        EXPECT_EQ(vault_v2->boot_generation(), 2u);

        CoroServiceHost<4, 512> host_v2;
        auto handler_v2 = [&](HandlerContext &, u64 const badge, u32 const dev) -> SlabTask<u32> {
            auto &s = vault_v2->state();
            if (s.owner_badges[dev] != 0 && s.owner_badges[dev] != badge) {
                co_return 0u;
            }
            s.owner_badges[dev] = badge;
            co_return ++s.renewals[dev];
        };

        // Client B tries to steal device #3 -> DENIED (0), because Vault preserved Client A's lease!
        ASSERT_TRUE(router
                        .submit(*client_b_sb, *client_b_ring,
                                SubmissionEntry::make_send(*cap_b, client_b_ring->cap_slot,
                                                           LeaseAcquireMethod::ORDINAL, 2, u32{3}))
                        .has_value());
        // Client A renews device #3 using its original badged capability -> SUCCEEDS (renewal = 2)!
        ASSERT_TRUE(router
                        .submit(*client_a_sb, *client_a_ring,
                                SubmissionEntry::make_send(*cap_a, client_a_ring->cap_slot,
                                                           LeaseAcquireMethod::ORDINAL, 3, u32{3}))
                        .has_value());
        EXPECT_EQ(*router.flush_submissions(*client_b_sb, *client_b_ring), 1u);
        EXPECT_EQ(*router.flush_submissions(*client_a_sb, *client_a_ring), 1u);

        host_v2.pump<LeaseAcquireMethod>(router, *server_sb, *server_ring, handler_v2, [](u64) {});
        EXPECT_EQ(*router.flush_submissions(*server_sb, *server_ring), 2u);

        u32 b_ans = 99;
        u32 a_ans = 0;
        ASSERT_TRUE(router
                        .drain_completions(
                            *client_b_ring, 1,
                            [&](auto const &cqe) { b_ans = *cqe.template read_inline<u32>(); })
                        .has_value());
        ASSERT_TRUE(router
                        .drain_completions(
                            *client_a_ring, 1,
                            [&](auto const &cqe) { a_ans = *cqe.template read_inline<u32>(); })
                        .has_value());
        EXPECT_EQ(b_ans, 0u);
        EXPECT_EQ(a_ans, 2u);
    }
}

using WatchChildMethod = RpcMethod<"sup.WatchChild", u64, i64>;

TEST(SvcCoroV2Spec, SuspendsOnTimerExpiredAndSignalObservedCompletions) {
    RingRouter<8, 8, 16, 8> router;
    auto const sup_q = router.quotas().create_root(16);
    auto const cli_q = router.quotas().create_root(8);

    auto const sup_sb = router.create_sandbox(*sup_q);
    auto const cli_sb = router.create_sandbox(*cli_q);
    auto const sup_ring = router.create_ring(*sup_sb);
    auto const cli_ring = router.create_ring(*cli_sb);
    auto const send_cap = router.grant_badged_send(*sup_sb, sup_ring->cap_slot, *cli_sb, 0x55AAull);

    CoroServiceHost<4, 512> host;
    auto handler = [&](HandlerContext &ctx, u64 const /*badge*/,
                       u64 const child_tag) -> SlabTask<i64> {
        auto const fired_at = co_await ctx.wait_for_timer(child_tag);
        auto const sig = co_await ctx.wait_for_signal(child_tag ^ 0x1ull);
        co_return static_cast<i64>(fired_at.value_or(0u)) + sig->aux_code;
    };

    ASSERT_TRUE(router
                    .submit(*cli_sb, *cli_ring,
                            SubmissionEntry::make_send(*send_cap, cli_ring->cap_slot,
                                                       WatchChildMethod::ORDINAL, /*corr=*/7,
                                                       u64{0x9000ull}))
                    .has_value());
    EXPECT_EQ(*router.flush_submissions(*cli_sb, *cli_ring), 1u);

    host.pump<WatchChildMethod>(router, *sup_sb, *sup_ring, handler, [](u64) {});
    EXPECT_EQ(host.in_flight_count(), 1u);

    // 1. Monotonic timer expires -> coroutine advances from wait_for_timer to wait_for_signal!
    ASSERT_TRUE(router.post_timer(sup_ring->ring_id, 0x9000ull, /*timestamp=*/1000ull).has_value());
    host.pump<WatchChildMethod>(router, *sup_sb, *sup_ring, handler, [](u64) {});
    EXPECT_EQ(host.in_flight_count(), 1u);

    // 2. Child process exit signal arrives -> coroutine completes and emits reply!
    ASSERT_TRUE(router
                    .post_signal(sup_ring->ring_id, 0x9001ull,
                                 event_ring::SignalObservedPayload{
                                     .asserted_signals = 1u << 3u,
                                     .canceled = 0u,
                                     .aux_code = 42,
                                 })
                    .has_value());
    host.pump<WatchChildMethod>(router, *sup_sb, *sup_ring, handler, [](u64) {});
    EXPECT_EQ(host.in_flight_count(), 0u);
    EXPECT_EQ(*router.flush_submissions(*sup_sb, *sup_ring), 1u);

    i64 observed = 0;
    ASSERT_TRUE(
        router
            .drain_completions(
                *cli_ring, 4, [&](auto const &cqe) { observed = *cqe.template read_inline<i64>(); })
            .has_value());
    EXPECT_EQ(observed, 1042);
}
} // namespace
