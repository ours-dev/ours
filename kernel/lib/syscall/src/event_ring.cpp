/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include <event_ring_k/engine.hpp>
#include <ours/event_ring.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

namespace ours::syscall {
using event_ring_k::KernelRingEngine;
using object::KernelHandle;
using object::ProcessDispatcher;
using object::VmoDispatcher;

namespace {
    constexpr u32 VALID_RING_ENTER_OPTIONS =
        std::to_underlying(RingEnterOptions::Wait) | std::to_underlying(RingEnterOptions::WaitSend);

    [[nodiscard]]
    constexpr auto has_unknown_enter_options(RingEnterOptions const options) noexcept -> bool {
        return (std::to_underlying(options) & ~VALID_RING_ENTER_OPTIONS) != 0u;
    }

    FORCE_INLINE
    auto sync_sandbox_token(ProcessDispatcher &process, u64 const before, u64 const after) noexcept
        -> void {
        if (after != 0 && after != before) {
            process.set_sandbox_token(after);
        }
    }
} // namespace

/// Allocates a logical service Endpoint decoupling badged client routing identity from attached
/// physical SPSC worker EventRings.
auto endpoint_create(EndpointCreateOptions const options,
                     user_copy::UserOutPtr<CapToken> const cap_out) -> Status {
    if (options != EndpointCreateOptions::None ||
        !user_copy::is_user_range(cap_out.address(), sizeof(CapToken))) {
        return Status::InvArgs;
    }
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    CapToken minted = CapToken::Invalid;
    if (auto const st = engine.create_endpoint(domain_koid, options, &minted, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);

    if (auto const st = cap_out.copy_to_user(minted); st != Status::Ok) {
        auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
        return st;
    }
    return Status::Ok;
}

/// Allocates a pinned physically contiguous shared-memory EventRing (`16..256` entries) and
/// publishes both its capability token and its mappable VMO handle in rollback-safe order.
auto ring_create(RingCreateOptions const options, user_copy::UserOutPtr<CapToken> const cap_out,
                 user_copy::UserOutPtr<ours::Uandle> const vmo_out) -> Status {
    if (ring_capacity_from_options(options) == 0u ||
        !user_copy::is_user_range(cap_out.address(), sizeof(CapToken)) ||
        !user_copy::is_user_range(vmo_out.address(), sizeof(ours::Uandle))) {
        return Status::InvArgs;
    }

    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    CapToken minted = CapToken::Invalid;
    KernelHandle<VmoDispatcher> vmo;
    Rights vmo_rights = Rights::None;
    if (auto const st = engine.create_ring(domain_koid, options, &minted, &vmo, &vmo_rights,
                                           nullptr, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);

    auto handle =
        object::Handle::make(KernelHandle<object::Dispatcher>(ustl::move(vmo)), vmo_rights);
    if (!handle) {
        auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
        return Status::NoResource;
    }

    auto &table = process->handle_table();
    if (auto const st = cap_out.copy_to_user(minted); st != Status::Ok) {
        auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
        return st;
    }
    if (auto const st = vmo_out.copy_to_user(table.value_of(*handle)); st != Status::Ok) {
        auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
        return st;
    }

    auto _ = table.add(ustl::move(handle));
    return Status::Ok;
}

/// Derives a narrower or one-way badged capability from |src_cap| (`BadHandle > AccessDenied >
/// InvArgs`, design 4.5), rolling back the minted slot if copying |out_cap| faults.
auto cap_attenuate(CapToken const src_cap, CapRights const rights_mask, u64 const badge,
                   user_copy::UserOutPtr<CapToken> const out_cap) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    if (auto const st =
            engine.precheck_attenuate(domain_koid, src_cap, rights_mask, badge, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);
    if (!user_copy::is_user_range(out_cap.address(), sizeof(CapToken))) {
        return Status::InvArgs;
    }

    CapToken derived = CapToken::Invalid;
    if (auto const st =
            engine.attenuate_cap(domain_koid, src_cap, rights_mask, badge, &derived, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    if (auto const st = out_cap.copy_to_user(derived); st != Status::Ok) {
        auto _ = engine.revoke_cap(domain_koid, derived, CapToken::Invalid, &cached_tok);
        return st;
    }
    return Status::Ok;
}

/// Revokes |target_cap| and optionally posts a `BadgeRevoked` completion onto |notify_ring_cap|.
auto cap_revoke(CapToken const target_cap, CapToken const notify_ring_cap) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto const st = KernelRingEngine::global().revoke_cap(process->koid(), target_cap,
                                                          notify_ring_cap, &cached_tok);
    sync_sandbox_token(*process, before_tok, cached_tok);
    return st;
}

/// Commits up to |max_submit| SQ descriptors from |ring_cap| and reports committed submissions and
/// ready CQ completions, optionally blocking up to |deadline| on send backpressure (`WaitSend`)
/// and/or completion arrival (`Wait`). Resolves |ring_cap| ahead of option and pointer checks.
auto ring_enter(CapToken const ring_cap, u32 const max_submit, RingEnterOptions const options,
                Instant const deadline, user_copy::UserOutPtr<u32> const submitted_out,
                user_copy::UserOutPtr<u32> const cq_ready_out) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    if (auto const st = engine.validate_enter_cap(domain_koid, ring_cap, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);
    if (has_unknown_enter_options(options) ||
        !user_copy::is_user_range(submitted_out.address(), sizeof(u32)) ||
        !user_copy::is_user_range(cq_ready_out.address(), sizeof(u32))) {
        return Status::InvArgs;
    }

    u32 submitted = 0;
    u32 cq_ready = 0;
    auto const st = engine.enter_ring(domain_koid, ring_cap, max_submit, options, deadline,
                                      &submitted, &cq_ready, &cached_tok);
    if (st != Status::Ok && st != Status::TimeOut && st != Status::ShouldWait) {
        return st;
    }
    if (auto const copy_st = submitted_out.copy_to_user(submitted); copy_st != Status::Ok) {
        return copy_st;
    }
    if (auto const copy_st = cq_ready_out.copy_to_user(cq_ready); copy_st != Status::Ok) {
        return copy_st;
    }
    return st;
}
} // namespace ours::syscall
