/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/event_ring.hpp>
#include <ours/handle.hpp>
#include <ours/process_args.hpp>
#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>
#include <ours/vma.hpp>

#include <span>

#include <cstddef>

#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>
#include <kv_vault/protocol.hpp>
#include <ort/startup.hpp>
#include <svc_coro/contract.hpp>
#include <svc_coro/coro_host.hpp>

extern "C" auto main(int /*argc*/, char ** /*argv*/) -> int {
    using ours::Rights;
    using ours::RingEnterOptions;
    using ours::Status;
    using ours::Uandle;
    using ours::VmOptions;

    constexpr auto PAGE = ours::EVENT_RING_VMO_BYTES;
    constexpr auto RW = VmOptions::PermRead | VmOptions::PermWrite;

    auto const vma_root = ort::take_startup_handle(ours::HandleType::VmaRoot, 0);
    auto const ring_vmo = ort::take_startup_handle(ours::HandleType::User0, 0);
    auto const vault_vmo = ort::take_startup_handle(ours::HandleType::User1, 0);
    if (vma_root == Uandle::Invalid || ring_vmo == Uandle::Invalid ||
        vault_vmo == Uandle::Invalid) {
        return 2;
    }

    // Create this worker's EventRing handle from the supervisor-supplied ring VMO without Destroy.
    Uandle service_ring = Uandle::Invalid;
    if (ours::event_source_create(ring_vmo, 0,
                                  Rights::Read | Rights::Write | Rights::Transfer |
                                      Rights::Duplicate | Rights::Mint,
                                  &service_ring) != Status::Ok) {
        return 3;
    }

    ours::VirtAddr ring_addr{};
    ours::VirtAddr vault_addr{};
    if (ours::vma_map(vma_root, RW, 0, ring_vmo, 0, PAGE, &ring_addr) != Status::Ok ||
        ours::vma_map(vma_root, RW, 0, vault_vmo, 0, PAGE, &vault_addr) != Status::Ok) {
        return 4;
    }

    // Bootstrap VMO handles are no longer needed once mapped and imported into the CapTable.
    auto _ = ours::handle_close(ring_vmo);
    auto _ = ours::handle_close(vault_vmo);

    auto *const ring_page =
        reinterpret_cast<event_ring::SharedRingPage<ours::EVENT_RING_CAPACITY> *>(
            std::to_underlying(ring_addr));
    std::span<std::byte> const vault_span{
        reinterpret_cast<std::byte *>(std::to_underlying(vault_addr)), PAGE};

    auto vault = kv_vault::KvServiceVault::attach_or_init(vault_span);
    if (!vault.has_value()) {
        return 5;
    }

    event_ring::MappedRingEndpoint<ours::EVENT_RING_CAPACITY> endpoint{*ring_page, service_ring};
    svc_coro::CoroServiceHost<8, 512> host{};
    Uandle active_irq = Uandle::Invalid;

    auto handlers = svc_coro::Overloaded{
        [&](svc_coro::MethodTag<kv_vault::KvAccumulate>, svc_coro::HandlerContext & /*ctx*/,
            u64 const badge,
            kv_vault::AccumReq const req) -> svc_coro::SlabTask<kv_vault::AccumResp> {
            auto &st = vault->state();
            auto const idx = st.find_or_insert(badge);
            u64 next = 0;
            if (idx < kv_vault::KvVaultSoaState::MAX_SESSIONS) {
                st.session_totals[idx] += req.delta;
                next = st.session_totals[idx];
            }
            co_return kv_vault::AccumResp{
                .total = next,
                .generation = vault->boot_generation(),
                .active_sessions = st.active_sessions,
            };
        },
        [&](svc_coro::MethodTag<kv_vault::KvSnapshot>, svc_coro::HandlerContext & /*ctx*/,
            u64 const badge, u32 const /*unused*/) -> svc_coro::SlabTask<kv_vault::SnapshotResp> {
            auto const &st = vault->state();
            u64 total = 0;
            for (usize i = 0; i < kv_vault::KvVaultSoaState::MAX_SESSIONS; ++i) {
                if (st.session_badges[i] == badge && badge != 0) {
                    total = st.session_totals[i];
                    break;
                }
            }
            co_return kv_vault::SnapshotResp{
                .caller_total = total,
                .generation = vault->boot_generation(),
                .irq_wakeups = st.irq_wakeups,
                .revocations = st.revocations,
                .sub_sessions_minted = st.sub_sessions_minted,
            };
        },
        [&](svc_coro::MethodTag<kv_vault::KvBindIrq>, svc_coro::HandlerContext &ctx,
            u64 const /*badge*/,
            event_ring::HandleTransferDesc const xfer) -> svc_coro::SlabTask<u32> {
            active_irq = xfer.handles[0];
            auto const ok = ctx.submit_one_way(event_ring::SubmissionEntry::make_hw_bind(
                active_irq, endpoint.handle(), static_cast<u64>(xfer.user_tag)));
            co_return ok ? 1u : 0u;
        },
        [&](svc_coro::MethodTag<kv_vault::KvAwaitIrq>, svc_coro::HandlerContext &ctx,
            u64 const /*badge*/,
            u64 const irq_vector) -> svc_coro::SlabTask<kv_vault::IrqWaitResp> {
            auto const ts = co_await ctx.wait_and_ack_irq(active_irq, irq_vector);
            auto &st = vault->state();
            ++st.irq_wakeups;
            co_return kv_vault::IrqWaitResp{
                .timestamp = ts,
                .generation = vault->boot_generation(),
                .irq_wakeups = st.irq_wakeups,
            };
        },
        [&](svc_coro::MethodTag<kv_vault::KvMintSubSession>, svc_coro::HandlerContext & /*ctx*/,
            u64 const badge,
            u32 const sub_index) -> svc_coro::SlabTask<event_ring::HandleTransferDesc> {
            auto &st = vault->state();
            ++st.sub_sessions_minted;
            auto const sub_badge = (badge << 8u) | static_cast<u64>((sub_index & 0xFFu) | 1u);
            co_return event_ring::HandleTransferDesc::mint_badged(
                endpoint.handle(), Rights::Write, sub_badge, static_cast<u8>(sub_index & 0xFFu));
        },
    };

    auto on_revoked = [&](u64 const dead_badge) noexcept {
        vault->state().erase_badge(dead_badge);
    };

    // Single-syscall batched actor loop: flushes all outbound replies and HwToken Bind/Ack SQEs
    // produced on the previous turn, then blocks interruptibly until new CQ completions arrive.
    for (;;) {
        u32 submitted = 0;
        u32 cq_ready = 0;
        auto const st =
            ours::ring_enter(service_ring, 16, RingEnterOptions::Wait, &submitted, &cq_ready);
        if (st != Status::Ok) {
            return 0;
        }
        host.pump_protocol<kv_vault::KvServiceProtocol>(endpoint, handlers, on_revoked);
    }
}
