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

    [[nodiscard]]
    constexpr auto has_unknown_rights_bits(CapRights const rights) noexcept -> bool {
        return (std::to_underlying(rights) & ~VALID_CAP_RIGHTS_MASK) != 0u;
    }

    FORCE_INLINE
    auto sync_sandbox_token(ProcessDispatcher &process, u64 const before, u64 const after) noexcept
        -> void {
        if (after != 0 && after != before) {
            process.set_sandbox_token(after);
        }
    }
} // namespace

/// Isolated coexistence bridge converting a bootstrap VMO or IRQ resource handle (or virtual
/// `HW_TOKEN_VIRTUAL`) into an ECS `CapToken` inside the caller's capability table.
///
/// Kept separate from `event_ring.cpp` so removing legacy bootstrap handle plumbing deletes this
/// single file without touching the core EventRing system calls.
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

    if (handle == ours::Uandle::Invalid) {
        if (aux != HW_TOKEN_VIRTUAL) {
            return Status::BadHandle;
        }
        if (has_unknown_rights_bits(rights_mask) ||
            !user_copy::is_user_range(out_cap.address(), sizeof(CapToken))) {
            return Status::InvArgs;
        }
        CapToken minted = CapToken::Invalid;
        if (auto const st =
                engine.create_virtual_hw_token(domain_koid, rights_mask, &minted, &cached_tok);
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
        if (aux >= static_cast<u64>(VIrqNum::Invalid)) {
            return Status::InvArgs;
        }
        if (auto const st = object::validate_ranged_resource(*rsrc_disp, RsrcKind::Irq, aux, 1);
            st != Status::Ok) {
            return st;
        }
        auto const virq = static_cast<VIrqNum>(aux);
        if (irq::is_kernel_owned(virq)) {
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
                                                            &cached_tok);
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

    return Status::BadType;
}
} // namespace ours::syscall
