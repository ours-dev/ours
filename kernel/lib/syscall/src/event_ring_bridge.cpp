/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include <event_ring_k/cap_uandle.hpp>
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

    constexpr Rights VIRTUAL_IRQ_MAX_RIGHTS = EVENT_SOURCE_DEFAULT_RIGHTS | Rights::Write;
    constexpr Rights ASYNC_SOURCE_MAX_RIGHTS = EVENT_SOURCE_DEFAULT_RIGHTS;

    [[nodiscard]]
    constexpr auto is_signal_importable_type(ObjectType const type) noexcept -> bool {
        return type == ObjectType::Process || type == ObjectType::Thread || type == ObjectType::Job;
    }

    [[nodiscard]]
    constexpr auto check_source_rights(Rights const requested, Rights const max_allowed,
                                       Rights *const effective_out) noexcept -> Status {
        if (requested == Rights::SameRights) {
            *effective_out = max_allowed;
            return Status::Ok;
        }
        auto const known = requested & event_ring_k::VALID_CAP_USER_RIGHTS;
        if ((std::to_underlying(known) & ~std::to_underlying(max_allowed)) != 0u) {
            return Status::AccessDenied;
        }
        if (event_ring_k::has_unknown_cap_user_rights(requested)) {
            return Status::InvArgs;
        }
        *effective_out = requested;
        return Status::Ok;
    }

    FORCE_INLINE
    auto sync_sandbox_token(ProcessDispatcher &process, u64 const before, u64 const after) noexcept
        -> void {
        if (after != 0 && after != before) {
            process.set_sandbox_token(after);
        }
    }
} // namespace

/// Mints an EventRing-bindable `ours::Uandle` from an IRQ resource (`pack_irq_source_aux`), a
/// synthetic interrupt or monotonic timer selector (`EVENT_SOURCE_VIRTUAL_IRQ`,
/// `EVENT_SOURCE_TIMER`), a bootstrap VMO, or a task handle (`Process`, `Thread`, `Job`).
auto event_source_create(ours::Uandle const source, u64 const aux, Rights const rights_mask,
                         user_copy::UserOutPtr<ours::Uandle> const out) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &engine = KernelRingEngine::global();

    if (source == ours::Uandle::Invalid) {
        if (aux != EVENT_SOURCE_VIRTUAL_IRQ && aux != EVENT_SOURCE_TIMER) {
            return Status::BadHandle;
        }
        auto const max_allowed =
            (aux == EVENT_SOURCE_VIRTUAL_IRQ) ? VIRTUAL_IRQ_MAX_RIGHTS : ASYNC_SOURCE_MAX_RIGHTS;
        Rights effective = Rights::None;
        if (auto const st = check_source_rights(rights_mask, max_allowed, &effective);
            st != Status::Ok) {
            return st;
        }
        if (!user_copy::is_user_range(out.address(), sizeof(ours::Uandle))) {
            return Status::InvArgs;
        }
        ours::Uandle minted = ours::Uandle::Invalid;
        auto const st =
            aux == EVENT_SOURCE_VIRTUAL_IRQ
                ? engine.create_virtual_hw_token(domain_koid, effective, &minted, &cached_tok)
                : engine.create_timer_token(domain_koid, effective, &minted, &cached_tok);
        if (st != Status::Ok) {
            return st;
        }
        sync_sandbox_token(*process, before_tok, cached_tok);
        if (auto const copy_st = out.copy_to_user(minted); copy_st != Status::Ok) {
            auto _ = engine.close_cap_handle(domain_koid, minted, &cached_tok);
            return copy_st;
        }
        return Status::Ok;
    }

    ustl::Arc<Dispatcher> untyped;
    Rights handle_rights = Rights::None;
    if (auto const st = process->handle_table().get_untyped(source, &untyped, &handle_rights);
        st != Status::Ok) {
        return st;
    }

    if (auto const vmo_disp = untyped.downcast<VmoDispatcher>(); vmo_disp) {
        if (auto const st = engine.precheck_import_vmo(vmo_disp->vmo(), handle_rights, rights_mask);
            st != Status::Ok) {
            return st;
        }
        if (aux != 0u || event_ring_k::has_unknown_cap_user_rights(rights_mask) ||
            !user_copy::is_user_range(out.address(), sizeof(ours::Uandle))) {
            return Status::InvArgs;
        }
        ours::Uandle minted = ours::Uandle::Invalid;
        if (auto const st = engine.import_vmo(domain_koid, vmo_disp->vmo(), handle_rights,
                                              rights_mask, &minted, &cached_tok);
            st != Status::Ok) {
            return st;
        }
        sync_sandbox_token(*process, before_tok, cached_tok);
        if (auto const st = out.copy_to_user(minted); st != Status::Ok) {
            auto _ = engine.close_cap_handle(domain_koid, minted, &cached_tok);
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
        if (irq::is_kernel_owned(virq)) {
            return Status::AccessDenied;
        }
        Rights effective = Rights::None;
        if (auto const st = check_source_rights(rights_mask, ASYNC_SOURCE_MAX_RIGHTS, &effective);
            st != Status::Ok) {
            if (st == Status::AccessDenied) {
                return st;
            }
            if (irq::source_for_irq(virq) == HIrqNum::Invalid) {
                return Status::NoResource;
            }
            return st;
        }
        if (irq::source_for_irq(virq) == HIrqNum::Invalid) {
            return Status::NoResource;
        }
        if (!user_copy::is_user_range(out.address(), sizeof(ours::Uandle))) {
            return Status::InvArgs;
        }
        ours::Uandle minted = ours::Uandle::Invalid;
        if (auto const st = engine.create_physical_hw_token(domain_koid, virq, effective, &minted,
                                                            &cached_tok, mode_raw);
            st != Status::Ok) {
            return st;
        }
        sync_sandbox_token(*process, before_tok, cached_tok);
        if (auto const st = out.copy_to_user(minted); st != Status::Ok) {
            auto _ = engine.close_cap_handle(domain_koid, minted, &cached_tok);
            return st;
        }
        return Status::Ok;
    }

    // Task lifecycle observation (`Process`, `Thread`, `Job`) imported as a oneshot signal source.
    if (!is_signal_importable_type(untyped->type())) {
        return Status::BadType;
    }
    if (!(handle_rights & Rights::Wait)) {
        return Status::AccessDenied;
    }
    Rights effective = Rights::None;
    if (auto const st = check_source_rights(rights_mask, ASYNC_SOURCE_MAX_RIGHTS, &effective);
        st != Status::Ok) {
        return st;
    }
    if ((aux >> 32u) != 0u || !user_copy::is_user_range(out.address(), sizeof(ours::Uandle))) {
        return Status::InvArgs;
    }
    ours::Uandle minted = ours::Uandle::Invalid;
    if (auto const st = engine.create_signal_token(domain_koid, ustl::move(untyped),
                                                   static_cast<Signals>(static_cast<u32>(aux)),
                                                   effective, &minted, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);
    if (auto const st = out.copy_to_user(minted); st != Status::Ok) {
        auto _ = engine.close_cap_handle(domain_koid, minted, &cached_tok);
        return st;
    }
    return Status::Ok;
}
} // namespace ours::syscall
