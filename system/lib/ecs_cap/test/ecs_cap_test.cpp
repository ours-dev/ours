/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <atomic>
#include <concepts>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <cstdint>

#include <ecs_cap/capability.hpp>
#include <ecs_cap/entity_id.hpp>
#include <ecs_cap/quota_pool.hpp>
#include <ecs_cap/soa_pool.hpp>
#include <gtest/gtest.h>

namespace {
using ecs_cap::Capability;
using ecs_cap::CapSlotId;
using ecs_cap::CapTable;
using ecs_cap::EntityId;
using ecs_cap::Err;
using ecs_cap::PrimitiveKind;
using ecs_cap::QuotaId;
using ecs_cap::QuotaLedger;
using ecs_cap::Rights;
using ecs_cap::SoaObjectPool;

struct EndpointTag {};
struct FrameTag {};

struct HotState {
    u64 head = 0;
    u64 tail = 0;
};

struct ColdMeta {
    u32 owner_domain = 0;
    u32 flags = 0;
};

/// What a pool hands out for a column: a component that can be written, unless the pool is const.
template <typename Pool>
using ColumnOf = decltype(std::declval<Pool &>().template column<HotState>(
    std::declval<EntityId<EndpointTag>>()));
using EndpointPool = SoaObjectPool<EndpointTag, 64, HotState, ColdMeta>;
static_assert(std::same_as<ColumnOf<EndpointPool>, ustl::Result<HotState *, Err>>);
static_assert(std::same_as<ColumnOf<EndpointPool const>, ustl::Result<HotState const *, Err>>);

// Different tags produce distinct, non-convertible ID types at compile time.
static_assert(!std::same_as<EntityId<EndpointTag>, EntityId<FrameTag>>);
static_assert(!std::convertible_to<EntityId<EndpointTag>, EntityId<FrameTag>>);
static_assert(std::is_trivially_copyable_v<EntityId<EndpointTag>>);
static_assert(sizeof(Capability) == 32);
static_assert(std::is_trivially_copyable_v<Capability>);

TEST(EntityIdSpec, TracksLiveParityAndRejectsDefaultConstructedId) {
    constexpr EntityId<EndpointTag> empty{};
    static_assert(!empty.alive());

    constexpr EntityId<EndpointTag> live{.index = 3, .generation = 1};
    static_assert(live.alive());

    constexpr EntityId<EndpointTag> freed{.index = 3, .generation = 2};
    static_assert(!freed.alive());
}

TEST(SoaObjectPoolSpec, IsolatesColumnsAndDefendsAgainstStaleGenerationAba) {
    QuotaLedger<8> ledger;
    auto const root_quota = ledger.create_root(4);
    ASSERT_TRUE(root_quota.has_value());

    SoaObjectPool<EndpointTag, 8, HotState, ColdMeta> pool;
    auto const first = pool.allocate(ledger, *root_quota, HotState{.head = 10, .tail = 20},
                                     ColdMeta{.owner_domain = 7, .flags = 1});
    ASSERT_TRUE(first.has_value());
    EXPECT_TRUE(first->alive());
    EXPECT_EQ(pool.live_count(), 1u);
    EXPECT_EQ(ledger.used(*root_quota), 1u);

    auto hot = pool.column<HotState>(*first);
    auto cold = pool.column<ColdMeta>(*first);
    ASSERT_TRUE(hot.has_value());
    ASSERT_TRUE(cold.has_value());
    EXPECT_EQ((*hot)->head, 10u);
    EXPECT_EQ((*hot)->tail, 20u);
    EXPECT_EQ((*cold)->owner_domain, 7u);

    // Destroying refunds the quota and invalidates the old generational handle.
    ASSERT_TRUE(pool.destroy(ledger, *first).has_value());
    EXPECT_EQ(pool.live_count(), 0u);
    EXPECT_EQ(ledger.used(*root_quota), 0u);
    EXPECT_EQ(pool.column<HotState>(*first).error(), Err::InvalidId);
    EXPECT_EQ(pool.destroy(ledger, *first).error(), Err::InvalidId);

    // Reallocating the same slot bumps generation to the next odd number; the old handle still
    // fails with InvalidId (ABA defense).
    auto const second = pool.allocate(ledger, *root_quota, HotState{.head = 99, .tail = 100},
                                      ColdMeta{.owner_domain = 8, .flags = 2});
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->index, first->index);
    EXPECT_NE(second->generation, first->generation);
    EXPECT_EQ(pool.column<HotState>(*first).error(), Err::InvalidId);
    EXPECT_EQ((*pool.column<HotState>(*second))->head, 99u);
}

TEST(CapabilitySpec, EnforcesMonotonicAttenuationAndOneWayBadgeStamping) {
    constexpr auto server_rights =
        Rights::Receive | Rights::Send | Rights::Grant | Rights::Mint | Rights::Manage;
    auto const root_cap = Capability::make(PrimitiveKind::EventRing, server_rights,
                                           /*entity_index=*/2, /*entity_generation=*/1,
                                           QuotaId{.index = 0, .generation = 1});

    // Narrowing rights without stamping a badge preserves Mint if included in mask.
    auto const delegated_minter = root_cap.attenuate(Rights::Send | Rights::Mint, /*new_badge=*/0);
    ASSERT_TRUE(delegated_minter.has_value());
    EXPECT_TRUE(ecs_cap::has_all(delegated_minter->rights, Rights::Send | Rights::Mint));
    EXPECT_FALSE(ecs_cap::has_all(delegated_minter->rights, Rights::Receive));
    EXPECT_EQ(delegated_minter->badge, 0u);

    // Stamping a client badge succeeds once and automatically strips Rights::Mint so the client
    // can never re-stamp or forge another client's identity.
    auto const client_a = delegated_minter->attenuate(Rights::Send | Rights::Mint | Rights::Receive,
                                                      /*new_badge=*/0xA001ull);
    ASSERT_TRUE(client_a.has_value());
    EXPECT_EQ(client_a->badge, 0xA001ull);
    EXPECT_EQ(client_a->rights, Rights::Send);
    EXPECT_FALSE(ecs_cap::has_all(client_a->rights, Rights::Mint));

    // Attempting to change an already-stamped badge is rejected with AccessDenied.
    EXPECT_EQ(client_a->attenuate(Rights::Send, /*new_badge=*/0xB002ull).error(),
              Err::AccessDenied);

    // Further narrowing rights on an already-badged capability (with new_badge == 0) is allowed
    // and keeps the original badge intact.
    auto const read_only_token = client_a->attenuate(Rights::None, /*new_badge=*/0);
    ASSERT_TRUE(read_only_token.has_value());
    EXPECT_EQ(read_only_token->badge, 0xA001ull);
    EXPECT_EQ(read_only_token->rights, Rights::None);

    // A capability lacking Rights::Mint cannot stamp a badge even if its current badge is 0.
    auto const unmintable = root_cap.attenuate(Rights::Send, /*new_badge=*/0);
    ASSERT_TRUE(unmintable.has_value());
    EXPECT_EQ(unmintable->attenuate(Rights::Send, /*new_badge=*/0xC003ull).error(),
              Err::AccessDenied);
}

TEST(QuotaAndRevocationSpec, HierarchicallyChargesAndCascadesContiguousRevocation) {
    QuotaLedger<8> ledger;
    auto const root = ledger.create_root(/*limit=*/5);
    ASSERT_TRUE(root.has_value());

    // Derive a child quota pool capped at 3 slots under root, and a grandchild capped at 2.
    auto const child = ledger.derive(*root, /*limit=*/3);
    ASSERT_TRUE(child.has_value());
    auto const grandchild = ledger.derive(*child, /*limit=*/2);
    ASSERT_TRUE(grandchild.has_value());

    SoaObjectPool<EndpointTag, 16, HotState, ColdMeta> pool;
    CapTable<16> caps;

    auto const root_ep = pool.allocate(ledger, *root, HotState{.head = 1}, ColdMeta{});
    auto const child_ep = pool.allocate(ledger, *child, HotState{.head = 2}, ColdMeta{});
    auto const grand_ep1 = pool.allocate(ledger, *grandchild, HotState{.head = 3}, ColdMeta{});
    auto const grand_ep2 = pool.allocate(ledger, *grandchild, HotState{.head = 4}, ColdMeta{});
    ASSERT_TRUE(root_ep.has_value());
    ASSERT_TRUE(child_ep.has_value());
    ASSERT_TRUE(grand_ep1.has_value());
    ASSERT_TRUE(grand_ep2.has_value());

    // Hierarchical accounting: root sees all 4 allocations; child sees 3; grandchild sees 2.
    EXPECT_EQ(ledger.used(*root), 4u);
    EXPECT_EQ(ledger.used(*child), 3u);
    EXPECT_EQ(ledger.used(*grandchild), 2u);

    // Grandchild limit (2) and child limit (3) are both full now.
    EXPECT_EQ(pool.allocate(ledger, *grandchild, HotState{}, ColdMeta{}).error(),
              Err::QuotaExhausted);
    EXPECT_EQ(pool.allocate(ledger, *child, HotState{}, ColdMeta{}).error(), Err::QuotaExhausted);

    // Install capabilities backed by root, child, and grandchild into CapTable.
    auto const c_root =
        caps.insert(Capability::make(PrimitiveKind::EventRing, Rights::Send | Rights::Receive,
                                     root_ep->index, root_ep->generation, *root));
    auto const c_child = caps.insert(Capability::make(PrimitiveKind::EventRing, Rights::Send,
                                                      child_ep->index, child_ep->generation, *child,
                                                      /*badge=*/101));
    auto const c_grand =
        caps.insert(Capability::make(PrimitiveKind::EventRing, Rights::Send, grand_ep1->index,
                                     grand_ep1->generation, *grandchild, /*badge=*/202));
    ASSERT_TRUE(c_root.has_value());
    ASSERT_TRUE(c_child.has_value());
    ASSERT_TRUE(c_grand.has_value());
    EXPECT_EQ(caps.live_count(), 3u);

    // Revoking `child` cascades to `grandchild` while leaving `root` untouched.
    ASSERT_TRUE(ledger.revoke(*child).has_value());
    EXPECT_FALSE(ledger.is_active(*child));
    EXPECT_FALSE(ledger.is_active(*grandchild));
    EXPECT_TRUE(ledger.is_active(*root));

    // O(N) contiguous sweep across CapTable and SoaObjectPool reclaims all child + grandchild
    // capabilities and objects, refunding root's usage from 4 down to 1!
    auto const swept_caps = caps.sweep_revoked(ledger);
    auto const swept_objs = pool.sweep_revoked(ledger);
    EXPECT_EQ(swept_caps, 2u);
    EXPECT_EQ(swept_objs, 3u);

    EXPECT_EQ(caps.live_count(), 1u);
    EXPECT_TRUE(caps.resolve(*c_root, Rights::Receive).has_value());
    EXPECT_EQ(caps.resolve(*c_child, Rights::Send).error(), Err::InvalidCap);
    EXPECT_EQ(caps.resolve(*c_grand, Rights::Send).error(), Err::InvalidCap);

    EXPECT_EQ(pool.live_count(), 1u);
    EXPECT_EQ(ledger.used(*root), 1u);
    EXPECT_TRUE(pool.column<HotState>(*root_ep).has_value());
    EXPECT_EQ(pool.column<HotState>(*child_ep).error(), Err::InvalidId);
    EXPECT_EQ(pool.column<HotState>(*grand_ep1).error(), Err::InvalidId);

    // Further allocations against a revoked quota pool fail immediately with Revoked.
    EXPECT_EQ(pool.allocate(ledger, *child, HotState{}, ColdMeta{}).error(), Err::Revoked);
}

TEST(CapTableConcurrencySpec, LocklessConcurrentInsertRemoveNeverTearsCapability) {
    CapTable<64> caps;
    std::atomic<u64> packed_slot{0};
    std::atomic<bool> stop{false};

    auto const make_invariant_cap = [](u32 const seq) noexcept -> Capability {
        auto const badge = (static_cast<u64>(seq) << 32u) | (seq ^ 0xA5A5'5A5Au);
        return Capability::make(PrimitiveKind::Endpoint, Rights::Send | Rights::Receive, seq,
                                (seq << 1u) | 1u, QuotaId{.index = seq & 7u, .generation = 1u},
                                badge);
    };

    std::thread writer([&]() {
        for (u32 seq = 1; seq <= 20000u; ++seq) {
            auto const inserted = caps.insert(make_invariant_cap(seq));
            ASSERT_TRUE(inserted.has_value());
            auto const raw = (static_cast<u64>(inserted->generation) << 32u) | inserted->index;
            packed_slot.store(raw, std::memory_order_release);
            auto const removed = caps.remove(*inserted);
            ASSERT_TRUE(removed.has_value());
            EXPECT_EQ(removed->entity_index, seq);
        }
        stop.store(true, std::memory_order_release);
    });

    std::vector<std::thread> readers;
    readers.reserve(4);
    for (usize r = 0; r < 4; ++r) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                auto const raw = packed_slot.load(std::memory_order_acquire);
                if (raw == 0u) {
                    continue;
                }
                CapSlotId const slot{
                    .index = static_cast<u32>(raw & 0xFFFF'FFFFull),
                    .generation = static_cast<u32>(raw >> 32u),
                };
                auto const resolved = caps.resolve(slot, Rights::Send);
                if (resolved.has_value()) {
                    auto const seq = resolved->entity_index;
                    auto const expected_badge =
                        (static_cast<u64>(seq) << 32u) | (seq ^ 0xA5A5'5A5Au);
                    EXPECT_EQ(resolved->kind, PrimitiveKind::Endpoint);
                    EXPECT_EQ(resolved->entity_generation, (seq << 1u) | 1u);
                    EXPECT_EQ(resolved->quota.index, seq & 7u);
                    EXPECT_EQ(resolved->badge, expected_badge);
                }
            }
        });
    }

    writer.join();
    for (auto &t: readers) {
        t.join();
    }
    EXPECT_EQ(caps.live_count(), 0u);
}
} // namespace
