/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include <event_ring_k/engine.hpp>
#include <ours/event_ring.hpp>
#include <ours/irq/mod.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/resource_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/rights.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

namespace ours::syscall {
namespace {
    using event_ring_k::KernelRingEngine;
    using object::Dispatcher;
    using object::ProcessDispatcher;
    using object::ResourceDispatcher;
    using object::VmoDispatcher;

    constexpr u32 VALID_CAP_RIGHTS_MASK =
        std::to_underlying(CapRights::Read) | std::to_underlying(CapRights::Write) |
        std::to_underlying(CapRights::Execute) | std::to_underlying(CapRights::Send) |
        std::to_underlying(CapRights::Receive) | std::to_underlying(CapRights::Grant) |
        std::to_underlying(CapRights::Mint) | std::to_underlying(CapRights::Manage);

    constexpr u32 HW_TOKEN_MAX_RIGHTS =
        std::to_underlying(CapRights::Receive) | std::to_underlying(CapRights::Send) |
        std::to_underlying(CapRights::Grant) | std::to_underlying(CapRights::Manage);

    constexpr u32 ASYNC_TOKEN_MAX_RIGHTS = std::to_underlying(CapRights::Receive) |
                                           std::to_underlying(CapRights::Grant) |
                                           std::to_underlying(CapRights::Manage);

    [[nodiscard]]
    constexpr auto has_unknown_rights_bits(CapRights const rights) noexcept -> bool {
        return (std::to_underlying(rights) & ~VALID_CAP_RIGHTS_MASK) != 0u;
    }

    [[nodiscard]]
    constexpr auto is_signal_importable_type(ObjectType const type) noexcept -> bool {
        return type == ObjectType::Process || type == ObjectType::Thread || type == ObjectType::Job;
    }

    FORCE_INLINE
    auto sync_sandbox_token(ProcessDispatcher &process, u64 const before, u64 const after) noexcept
        -> void {
        if (after != 0 && after != before) {
            process.set_sandbox_token(after);
        }
    }
} // namespace

/// Isolated coexistence bridge converting a bootstrap VMO, IRQ resource, synthetic interrupt/timer
/// selector (`HW_TOKEN_VIRTUAL`, `EVENT_SOURCE_TIMER`), or task handle (`Process`, `Thread`, `Job`)
/// into an ECS `CapToken` inside the caller's capability table.
auto cap_import(ours::Uandle const handle, u64 const aux, CapRights const rights_mask,
                user_copy::UserOutPtr<CapToken> const out_cap) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();
    auto const known_rights = std::to_underlying(rights_mask) & VALID_CAP_RIGHTS_MASK;

    if (handle == ours::Uandle::Invalid) {
        if (aux != HW_TOKEN_VIRTUAL && aux != EVENT_SOURCE_TIMER) {
            return Status::BadHandle;
        }
        auto const allowed =
            (aux == HW_TOKEN_VIRTUAL) ? HW_TOKEN_MAX_RIGHTS : ASYNC_TOKEN_MAX_RIGHTS;
        if ((known_rights & ~allowed) != 0u) {
            return Status::AccessDenied;
        }
        if (has_unknown_rights_bits(rights_mask) ||
            !user_copy::is_user_range(out_cap.address(), sizeof(CapToken))) {
            return Status::InvArgs;
        }
        CapToken minted = CapToken::Invalid;
        auto const st =
            aux == HW_TOKEN_VIRTUAL
                ? engine.create_virtual_hw_token(domain_koid, rights_mask, &minted, &cached_tok)
                : engine.create_timer_token(domain_koid, rights_mask, &minted, &cached_tok);
        if (st != Status::Ok) {
            return st;
        }
        sync_sandbox_token(*process, before_tok, cached_tok);
        if (auto const copy_st = out_cap.copy_to_user(minted); copy_st != Status::Ok) {
            auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
            return copy_st;
        }
        return Status::Ok;
    }

    ustl::Arc<Dispatcher> untyped;
    Rights handle_rights = Rights::None;
    if (auto const st = process->handle_table().get_untyped(handle, &untyped, &handle_rights);
        st != Status::Ok) {
        return st;
    }

    if (auto const vmo_disp = untyped.downcast<VmoDispatcher>(); vmo_disp) {
        if (auto const st = engine.precheck_import_vmo(vmo_disp->vmo(), handle_rights, rights_mask);
            st != Status::Ok) {
            return st;
        }
        if (aux != 0u || has_unknown_rights_bits(rights_mask) ||
            !user_copy::is_user_range(out_cap.address(), sizeof(CapToken))) {
            return Status::InvArgs;
        }
        CapToken minted = CapToken::Invalid;
        if (auto const st = engine.import_vmo(domain_koid, vmo_disp->vmo(), handle_rights,
                                              rights_mask, &minted, &cached_tok);
            st != Status::Ok) {
            return st;
        }
        sync_sandbox_token(*process, before_tok, cached_tok);
        if (auto const st = out_cap.copy_to_user(minted); st != Status::Ok) {
            auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
            return st;
        }
        return Status::Ok;
    }

    if (auto const rsrc_disp = untyped.downcast<ResourceDispatcher>(); rsrc_disp) {
        if (rsrc_disp->kind() != RsrcKind::Irq) {
            return Status::BadType;
        }
        auto const virq_raw = static_cast<u32>(aux & 0xFFFF'FFFFull);
        auto const mode_raw = static_cast<u32>(aux >> 32u);
        auto const mode_opts = static_cast<InterruptOptions>(mode_raw);
        if (!!(mode_opts & ~InterruptOptions::ModeMask) ||
            virq_raw >= static_cast<u32>(VIrqNum::Invalid)) {
            return Status::InvArgs;
        }
        if (auto const st =
                object::validate_ranged_resource(*rsrc_disp, RsrcKind::Irq, virq_raw, 1);
            st != Status::Ok) {
            return st;
        }
        auto const virq = static_cast<VIrqNum>(virq_raw);
        if (irq::is_kernel_owned(virq) || (known_rights & ~ASYNC_TOKEN_MAX_RIGHTS) != 0u) {
            return Status::AccessDenied;
        }
        if (irq::source_for_irq(virq) == HIrqNum::Invalid) {
            return Status::NoResource;
        }
        if (has_unknown_rights_bits(rights_mask) ||
            !user_copy::is_user_range(out_cap.address(), sizeof(CapToken))) {
            return Status::InvArgs;
        }
        CapToken minted = CapToken::Invalid;
        if (auto const st = engine.create_physical_hw_token(domain_koid, virq, rights_mask, &minted,
                                                            &cached_tok, mode_raw);
            st != Status::Ok) {
            return st;
        }
        sync_sandbox_token(*process, before_tok, cached_tok);
        if (auto const st = out_cap.copy_to_user(minted); st != Status::Ok) {
            auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
            return st;
        }
        return Status::Ok;
    }

    // Task lifecycle observation (`Process`, `Thread`, `Job`) imported as a oneshot SignalToken.
    if (!is_signal_importable_type(untyped->type())) {
        return Status::BadType;
    }
    if (!(handle_rights & Rights::Wait) || (known_rights & ~ASYNC_TOKEN_MAX_RIGHTS) != 0u) {
        return Status::AccessDenied;
    }
    if ((aux >> 32u) != 0u || has_unknown_rights_bits(rights_mask) ||
        !user_copy::is_user_range(out_cap.address(), sizeof(CapToken))) {
        return Status::InvArgs;
    }
    CapToken minted = CapToken::Invalid;
    if (auto const st = engine.create_signal_token(domain_koid, ustl::move(untyped),
                                                   static_cast<Signals>(static_cast<u32>(aux)),
                                                   rights_mask, &minted, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);
    if (auto const st = out_cap.copy_to_user(minted); st != Status::Ok) {
        auto _ = engine.revoke_cap(domain_koid, minted, CapToken::Invalid, &cached_tok);
        return st;
    }
    return Status::Ok;
}
} // namespace ours::syscall
