/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KV_VAULT_PROTOCOL_HPP
#define KV_VAULT_PROTOCOL_HPP 1

#include <ours/types.hpp>

#include <array>

#include <event_ring/descriptor.hpp>
#include <svc_coro/contract.hpp>
#include <svc_coro/state_vault.hpp>

namespace kv_vault {
/// Pointer-free Structure-of-Arrays service state surviving process crash and binary hot-respawn
/// inside a supervisor-supplied shared FrameObject page.
struct KvVaultSoaState {
    static constexpr usize MAX_SESSIONS = 16;

    std::array<u64, MAX_SESSIONS> session_badges{};
    std::array<u64, MAX_SESSIONS> session_totals{};
    u32 active_sessions = 0;
    u32 irq_wakeups = 0;
    u32 revocations = 0;
    u32 sub_sessions_minted = 0;

    [[nodiscard]]
    constexpr auto find_or_insert(u64 const badge) noexcept -> usize {
        if (badge == 0) {
            return MAX_SESSIONS;
        }
        usize free_idx = MAX_SESSIONS;
        for (usize i = 0; i < MAX_SESSIONS; ++i) {
            if (session_badges[i] == badge) {
                return i;
            }
            if (session_badges[i] == 0 && free_idx == MAX_SESSIONS) {
                free_idx = i;
            }
        }
        if (free_idx < MAX_SESSIONS) {
            session_badges[free_idx] = badge;
            session_totals[free_idx] = 0;
            ++active_sessions;
        }
        return free_idx;
    }

    constexpr auto erase_badge(u64 const badge) noexcept -> void {
        if (badge == 0) {
            return;
        }
        for (usize i = 0; i < MAX_SESSIONS; ++i) {
            if (session_badges[i] == badge) {
                session_badges[i] = 0;
                session_totals[i] = 0;
                if (active_sessions > 0) {
                    --active_sessions;
                }
                ++revocations;
                return;
            }
        }
    }
};

struct AccumReq {
    u64 delta = 0;
};

struct AccumResp {
    u64 total = 0;
    u32 generation = 0;
    u32 active_sessions = 0;

    constexpr auto operator==(AccumResp const &) const noexcept -> bool = default;
};

struct SnapshotResp {
    u64 caller_total = 0;
    u32 generation = 0;
    u32 irq_wakeups = 0;
    u32 revocations = 0;
    u32 sub_sessions_minted = 0;

    constexpr auto operator==(SnapshotResp const &) const noexcept -> bool = default;
};

struct IrqWaitResp {
    u64 timestamp = 0;
    u32 generation = 0;
    u32 irq_wakeups = 0;

    constexpr auto operator==(IrqWaitResp const &) const noexcept -> bool = default;
};

using KvAccumulate = svc_coro::RpcMethod<"ours.kv_vault.Accumulate", AccumReq, AccumResp>;
using KvSnapshot = svc_coro::RpcMethod<"ours.kv_vault.Snapshot", u32, SnapshotResp>;
using KvBindIrq = svc_coro::RpcMethod<"ours.kv_vault.BindIrq", event_ring::HandleTransferDesc, u32>;
using KvAwaitIrq = svc_coro::RpcMethod<"ours.kv_vault.AwaitIrq", u64, IrqWaitResp>;
using KvMintSubSession =
    svc_coro::RpcMethod<"ours.kv_vault.MintSubSession", u32, event_ring::HandleTransferDesc>;

using KvServiceProtocol =
    svc_coro::Protocol<KvAccumulate, KvSnapshot, KvBindIrq, KvAwaitIrq, KvMintSubSession>;
using KvServiceVault = svc_coro::StateVault<"ours.kv_vault.StateVault.v1", KvVaultSoaState>;
} // namespace kv_vault

#endif // #ifndef KV_VAULT_PROTOCOL_HPP
