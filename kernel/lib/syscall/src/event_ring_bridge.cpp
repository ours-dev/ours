/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include <event_ring_k/cap_uandle.hpp>
#include <event_ring_k/event_broker.hpp>
#include <ours/event_ring.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/rights.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

namespace ours::syscall {
namespace {
    using event_ring_k::EventBroker;
    using object::Dispatcher;
    using object::ProcessDispatcher;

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

/// Mints an EventRing-bindable `ours::Uandle` from a monotonic timer selector
/// (`EVENT_SOURCE_TIMER`) or a task handle (`Process`, `Thread`, `Job`).
auto event_source_create(ours::Uandle const source, u64 const aux, Rights const rights_mask,
                         user_copy::UserOutPtr<ours::Uandle> const out) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto const domain_koid = process->koid();
    auto const before_tok = process->sandbox_token();
    auto cached_tok = before_tok;
    auto &broker = EventBroker::global();

    if (source == ours::Uandle::Invalid) {
        if (aux != EVENT_SOURCE_TIMER) {
            return Status::BadHandle;
        }
        Rights effective = Rights::None;
        if (auto const st = check_source_rights(rights_mask, ASYNC_SOURCE_MAX_RIGHTS, &effective);
            st != Status::Ok) {
            return st;
        }
        if (!user_copy::is_user_range(out.address(), sizeof(ours::Uandle))) {
            return Status::InvArgs;
        }
        ours::Uandle minted = ours::Uandle::Invalid;
        auto const st = broker.create_timer_token(domain_koid, effective, &minted, &cached_tok);
        if (st != Status::Ok) {
            return st;
        }
        sync_sandbox_token(*process, before_tok, cached_tok);
        if (auto const copy_st = out.copy_to_user(minted); copy_st != Status::Ok) {
            auto _ = broker.close_cap_handle(domain_koid, minted, &cached_tok);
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
    if (auto const st = broker.create_signal_token(domain_koid, ustl::move(untyped),
                                                   static_cast<Signals>(static_cast<u32>(aux)),
                                                   effective, &minted, &cached_tok);
        st != Status::Ok) {
        return st;
    }
    sync_sandbox_token(*process, before_tok, cached_tok);
    if (auto const st = out.copy_to_user(minted); st != Status::Ok) {
        auto _ = broker.close_cap_handle(domain_koid, minted, &cached_tok);
        return st;
    }
    return Status::Ok;
}
} // namespace ours::syscall
