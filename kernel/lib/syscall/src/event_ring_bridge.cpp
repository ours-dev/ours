/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include <ours/event_ring.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/timer_dispatcher.hpp>
#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

namespace ours::syscall {
namespace {
    using object::Dispatcher;
    using object::KernelHandle;
    using object::ProcessDispatcher;
    using object::TimerDispatcher;

    [[nodiscard]]
    constexpr auto check_timer_rights(Rights const requested, Rights const max_allowed,
                                      Rights *const effective_out) noexcept -> Status {
        if (requested == Rights::SameRights) {
            *effective_out = max_allowed;
            return Status::Ok;
        }
        if ((std::to_underlying(requested) & ~std::to_underlying(max_allowed)) != 0u) {
            return Status::AccessDenied;
        }
        *effective_out = requested;
        return Status::Ok;
    }
} // namespace

/// Creates a monotonic `TimerDispatcher` handle when |source| is `Uandle::Invalid` and |aux| is
/// `EVENT_SOURCE_TIMER`.
auto event_source_create(ours::Uandle const source, u64 const aux, Rights const rights_mask,
                         user_copy::UserOutPtr<ours::Uandle> const out) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }

    if (source == ours::Uandle::Invalid) {
        if (aux != EVENT_SOURCE_TIMER) {
            return Status::BadHandle;
        }
        Rights effective = Rights::None;
        if (auto const st =
                check_timer_rights(rights_mask, object::RIGHTS_DEFAULT_TIMER, &effective);
            st != Status::Ok) {
            return st;
        }
        if (!user_copy::is_user_range(out.address(), sizeof(ours::Uandle))) {
            return Status::InvArgs;
        }
        KernelHandle<TimerDispatcher> timer;
        Rights default_rights = Rights::None;
        if (auto const st = TimerDispatcher::create(&timer, &default_rights); st != Status::Ok) {
            return st;
        }
        auto handle = object::Handle::make(KernelHandle<Dispatcher>(ustl::move(timer)), effective);
        if (!handle) {
            return Status::NoResource;
        }
        auto &table = process->handle_table();
        if (auto const copy_st = out.copy_to_user(table.value_of(*handle)); copy_st != Status::Ok) {
            return copy_st;
        }
        auto _ = table.add(ustl::move(handle));
        return Status::Ok;
    }

    ustl::Arc<Dispatcher> untyped;
    Rights handle_rights = Rights::None;
    if (auto const st = process->handle_table().get_untyped(source, &untyped, &handle_rights);
        st != Status::Ok) {
        return st;
    }
    return Status::BadType;
}
} // namespace ours::syscall
