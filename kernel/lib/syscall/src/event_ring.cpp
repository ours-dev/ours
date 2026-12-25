/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <syscall/handlers.hpp>

#include <event_ring_k/event_broker.hpp>
#include <ours/event_ring.hpp>
#include <ours/object/endpoint_dispatcher.hpp>
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/timer_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

namespace ours::syscall {
using event_ring_k::EventBroker;
using object::KernelHandle;
using object::ProcessDispatcher;
using object::TimerDispatcher;
using object::VmoDispatcher;

namespace {
    constexpr u32 VALID_RING_ENTER_OPTIONS = std::to_underlying(EventRingEnterOptions::Wait) |
                                             std::to_underlying(EventRingEnterOptions::WaitSend);

    [[nodiscard]]
    constexpr auto has_unknown_enter_options(EventRingEnterOptions const options) noexcept -> bool {
        return (std::to_underlying(options) & ~VALID_RING_ENTER_OPTIONS) != 0u;
    }
} // namespace

/// Makes an endpoint object, and a handle to it, decoupling badged client routing identity from
/// attached physical SPSC worker EventRings.
auto endpoint_create(EndpointCreateOptions const options,
                     user_copy::UserOutPtr<ours::Uandle> const out) -> Status {
    if (options != EndpointCreateOptions::None ||
        !user_copy::is_user_range(out.address(), sizeof(ours::Uandle))) {
        return Status::InvArgs;
    }
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    KernelHandle<object::EndpointDispatcher> endpoint;
    Rights rights = Rights::None;
    if (auto const status = object::EndpointDispatcher::create(&endpoint, &rights);
        status != Status::Ok) {
        return status;
    }
    auto handle =
        object::Handle::make(KernelHandle<object::Dispatcher>(ustl::move(endpoint)), rights);
    if (!handle) {
        return Status::NoResource;
    }
    auto &table = process->handle_table();
    if (auto const status = out.copy_to_user(table.value_of(*handle)); status != Status::Ok) {
        return status;
    }
    auto _ = table.add(ustl::move(handle));
    return Status::Ok;
}

/// Allocates a disarmed monotonic `TimerDispatcher` and writes its `Uandle` into |out|.
auto timer_create(TimerCreateOptions const options, user_copy::UserOutPtr<ours::Uandle> const out)
    -> Status {
    if (options != TimerCreateOptions::None ||
        !user_copy::is_user_range(out.address(), sizeof(ours::Uandle))) {
        return Status::InvArgs;
    }
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    KernelHandle<TimerDispatcher> timer;
    Rights rights = Rights::None;
    if (auto const status = TimerDispatcher::create(&timer, &rights); status != Status::Ok) {
        return status;
    }
    auto handle = object::Handle::make(KernelHandle<object::Dispatcher>(ustl::move(timer)), rights);
    if (!handle) {
        return Status::NoResource;
    }
    auto &table = process->handle_table();
    if (auto const status = out.copy_to_user(table.value_of(*handle)); status != Status::Ok) {
        return status;
    }
    auto _ = table.add(ustl::move(handle));
    return Status::Ok;
}

/// Allocates a pinned physically contiguous shared-memory EventRing (`16..256` entries) and
/// publishes both its ring `Uandle` and its mappable VMO `Uandle` in rollback-safe order.
auto event_ring_create(EventRingCreateOptions const options,
                       user_copy::UserOutPtr<ours::Uandle> const ring_out,
                       user_copy::UserOutPtr<ours::Uandle> const vmo_out) -> Status {
    if (event_ring_capacity_from_options(options) == 0u ||
        !user_copy::is_user_range(ring_out.address(), sizeof(ours::Uandle)) ||
        !user_copy::is_user_range(vmo_out.address(), sizeof(ours::Uandle))) {
        return Status::InvArgs;
    }

    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto &broker = EventBroker::global();

    KernelHandle<object::EventRingDispatcher> ring;
    Rights ring_rights = Rights::None;
    KernelHandle<VmoDispatcher> vmo;
    Rights vmo_rights = Rights::None;
    if (auto const st = broker.create_ring(process->handle_table_arc(), options, &ring,
                                           &ring_rights, &vmo, &vmo_rights);
        st != Status::Ok) {
        return st;
    }

    auto ring_handle =
        object::Handle::make(KernelHandle<object::Dispatcher>(ustl::move(ring)), ring_rights);
    if (!ring_handle) {
        return Status::NoResource;
    }
    auto vmo_handle =
        object::Handle::make(KernelHandle<object::Dispatcher>(ustl::move(vmo)), vmo_rights);
    if (!vmo_handle) {
        return Status::NoResource;
    }

    auto &table = process->handle_table();
    if (auto const st = ring_out.copy_to_user(table.value_of(*ring_handle)); st != Status::Ok) {
        return st;
    }
    if (auto const st = vmo_out.copy_to_user(table.value_of(*vmo_handle)); st != Status::Ok) {
        return st;
    }

    auto _ = table.add(ustl::move(ring_handle));
    auto _ = table.add(ustl::move(vmo_handle));
    return Status::Ok;
}

/// Derives a narrower or one-way badged `Uandle` from |src_handle| (`BadHandle > AccessDenied >
/// InvArgs`), installing it only after copying its value to |out_handle| succeeds.
auto uandle_mint(ours::Uandle const src_handle, Rights const rights_mask, u64 const badge,
                 user_copy::UserOutPtr<ours::Uandle> const out_handle) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    auto &table = process->handle_table();
    ustl::Box<object::Handle> minted;
    if (auto const status = table.mint(src_handle, rights_mask, badge, &minted);
        status != Status::Ok) {
        return status;
    }
    if (auto const status = out_handle.copy_to_user(table.value_of(*minted));
        status != Status::Ok) {
        return status;
    }
    auto _ = table.add(ustl::move(minted));
    return Status::Ok;
}

/// Revokes the badge on |target_handle| and optionally posts a `BadgeRevoked` completion onto
/// |notify_ring|.
auto uandle_revoke(ours::Uandle const target_handle, ours::Uandle const notify_ring) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }
    object::RevocationTarget target;
    if (auto const status = process->handle_table().get_revocable(target_handle, &target);
        status != Status::Ok) {
        return status;
    }

    ustl::Arc<object::EventRingDispatcher> notify_disp;
    if (notify_ring != ours::Uandle::Invalid) {
        if (auto const status =
                process->handle_table().get_dispatcher(notify_ring, Rights::Read, &notify_disp);
            status != Status::Ok) {
            return status;
        }
    }

    auto &broker = EventBroker::global();
    auto const badge = target.badge->value();
    auto status = broker.revoke_badge(target);
    if (status == Status::Ok && notify_disp) {
        status = broker.post_badge_revoked(*notify_disp, badge);
    }
    return status;
}

/// Enters |ring| to flush up to |max_submit| SQ descriptors and optionally block for send credits
/// (`EventRingEnterOptions::WaitSend`) or ready CQ completions (`EventRingEnterOptions::Wait`) up
/// to |deadline|.
auto event_ring_enter(ours::Uandle const ring, u32 const max_submit,
                      EventRingEnterOptions const options, Instant const deadline,
                      user_copy::UserOutPtr<u32> const submitted_out,
                      user_copy::UserOutPtr<u32> const cq_ready_out) -> Status {
    auto *const process = ProcessDispatcher::current();
    if (process == nullptr) {
        return Status::BadState;
    }

    ustl::Arc<object::EventRingDispatcher> ring_disp;
    if (auto const st = process->handle_table().get_dispatcher(ring, Rights::Read, &ring_disp);
        st != Status::Ok) {
        return st;
    }

    if (has_unknown_enter_options(options)) {
        return Status::InvArgs;
    }
    if (!submitted_out.is_null() &&
        !user_copy::is_user_range(submitted_out.address(), sizeof(u32))) {
        return Status::InvArgs;
    }
    if (!cq_ready_out.is_null() && !user_copy::is_user_range(cq_ready_out.address(), sizeof(u32))) {
        return Status::InvArgs;
    }

    u32 submitted = 0;
    u32 cq_ready = 0;
    auto const st =
        EventBroker::global().enter_ring(process->handle_table_arc(), *ring_disp, ring, max_submit,
                                         options, deadline, &submitted, &cq_ready);
    if (st != Status::Ok && st != Status::TimeOut && st != Status::ShouldWait) {
        return st;
    }

    if (!submitted_out.is_null()) {
        if (auto const copy_st = submitted_out.copy_to_user(submitted); copy_st != Status::Ok) {
            return copy_st;
        }
    }
    if (!cq_ready_out.is_null()) {
        if (auto const copy_st = cq_ready_out.copy_to_user(cq_ready); copy_st != Status::Ok) {
            return copy_st;
        }
    }
    return st;
}
} // namespace ours::syscall
