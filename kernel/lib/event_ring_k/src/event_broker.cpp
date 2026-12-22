/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/interrupt.hpp>
#include <ours/irq/mod.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/syscall.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/types.hpp>

#include <bit>
#include <utility>

#include <cstring>

#include <event_ring_k/event_broker.hpp>
#include <gktl/init_hook.hpp>
#include <heap/new.hpp>
#include <ustl/lazy_init.hpp>

namespace ours::event_ring_k {
namespace {
    constexpr Rights IMPORTED_RING_MAX_RIGHTS =
        Rights::Read | Rights::Write | Rights::Transfer | Rights::Duplicate | Rights::Mint;

    constexpr Rights VIRTUAL_HW_MAX_RIGHTS = EVENT_SOURCE_DEFAULT_RIGHTS | Rights::Write;

    constexpr Rights ASYNC_SOURCE_MAX_RIGHTS = EVENT_SOURCE_DEFAULT_RIGHTS;

    constexpr ecs_cap::Rights ROOT_RING_ECS_RIGHTS =
        ecs_cap::Rights::Receive | ecs_cap::Rights::Send | ecs_cap::Rights::Mint |
        ecs_cap::Rights::Grant | ecs_cap::Rights::Duplicate | ecs_cap::Rights::Manage;

    constexpr u32 VALID_RING_ENTER_OPTIONS =
        std::to_underlying(RingEnterOptions::Wait) | std::to_underlying(RingEnterOptions::WaitSend);

    [[nodiscard]]
    constexpr auto has_unknown_enter_options(RingEnterOptions const options) noexcept -> bool {
        return (std::to_underlying(options) & ~VALID_RING_ENTER_OPTIONS) != 0u;
    }

    [[nodiscard]]
    constexpr auto to_kernel_deadline(Instant const deadline) noexcept -> time::Deadline {
        if (deadline == INSTANT_INFINITE) {
            return time::Deadline::infinite();
        }
        return time::Deadline::at(TimePoint<>(Nanoseconds(deadline)));
    }

    [[nodiscard]]
    constexpr auto max_frame_rights_for_handle(Rights const handle_rights) noexcept -> Rights {
        Rights mask = Rights::Transfer | Rights::Duplicate | Rights::Destroy;
        if (!!(handle_rights & Rights::Read)) {
            mask |= Rights::Read;
        }
        if (!!(handle_rights & Rights::Write)) {
            mask |= Rights::Write;
        }
        if (!!(handle_rights & Rights::Execute)) {
            mask |= Rights::Execute;
        }
        return mask;
    }

    [[nodiscard]]
    constexpr auto check_requested_source_rights(Rights const requested, Rights const max_allowed,
                                                 Rights *const effective_out) noexcept -> Status {
        if (requested == Rights::SameRights) {
            *effective_out = max_allowed;
            return Status::Ok;
        }
        auto const known = requested & VALID_CAP_USER_RIGHTS;
        if ((std::to_underlying(known) & ~std::to_underlying(max_allowed)) != 0u) {
            return Status::AccessDenied;
        }
        if (has_unknown_cap_user_rights(requested)) {
            return Status::InvArgs;
        }
        *effective_out = requested;
        return Status::Ok;
    }

    [[nodiscard]]
    constexpr auto decode_line_mode(u32 const raw_options,
                                    ustl::Option<irq::LineMode> *const mode_out) noexcept -> bool {
        auto const opts = static_cast<InterruptOptions>(raw_options);
        if (!!(opts & ~InterruptOptions::ModeMask)) {
            return false;
        }
        switch (opts & InterruptOptions::ModeMask) {
            case InterruptOptions::ModeDefault:
                *mode_out = ustl::NONE;
                return true;
            case InterruptOptions::ModeEdgeLow:
                *mode_out = irq::LineMode{.trigger = irq::TriggerMode::Edge,
                                          .polarity = irq::Polarity::ActiveLow};
                return true;
            case InterruptOptions::ModeEdgeHigh:
                *mode_out = irq::LineMode{.trigger = irq::TriggerMode::Edge,
                                          .polarity = irq::Polarity::ActiveHigh};
                return true;
            case InterruptOptions::ModeLevelLow:
                *mode_out = irq::LineMode{.trigger = irq::TriggerMode::Level,
                                          .polarity = irq::Polarity::ActiveLow};
                return true;
            case InterruptOptions::ModeLevelHigh:
                *mode_out = irq::LineMode{.trigger = irq::TriggerMode::Level,
                                          .polarity = irq::Polarity::ActiveHigh};
                return true;
            default:
                return false;
        }
    }

    [[nodiscard]]
    constexpr auto to_status(ecs_cap::Err const err) noexcept -> Status {
        switch (err) {
            case ecs_cap::Err::InvalidId:
            case ecs_cap::Err::InvalidCap:
            case ecs_cap::Err::Revoked:
                return Status::BadHandle;
            case ecs_cap::Err::AccessDenied:
                return Status::AccessDenied;
            case ecs_cap::Err::QuotaExhausted:
            case ecs_cap::Err::PoolFull:
                return Status::NoResource;
        }
        return Status::InternalError;
    }

    [[nodiscard]]
    auto make_irq_cqe(u64 const vector_badge, u64 const timestamp) noexcept
        -> ::event_ring::CompletionEntry {
        ::event_ring::CompletionEntry cqe{
            .kind = ::event_ring::CompletionKind::IrqFired,
            .mode = ::event_ring::PayloadMode::Inline,
            .inline_size = sizeof(u64),
            .status = 0,
            .correlation_id = 0,
            .sender_badge = vector_badge,
            .reply = ours::Uandle::Invalid,
            .ordinal = 0,
        };
        std::memcpy(cqe.payload.data(), &timestamp, sizeof(timestamp));
        return cqe;
    }

    [[nodiscard]]
    auto make_timer_cqe(u64 const timer_badge, u64 const timestamp) noexcept
        -> ::event_ring::CompletionEntry {
        ::event_ring::CompletionEntry cqe{
            .kind = ::event_ring::CompletionKind::TimerExpired,
            .mode = ::event_ring::PayloadMode::Inline,
            .inline_size = sizeof(u64),
            .status = 0,
            .correlation_id = 0,
            .sender_badge = timer_badge,
            .reply = ours::Uandle::Invalid,
            .ordinal = 0,
        };
        std::memcpy(cqe.payload.data(), &timestamp, sizeof(timestamp));
        return cqe;
    }

    [[nodiscard]]
    auto make_signal_cqe(u64 const signal_badge, Signals const signals, bool const canceled,
                         KoId const koid) noexcept -> ::event_ring::CompletionEntry {
        ::event_ring::SignalObservedPayload const payload{
            .asserted_signals = std::to_underlying(signals),
            .canceled = canceled ? 1u : 0u,
            .aux_code = static_cast<i64>(koid),
        };
        ::event_ring::CompletionEntry cqe{
            .kind = ::event_ring::CompletionKind::SignalObserved,
            .mode = ::event_ring::PayloadMode::Inline,
            .inline_size = sizeof(payload),
            .status = 0,
            .correlation_id = 0,
            .sender_badge = signal_badge,
            .reply = ours::Uandle::Invalid,
            .ordinal = 0,
        };
        std::memcpy(cqe.payload.data(), &payload, sizeof(payload));
        return cqe;
    }

    ustl::LazyInit<EventBroker> GLOBAL_BROKER;

    auto on_process_dead_teardown(KoId const process_koid, u64 const sandbox_token) noexcept
        -> void {
        GLOBAL_BROKER->reclaim_domain(process_koid, sandbox_token);
    }

    auto init_event_broker() -> void {
        GLOBAL_BROKER.init();
        object::ProcessDispatcher::set_sandbox_teardown_hook(&on_process_dead_teardown);
    }
} // namespace

GKTL_INIT_HOOK(EVENT_BROKER, init_event_broker, gktl::InitLevel::Threading);

auto EventBroker::global() noexcept -> EventBroker & {
    return *GLOBAL_BROKER;
}

// =============================================================================
// Lock-Free Domain Lookup & Async Credit Conservation
// =============================================================================

auto EventBroker::resolve_domain_fast(KoId const domain_koid, u64 *const token_io,
                                      DomainId *const id_out) const noexcept -> DomainCapSpace * {
    if (domain_koid == 0) {
        return nullptr;
    }
    if (token_io != nullptr && *token_io != 0u) {
        auto const id = unpack_domain_token(*token_io);
        if (id.alive() && id.index < MAX_DOMAINS) {
            auto *const space = m_domain_spaces[id.index].load(std::memory_order_acquire);
            if (space != nullptr &&
                space->live_generation.load(std::memory_order_acquire) == id.generation &&
                space->koid.load(std::memory_order_relaxed) == domain_koid) {
                if (id_out != nullptr) {
                    *id_out = id;
                }
                return space;
            }
        }
    }

    if (m_live_domains.load(std::memory_order_acquire) == 0u) {
        return nullptr;
    }
    for (u32 i = 0; i < MAX_DOMAINS; ++i) {
        auto *const space = m_domain_spaces[i].load(std::memory_order_acquire);
        if (space == nullptr) {
            continue;
        }
        auto const gen = space->live_generation.load(std::memory_order_acquire);
        if ((gen & 1u) == 0u) {
            continue;
        }
        if (space->koid.load(std::memory_order_relaxed) == domain_koid &&
            space->live_generation.load(std::memory_order_acquire) == gen) {
            DomainId const found{.index = i, .generation = gen};
            if (token_io != nullptr) {
                *token_io = pack_domain_token(found);
            }
            if (id_out != nullptr) {
                *id_out = found;
            }
            return space;
        }
    }
    return nullptr;
}

auto EventBroker::resolve_domain_by_id_fast(DomainId const id) const noexcept -> DomainCapSpace * {
    if (!id.alive() || id.index >= MAX_DOMAINS) {
        return nullptr;
    }
    auto *const space = m_domain_spaces[id.index].load(std::memory_order_acquire);
    if (space == nullptr ||
        space->live_generation.load(std::memory_order_acquire) != id.generation) {
        return nullptr;
    }
    return space;
}

auto EventBroker::reserve_async_slot(RingId const ring_id) noexcept -> bool {
    return reserve_async_slots(ring_id, 1u) == 1u;
}

auto EventBroker::reserve_async_slots(RingId const ring_id, u32 const want) noexcept -> u32 {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return 0u;
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
    if (rt.live_generation != ring_id.generation || !rt.view.valid()) {
        return 0u;
    }
    auto const cap = rt.view.capacity();
    auto const user_head = rt.view.cq_ctrl().head.load(std::memory_order_acquire);
    auto const used = rt.kernel_cq_tail - user_head;
    if (used > cap || rt.reserved_async_slots + 1u >= cap ||
        (cap - used) <= rt.reserved_async_slots) {
        return 0u;
    }
    u32 granted = want;
    if (auto const spare = cap - used - rt.reserved_async_slots; granted > spare) {
        granted = spare;
    }
    if (auto const below_limit = cap - 1u - rt.reserved_async_slots; granted > below_limit) {
        granted = below_limit;
    }
    rt.reserved_async_slots += granted;
    return granted;
}

auto EventBroker::release_async_slots(RingId const ring_id, u32 const count) noexcept -> void {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS || count == 0u) {
        return;
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    bool wake_senders = false;
    {
        Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
        if (rt.live_generation == ring_id.generation && rt.reserved_async_slots > 0u) {
            if (count < rt.reserved_async_slots) {
                rt.reserved_async_slots -= count;
            } else {
                rt.reserved_async_slots = 0u;
            }
            wake_senders = rt.space_waiters.load(std::memory_order_acquire) > 0u;
        }
    }
    if (wake_senders) {
        rt.space_wake_event.signal();
    }
}

auto EventBroker::fail_call(LocalReplyEntry const &call, Status const why) noexcept -> void {
    ::event_ring::CompletionEntry const failure{
        .kind = ::event_ring::CompletionKind::RpcResponse,
        .mode = ::event_ring::PayloadMode::Inline,
        .inline_size = 0,
        .status = static_cast<u8>(why),
        .correlation_id = call.correlation_id,
        .sender_badge = 0,
        .reply = ours::Uandle::Invalid,
        .ordinal = 0,
    };
    // Fails only when the caller's ring is gone or its queue words are corrupt; either way there
    // is nobody left to tell.
    if (push_cqe_to_ring(call.client_reply_ring, failure, /*use_reserved_async=*/true,
                         /*consume_reserved_async=*/true) != Status::Ok) {
        release_async_slots(call.client_reply_ring);
    }
}

auto EventBroker::claim_reply(RingId const server, u32 const slot, u32 const gen,
                              LocalReplyEntry *const call_out) noexcept -> bool {
    if (!server.alive() || server.index >= MAX_RINGS) {
        return false;
    }
    auto &rt = m_ring_runtimes[server.index];
    Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
    auto const bit = u64{1} << slot;
    if (rt.live_generation != server.generation || (rt.reply_used_mask & bit) == 0u ||
        rt.reply_gens[slot] != gen) {
        return false;
    }
    rt.reply_used_mask &= ~bit;
    rt.reply_gens[slot] = (gen + 1u) & CAP_GENERATION_MASK;
    if (call_out != nullptr) {
        *call_out = rt.reply_entries[slot];
    }
    return true;
}

auto EventBroker::fail_revoked_replies_locked() noexcept -> void {
    for (u32 r = 0; r < MAX_RINGS; ++r) {
        auto &rt = m_ring_runtimes[r];
        if (rt.fast_generation.load(std::memory_order_acquire) == 0u) {
            continue;
        }
        // One call at a time: its completion goes to another ring, so this lock is let go first.
        for (;;) {
            LocalReplyEntry call{};
            bool found = false;
            {
                Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
                for (u64 bits = rt.reply_used_mask; bits != 0u && !found; bits &= (bits - 1u)) {
                    auto const s = static_cast<u32>(std::countr_zero(bits));
                    if (!m_quotas.is_active(rt.reply_entries[s].quota)) {
                        call = rt.reply_entries[s];
                        rt.reply_used_mask &= ~(u64{1} << s);
                        rt.reply_gens[s] = (rt.reply_gens[s] + 1u) & CAP_GENERATION_MASK;
                        found = true;
                    }
                }
            }
            if (!found) {
                break;
            }
            fail_call(call, Status::Cancelled);
        }
    }
}

auto EventBroker::refusal_of(DomainCapSpace &sender_space, ::event_ring::SubmissionEntry const &sqe,
                             bool const chained) noexcept -> Status {
    auto const target =
        sender_space.caps.resolve(cap_uandle_to_slot(sqe.target), ecs_cap::Rights::None);
    if (!target.has_value()) {
        return to_status(target.error());
    }
    if (!m_quotas.is_active(target->quota)) {
        return Status::Cancelled;
    }
    if (!ecs_cap::has_all(target->rights, ecs_cap::Rights::Send)) {
        return Status::AccessDenied;
    }
    if (target->kind == ecs_cap::PrimitiveKind::EventRing) {
        if (target->entity_index >= MAX_RINGS ||
            m_ring_runtimes[target->entity_index].fast_generation.load(std::memory_order_acquire) !=
                target->entity_generation) {
            return Status::PeerClosed;
        }
    } else if (target->kind == ecs_cap::PrimitiveKind::Endpoint) {
        RingId wait_ring{};
        auto const chosen = select_endpoint_worker_fast(
            EndpointId{.index = target->entity_index, .generation = target->entity_generation},
            target->badge, &wait_ring);
        if (!chosen.has_value() && chosen.error() == RouteOutcome::Rejected) {
            return Status::PeerClosed;
        }
    } else {
        return Status::BadType;
    }
    auto const reply =
        sender_space.caps.resolve(cap_uandle_to_slot(sqe.aux), ecs_cap::Rights::Receive);
    if (!reply.has_value() || reply->kind != ecs_cap::PrimitiveKind::EventRing ||
        !m_quotas.is_active(reply->quota)) {
        return Status::BadHandle;
    }
    // Nothing wrong with this one: another entry of its chain refused it.
    if (chained) {
        return Status::Cancelled;
    }
    return Status::InvArgs;
}

auto EventBroker::fail_refused_sends(DomainCapSpace &sender_space, RingId const source_ring,
                                     std::span<::event_ring::SubmissionEntry const> const refused,
                                     u32 const answered, RingId *const blocked_ring_out) noexcept
    -> bool {
    std::array<LocalReplyEntry, ::event_ring::MAX_CHAIN_LENGTH> calls{};
    std::array<Status, ::event_ring::MAX_CHAIN_LENGTH> why{};
    usize count = 0;
    bool const chained = refused.size() > 1u;
    // A malformed chain can be longer than any chain; only as many calls as one may hold are
    // answered, so that the slots asked for always fit on a ring.
    for (usize i = 0; i < refused.size() && i < ::event_ring::MAX_CHAIN_LENGTH; ++i) {
        auto const &sqe = refused[i];
        if (sqe.op != ::event_ring::SubmissionOp::Send || (answered & (1u << i)) != 0u) {
            continue;
        }
        // The ring the call asked to be answered on, if its sender may name it; else the one it
        // was submitted on, so that the caller still learns.
        RingId reply_ring = source_ring;
        auto const reply =
            sender_space.caps.resolve(cap_uandle_to_slot(sqe.aux), ecs_cap::Rights::Receive);
        if (reply.has_value() && reply->kind == ecs_cap::PrimitiveKind::EventRing &&
            m_quotas.is_active(reply->quota) && reply->entity_index < MAX_RINGS &&
            m_ring_runtimes[reply->entity_index].fast_generation.load(std::memory_order_acquire) ==
                reply->entity_generation) {
            reply_ring =
                RingId{.index = reply->entity_index, .generation = reply->entity_generation};
        }
        if (!reserve_async_slot(reply_ring)) {
            for (usize r = 0; r < count; ++r) {
                release_async_slots(calls[r].client_reply_ring);
            }
            if (blocked_ring_out != nullptr) {
                *blocked_ring_out = reply_ring;
            }
            return false;
        }
        calls[count] = LocalReplyEntry{
            .client_reply_ring = reply_ring,
            .correlation_id = sqe.correlation_id,
        };
        why[count] = refusal_of(sender_space, sqe, chained);
        ++count;
    }
    for (usize i = 0; i < count; ++i) {
        fail_call(calls[i], why[i]);
    }
    return true;
}

auto EventBroker::ring_unreserved_free(RingId const ring_id) const noexcept -> u32 {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return 0u;
    }
    auto const &rt = m_ring_runtimes[ring_id.index];
    Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
    if (rt.live_generation != ring_id.generation || !rt.view.valid()) {
        return 0u;
    }
    auto const cap = rt.view.capacity();
    auto const user_head = rt.view.cq_ctrl().head.load(std::memory_order_acquire);
    auto const used = rt.kernel_cq_tail - user_head;
    if (used >= cap) {
        return 0u;
    }
    auto const total_free = cap - used;
    return total_free > rt.reserved_async_slots ? (total_free - rt.reserved_async_slots) : 0u;
}

auto EventBroker::push_cqe_to_ring(RingId const ring_id, ::event_ring::CompletionEntry const &cqe,
                                   bool const use_reserved_async,
                                   bool const consume_reserved_async) noexcept -> Status {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return Status::BadHandle;
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{rt.cq_lock};
    if (rt.live_generation != ring_id.generation || !rt.view.valid()) {
        return Status::BadHandle;
    }

    auto const cap = rt.view.capacity();
    auto &cq_ctrl = rt.view.cq_ctrl();
    if (cq_ctrl.capacity != cap) {
        return Status::BadState;
    }
    auto const user_head = cq_ctrl.head.load(std::memory_order_acquire);
    auto const tail = rt.kernel_cq_tail;
    auto const used = tail - user_head;
    if (cq_ctrl.tail.load(std::memory_order_relaxed) != tail || used > cap) {
        return Status::BadState;
    }
    auto const total_free = cap - used;
    if (use_reserved_async) {
        if (total_free == 0u) {
            return Status::ShouldWait;
        }
    } else if (total_free <= rt.reserved_async_slots) {
        return Status::ShouldWait;
    }

    rt.view.cq_entries()[tail & (cap - 1u)] = cqe;
    rt.kernel_cq_tail = tail + 1u;
    cq_ctrl.tail.store(tail + 1u, std::memory_order_release);
    if (consume_reserved_async && rt.reserved_async_slots > 0u) {
        --rt.reserved_async_slots;
    }
    if (rt.cq_waiters > 0u) {
        rt.wake_event.signal();
    }
    return Status::Ok;
}

// =============================================================================
// Asynchronous Actor Callbacks (HwToken, TimerToken, SignalToken)
// =============================================================================

auto EventBroker::deliver_hw_irq_locked(HwTokenRuntime &hw, u64 const timestamp) noexcept -> void {
    if (!hw.bound_ring.alive() || hw.in_flight) {
        if (!hw.pending_coalesced) {
            hw.pending_coalesced = true;
            hw.pending_timestamp = timestamp;
        }
        return;
    }

    auto const cqe = make_irq_cqe(hw.vector_badge, timestamp);
    if (hw.broker != nullptr &&
        hw.broker->push_cqe_to_ring(hw.bound_ring, cqe, /*use_reserved_async=*/true,
                                    /*consume_reserved_async=*/false) == Status::Ok) {
        hw.in_flight = true;
    } else {
        hw.in_flight = true;
        if (!hw.pending_coalesced) {
            hw.pending_coalesced = true;
            hw.pending_timestamp = timestamp;
        }
    }
}

auto EventBroker::on_hw_interrupt(VIrqNum const /*id*/, void *const context) -> irq::IrqReturn {
    auto &hw = *static_cast<HwTokenRuntime *>(context);
    Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{hw.lock};
    if (hw.live_generation == 0 || hw.line_revoked || !hw.bound_ring.alive()) {
        return irq::IrqReturn::WakeThread;
    }
    auto const now = static_cast<u64>(time::SteadyClock::now().time_since_epoch().count());
    deliver_hw_irq_locked(hw, now);
    return irq::IrqReturn::WakeThread;
}

auto EventBroker::on_hw_line_revoked(VIrqNum const /*id*/, void *const context) -> void {
    auto &hw = *static_cast<HwTokenRuntime *>(context);
    RingId old_ring{};
    bool had_credit = false;
    EventBroker *broker = nullptr;
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{hw.lock};
        old_ring = hw.bound_ring;
        had_credit = hw.credit_reserved;
        broker = hw.broker;
        hw.line_revoked = true;
        hw.bound_ring = {};
        hw.credit_reserved = false;
        hw.in_flight = false;
        hw.pending_coalesced = false;
    }
    if (had_credit && broker != nullptr && old_ring.alive()) {
        broker->release_async_slots(old_ring);
    }
}

auto EventBroker::is_hw_oneshot_ready(void *const context) -> bool {
    auto &hw = *static_cast<HwTokenRuntime *>(context);
    Guard<sync::SpinLock, IrqSave> const guard{hw.lock};
    return hw.live_generation != 0 && !hw.line_revoked && hw.bound_ring.alive() && !hw.in_flight &&
           !hw.pending_coalesced;
}

auto EventBroker::on_timer_expired(TimerRuntime *const rt, time::Timer *const /*timer*/)
    -> time::Timer::HandlerResult {
    if (rt == nullptr || rt->broker == nullptr) {
        return time::Timer::HandlerResult::Handled;
    }
    RingId target_ring{};
    u64 badge = 0;
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{rt->state_lock};
        if (rt->live_generation == 0 || !rt->credit_reserved || !rt->bound_ring.alive()) {
            return time::Timer::HandlerResult::Handled;
        }
        target_ring = rt->bound_ring;
        badge = rt->timer_badge;
        rt->credit_reserved = false;
        rt->bound_ring = {};
    }
    auto const now = static_cast<u64>(time::SteadyClock::now().time_since_epoch().count());
    auto const st =
        rt->broker->push_cqe_to_ring(target_ring, make_timer_cqe(badge, now),
                                     /*use_reserved_async=*/true, /*consume_reserved_async=*/true);
    if (st != Status::Ok) {
        rt->broker->release_async_slots(target_ring);
    }
    return time::Timer::HandlerResult::Handled;
}

auto EventBroker::SignalRuntime::on_match(Signals const signals) -> void {
    if (broker != nullptr) {
        broker->deliver_signal_event(*this, signals, /*canceled=*/false);
    }
}

auto EventBroker::SignalRuntime::on_cancel(Signals const signals) -> void {
    if (broker != nullptr) {
        broker->deliver_signal_event(*this, signals, /*canceled=*/true);
    }
}

auto EventBroker::deliver_signal_event(SignalRuntime &sig, Signals const signals,
                                       bool const canceled) noexcept -> void {
    RingId target_ring{};
    u64 badge = 0;
    KoId koid = sig.watched_koid;
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{sig.state_lock};
        if (sig.live_generation == 0 || !sig.credit_reserved || !sig.bound_ring.alive()) {
            return;
        }
        target_ring = sig.bound_ring;
        badge = sig.signal_badge;
        sig.credit_reserved = false;
        sig.bound_ring = {};
    }
    auto const cqe = make_signal_cqe(badge, signals, canceled, koid);
    auto const st = push_cqe_to_ring(target_ring, cqe, /*use_reserved_async=*/true,
                                     /*consume_reserved_async=*/true);
    if (st != Status::Ok) {
        release_async_slots(target_ring);
    }
}

// =============================================================================
// Runtime Lifecycle Activation & Teardown
// =============================================================================

auto EventBroker::activate_ring_runtime(RingId const ring_id, DomainId const owner,
                                        void *const base, u32 const capacity) noexcept -> void {
    auto &rt = m_ring_runtimes[ring_id.index];
    {
        Guard sq_guard{rt.sq_lock};
        rt.sq_base = base;
        rt.sq_capacity = capacity;
    }
    {
        Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
        rt.live_generation = ring_id.generation;
        rt.view = ::event_ring::DynamicRingView{base, capacity};
        rt.kernel_cq_tail = 0;
        rt.reserved_async_slots = 0;
        rt.cq_waiters = 0;
        rt.reply_used_mask = 0;
        for (auto &g: rt.reply_gens) {
            if ((g & 1u) != 0u) {
                g = (g + 1u) & CAP_GENERATION_MASK;
            }
        }
    }
    rt.packed_consumer_domain.store(pack_domain_token(owner), std::memory_order_release);
    rt.space_waiters.store(0u, std::memory_order_release);
    rt.wake_event.unsignal();
    rt.space_wake_event.unsignal();
    rt.fast_generation.store(ring_id.generation, std::memory_order_release);
}

auto EventBroker::teardown_ring_runtime(u32 const ring_index) noexcept -> void {
    if (ring_index >= MAX_RINGS) {
        return;
    }
    auto &rt = m_ring_runtimes[ring_index];
    rt.fast_generation.store(0u, std::memory_order_release);
    u64 orphaned = 0;
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{rt.cq_lock};
        rt.live_generation = 0;
        rt.view = ::event_ring::DynamicRingView{};
        rt.kernel_cq_tail = 0;
        rt.reserved_async_slots = 0;
        orphaned = rt.reply_used_mask;
        rt.reply_used_mask = 0;
        for (auto &g: rt.reply_gens) {
            if ((g & 1u) != 0u) {
                g = (g + 1u) & CAP_GENERATION_MASK;
            }
        }
        rt.wake_event.signal();
    }
    rt.space_wake_event.signal();

    // The calls this ring was still to answer. Nothing records a new one on a ring whose
    // live_generation is 0, and m_lock, held here, keeps the index from being activated again, so
    // each entry is as it was left.
    for (; orphaned != 0u; orphaned &= (orphaned - 1u)) {
        LocalReplyEntry call{};
        {
            Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
            call = rt.reply_entries[static_cast<u32>(std::countr_zero(orphaned))];
        }
        fail_call(call, Status::PeerClosed);
    }
}

auto EventBroker::teardown_endpoint_runtime(u32 const ep_index) noexcept -> void {
    if (ep_index >= MAX_ENDPOINTS) {
        return;
    }
    auto &ep = m_endpoint_runtimes[ep_index];
    ep.live_generation.store(0u, std::memory_order_release);
    ep.worker_count.store(0u, std::memory_order_release);
    for (auto &w: ep.packed_workers) {
        w.store(0u, std::memory_order_relaxed);
    }
}

auto EventBroker::teardown_hw_token_runtime(u32 const hw_index) noexcept -> void {
    if (hw_index >= MAX_HW_TOKENS) {
        return;
    }
    auto &hw = m_hw_runtimes[hw_index];
    bool detach_physical = false;
    RingId old_ring{};
    bool had_credit = false;
    {
        Guard<sync::SpinLock, IrqSave> const guard{hw.lock};
        detach_physical = !hw.is_virtual && hw.attached_physical;
        old_ring = hw.bound_ring;
        had_credit = hw.credit_reserved;
        hw.live_generation = 0;
        hw.attached_physical = false;
        hw.bound_ring = {};
        hw.vector_badge = 0;
        hw.credit_reserved = false;
        hw.in_flight = false;
        hw.pending_coalesced = false;
        hw.pending_timestamp = 0;
    }
    if (detach_physical) {
        auto _ = irq::detach(hw.registration);
    }
    if (had_credit && old_ring.alive()) {
        release_async_slots(old_ring);
    }
}

auto EventBroker::teardown_timer_runtime(u32 const timer_index) noexcept -> void {
    if (timer_index >= MAX_TIMERS) {
        return;
    }
    auto &tm = m_timer_runtimes[timer_index];
    tm.fast_generation.store(0u, std::memory_order_release);
    Guard op_guard{tm.op_lock};
    auto _ = tm.timer.cancel();
    RingId old_ring{};
    bool had_credit = false;
    {
        Guard<sync::SpinLock, IrqSave> const guard{tm.state_lock};
        old_ring = tm.bound_ring;
        had_credit = tm.credit_reserved;
        tm.live_generation = 0;
        tm.bound_ring = {};
        tm.timer_badge = 0;
        tm.credit_reserved = false;
    }
    if (had_credit && old_ring.alive()) {
        release_async_slots(old_ring);
    }
}

auto EventBroker::teardown_signal_runtime(u32 const signal_index, DoomedObjects &doomed) noexcept
    -> void {
    if (signal_index >= MAX_SIGNALS) {
        return;
    }
    auto &sig = m_signal_runtimes[signal_index];
    sig.fast_generation.store(0u, std::memory_order_release);
    Guard op_guard{sig.op_lock};
    if (sig.attached && sig.watched) {
        auto _ = sig.watched->detach_observer(&sig, nullptr);
        sig.attached = false;
    }
    RingId old_ring{};
    bool had_credit = false;
    {
        Guard<sync::SpinLock, IrqSave> const guard{sig.state_lock};
        old_ring = sig.bound_ring;
        had_credit = sig.credit_reserved;
        sig.live_generation = 0;
        sig.bound_ring = {};
        sig.signal_badge = 0;
        sig.credit_reserved = false;
    }
    if (had_credit && old_ring.alive()) {
        release_async_slots(old_ring);
    }
    if (sig.watched) {
        doomed.push_disp(ustl::move(sig.watched));
    }
}

// =============================================================================
// Primitive Creation & Coexistence Bridge Imports
// =============================================================================

auto EventBroker::create_endpoint(KoId const domain_koid, EndpointCreateOptions const options,
                                  ours::Uandle *const out, u64 *const token_io) -> Status {
    if (options != EndpointCreateOptions::None || domain_koid == 0 || out == nullptr) {
        return Status::InvArgs;
    }

    Guard guard{m_lock};
    auto const domain_id = ensure_domain_locked(domain_koid, token_io);
    if (!domain_id.has_value()) {
        return domain_id.error();
    }
    auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
    auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
    if (space == nullptr || !domain_meta.has_value()) {
        return Status::InternalError;
    }
    auto const quota = (*domain_meta)->root_quota;

    auto const ep_id =
        m_endpoints.allocate(m_quotas, quota, EndpointMeta{.owner = *domain_id, .manage_refs = 1});
    if (!ep_id.has_value()) {
        return to_status(ep_id.error());
    }
    auto &ep_rt = m_endpoint_runtimes[ep_id->index];
    ep_rt.worker_count.store(0u, std::memory_order_relaxed);
    ep_rt.rr_cursor.store(0u, std::memory_order_relaxed);
    for (auto &w: ep_rt.packed_workers) {
        w.store(0u, std::memory_order_relaxed);
    }
    ep_rt.live_generation.store(ep_id->generation, std::memory_order_release);

    auto const cap =
        ecs_cap::Capability::make(ecs_cap::PrimitiveKind::Endpoint, ROOT_RING_ECS_RIGHTS,
                                  ep_id->index, ep_id->generation, quota, /*badge=*/0);
    auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
    if (!slot.has_value()) {
        teardown_endpoint_runtime(ep_id->index);
        auto _ = m_endpoints.destroy(m_quotas, *ep_id);
        return to_status(slot.error());
    }
    *out = slot_to_cap_uandle(*slot);
    return Status::Ok;
}

auto EventBroker::create_ring(KoId const domain_koid, RingCreateOptions const options,
                              ours::Uandle *const out,
                              object::KernelHandle<object::VmoDispatcher> *const vmo_out,
                              Rights *const vmo_rights_out, SharedPage **const page_out,
                              u64 *const token_io) -> Status {
    auto const capacity = ring_capacity_from_options(options);
    if (capacity == 0u || domain_koid == 0 || out == nullptr || vmo_out == nullptr ||
        vmo_rights_out == nullptr) {
        return Status::InvArgs;
    }
    auto const vmo_bytes = ring_vmo_bytes_for_capacity(capacity);

    object::KernelHandle<object::VmoDispatcher> vmo_disp;
    Rights vmo_rights = Rights::None;
    auto const alloc_st = vmo_bytes == PAGE_SIZE
                              ? object::VmoDispatcher::create_paged(vmo_bytes, vmo_disp, vmo_rights)
                              : object::VmoDispatcher::create_contiguous(
                                    vmo_bytes, /*alignment_log2=*/0, vmo_disp, vmo_rights);
    if (alloc_st != Status::Ok) {
        return alloc_st;
    }

    PhysAddr phys{};
    auto backing_vmo = vmo_disp.dispatcher()->vmo();
    if (auto const st = backing_vmo->lookup_contiguous(0, vmo_bytes, &phys); st != Status::Ok) {
        return st;
    }
    if (!mm::PhysMap::is_valid_phys_addr(phys) ||
        !mm::PhysMap::is_valid_phys_addr(phys + (vmo_bytes - 1u))) {
        return Status::InternalError;
    }
    auto *const shared_base = mm::PhysMap::phys_to_virt<void>(phys);
    if (shared_base == nullptr) {
        return Status::InternalError;
    }
    ::event_ring::DynamicRingView{shared_base, static_cast<u32>(capacity)}.reset();

    ustl::Arc<mm::VmObject> doomed_vmo;
    {
        Guard guard{m_lock};
        auto const domain_id = ensure_domain_locked(domain_koid, token_io);
        if (!domain_id.has_value()) {
            return domain_id.error();
        }
        auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
        auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
        if (space == nullptr || !domain_meta.has_value()) {
            return Status::InternalError;
        }
        auto const quota = (*domain_meta)->root_quota;

        auto const ring_id = m_rings.allocate(m_quotas, quota,
                                              RingMeta{
                                                  .owner = *domain_id,
                                                  .base = shared_base,
                                                  .capacity = static_cast<u32>(capacity),
                                                  .manage_refs = 1,
                                              });
        if (!ring_id.has_value()) {
            return to_status(ring_id.error());
        }
        m_ring_vmos[ring_id->index] = backing_vmo;
        activate_ring_runtime(*ring_id, *domain_id, shared_base, static_cast<u32>(capacity));

        auto const cap =
            ecs_cap::Capability::make(ecs_cap::PrimitiveKind::EventRing, ROOT_RING_ECS_RIGHTS,
                                      ring_id->index, ring_id->generation, quota, /*badge=*/0);
        auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
        if (!slot.has_value()) {
            teardown_ring_runtime(ring_id->index);
            doomed_vmo = std::move(m_ring_vmos[ring_id->index]);
            auto _ = m_rings.destroy(m_quotas, *ring_id);
            return to_status(slot.error());
        }

        *out = slot_to_cap_uandle(*slot);
    }

    *vmo_out = ustl::move(vmo_disp);
    *vmo_rights_out = vmo_rights;
    if (page_out != nullptr) {
        *page_out = static_cast<SharedPage *>(shared_base);
    }
    return Status::Ok;
}

auto EventBroker::find_ring_by_vmo_locked(mm::VmObject const *const vmo) const noexcept
    -> ustl::Option<RingId> {
    if (vmo == nullptr) {
        return ustl::none();
    }
    std::array<RingId, MAX_RINGS> live{};
    usize live_count = 0;
    m_rings.for_each_live([&](RingId const id) { live[live_count++] = id; });
    for (usize i = 0; i < live_count; ++i) {
        auto const id = live[i];
        if (m_ring_vmos[id.index] && m_ring_vmos[id.index].as_ptr() == vmo) {
            return ustl::some(id);
        }
    }
    return ustl::none();
}

auto EventBroker::precheck_import_vmo(ustl::Arc<mm::VmObject> const &vmo,
                                      Rights const handle_rights, Rights const rights_mask)
    -> Status {
    if (!vmo) {
        return Status::BadHandle;
    }
    Guard guard{m_lock};
    if (find_ring_by_vmo_locked(vmo.as_ptr()).is_some()) {
        constexpr auto REQUIRED_RING_VMO_RIGHTS = Rights::Read | Rights::Write | Rights::Map;
        if ((handle_rights & REQUIRED_RING_VMO_RIGHTS) != REQUIRED_RING_VMO_RIGHTS) {
            return Status::AccessDenied;
        }
        if (rights_mask != Rights::SameRights) {
            auto const known = rights_mask & VALID_CAP_USER_RIGHTS;
            if ((std::to_underlying(known) & ~std::to_underlying(IMPORTED_RING_MAX_RIGHTS)) != 0u) {
                return Status::AccessDenied;
            }
        }
        return Status::Ok;
    }

    auto const allowed_frame = max_frame_rights_for_handle(handle_rights);
    if (!(handle_rights & Rights::Read)) {
        return Status::AccessDenied;
    }
    if (rights_mask != Rights::SameRights) {
        auto const known = rights_mask & VALID_CAP_USER_RIGHTS;
        if ((std::to_underlying(known) & ~std::to_underlying(allowed_frame)) != 0u) {
            return Status::AccessDenied;
        }
    }
    return Status::Ok;
}

auto EventBroker::import_vmo(KoId const domain_koid, ustl::Arc<mm::VmObject> vmo,
                             Rights const handle_rights, Rights const rights_mask,
                             ours::Uandle *const out, u64 *const token_io) -> Status {
    if (domain_koid == 0 || !vmo || has_unknown_cap_user_rights(rights_mask) || out == nullptr) {
        return Status::InvArgs;
    }

    ustl::Arc<mm::VmObject> doomed_vmo;
    {
        Guard guard{m_lock};
        if (auto const existing_ring = find_ring_by_vmo_locked(vmo.as_ptr());
            existing_ring.is_some()) {
            constexpr auto REQUIRED_RING_VMO_RIGHTS = Rights::Read | Rights::Write | Rights::Map;
            if ((handle_rights & REQUIRED_RING_VMO_RIGHTS) != REQUIRED_RING_VMO_RIGHTS) {
                return Status::AccessDenied;
            }
            Rights effective = IMPORTED_RING_MAX_RIGHTS;
            if (rights_mask != Rights::SameRights) {
                if ((std::to_underlying(rights_mask) &
                     ~std::to_underlying(IMPORTED_RING_MAX_RIGHTS)) != 0u) {
                    return Status::AccessDenied;
                }
                effective = rights_mask;
            }
            auto const domain_id = ensure_domain_locked(domain_koid, token_io);
            if (!domain_id.has_value()) {
                return domain_id.error();
            }
            auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
            auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
            if (space == nullptr || !domain_meta.has_value()) {
                return Status::InternalError;
            }
            auto const ecs_rights =
                user_rights_to_ecs_for_kind(ecs_cap::PrimitiveKind::EventRing, effective);
            auto const cap = ecs_cap::Capability::make(
                ecs_cap::PrimitiveKind::EventRing, ecs_rights, existing_ring->index,
                existing_ring->generation, (*domain_meta)->root_quota, /*badge=*/0);
            auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
            if (!slot.has_value()) {
                return to_status(slot.error());
            }
            if (ecs_cap::has_all(ecs_rights, ecs_cap::Rights::Receive)) {
                m_ring_runtimes[existing_ring->index].packed_consumer_domain.store(
                    pack_domain_token(*domain_id), std::memory_order_release);
            }
            *out = slot_to_cap_uandle(*slot);
            return Status::Ok;
        }

        auto const allowed_frame = max_frame_rights_for_handle(handle_rights);
        if (!(handle_rights & Rights::Read)) {
            return Status::AccessDenied;
        }
        Rights effective = allowed_frame;
        if (rights_mask != Rights::SameRights) {
            if ((std::to_underlying(rights_mask) & ~std::to_underlying(allowed_frame)) != 0u) {
                return Status::AccessDenied;
            }
            effective = rights_mask;
        }

        auto const domain_id = ensure_domain_locked(domain_koid, token_io);
        if (!domain_id.has_value()) {
            return domain_id.error();
        }
        auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
        auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
        if (space == nullptr || !domain_meta.has_value()) {
            return Status::InternalError;
        }
        auto const quota = (*domain_meta)->root_quota;
        auto const size_bytes = vmo->size();

        auto const frame_id = m_frames.allocate(
            m_quotas, quota,
            FrameMeta{.owner = *domain_id, .size_bytes = size_bytes, .manage_refs = 1});
        if (!frame_id.has_value()) {
            return to_status(frame_id.error());
        }
        m_frame_vmos[frame_id->index] = ustl::move(vmo);

        auto const ecs_rights =
            user_rights_to_ecs_for_kind(ecs_cap::PrimitiveKind::FrameObject, effective);
        auto const cap = ecs_cap::Capability::make(ecs_cap::PrimitiveKind::FrameObject, ecs_rights,
                                                   frame_id->index, frame_id->generation, quota, 0);
        auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
        if (!slot.has_value()) {
            doomed_vmo = std::move(m_frame_vmos[frame_id->index]);
            auto _ = m_frames.destroy(m_quotas, *frame_id);
            return to_status(slot.error());
        }
        *out = slot_to_cap_uandle(*slot);
    }
    return Status::Ok;
}

auto EventBroker::create_virtual_hw_token(KoId const domain_koid, Rights const rights,
                                          ours::Uandle *const out, u64 *const token_io) -> Status {
    return create_hw_token_impl(domain_koid, /*is_virtual=*/true, VIrqNum::Invalid, rights, out,
                                token_io, 0u);
}

auto EventBroker::create_physical_hw_token(KoId const domain_koid, VIrqNum const virq,
                                           Rights const rights, ours::Uandle *const out,
                                           u64 *const token_io, u32 const mode_options) -> Status {
    if (virq == VIrqNum::Invalid) {
        return Status::InvArgs;
    }
    ustl::Option<irq::LineMode> unused_mode{ustl::NONE};
    if (!decode_line_mode(mode_options, &unused_mode)) {
        return Status::InvArgs;
    }
    if (irq::is_kernel_owned(virq)) {
        return Status::AccessDenied;
    }
    if (irq::source_for_irq(virq) == HIrqNum::Invalid) {
        return Status::NoResource;
    }
    Rights effective = Rights::None;
    if (auto const st = check_requested_source_rights(rights, ASYNC_SOURCE_MAX_RIGHTS, &effective);
        st != Status::Ok) {
        return st;
    }
    return create_hw_token_impl(domain_koid, /*is_virtual=*/false, virq, effective, out, token_io,
                                mode_options);
}

auto EventBroker::create_hw_token_impl(KoId const domain_koid, bool const is_virtual,
                                       VIrqNum const virq, Rights const rights,
                                       ours::Uandle *const out, u64 *const token_io,
                                       u32 const mode_options) -> Status {
    if (domain_koid == 0 || out == nullptr) {
        return Status::InvArgs;
    }
    auto const max_allowed = is_virtual ? VIRTUAL_HW_MAX_RIGHTS : ASYNC_SOURCE_MAX_RIGHTS;
    Rights effective = Rights::None;
    if (auto const st = check_requested_source_rights(rights, max_allowed, &effective);
        st != Status::Ok) {
        return st;
    }
    ustl::Option<irq::LineMode> initial_mode{ustl::NONE};
    if (!decode_line_mode(mode_options, &initial_mode)) {
        return Status::InvArgs;
    }

    Guard guard{m_lock};
    auto const domain_id = ensure_domain_locked(domain_koid, token_io);
    if (!domain_id.has_value()) {
        return domain_id.error();
    }
    auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
    auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
    if (space == nullptr || !domain_meta.has_value()) {
        return Status::InternalError;
    }
    auto const quota = (*domain_meta)->root_quota;

    auto const hw_id =
        m_hw_tokens.allocate(m_quotas, quota, HwTokenMeta{.owner = *domain_id, .manage_refs = 1});
    if (!hw_id.has_value()) {
        return to_status(hw_id.error());
    }

    auto &hw = m_hw_runtimes[hw_id->index];
    {
        Guard<sync::SpinLock, IrqSave> const hw_guard{hw.lock};
        hw.broker = this;
        hw.live_generation = hw_id->generation;
        hw.is_virtual = is_virtual;
        hw.attached_physical = false;
        hw.virq = virq;
        hw.bound_ring = {};
        hw.vector_badge = 0;
        hw.credit_reserved = false;
        hw.in_flight = false;
        hw.pending_coalesced = false;
        hw.pending_timestamp = 0;
        hw.line_revoked = false;
    }

    if (!is_virtual) {
        if (auto const attached = irq::attach(virq, hw.registration, initial_mode);
            attached.is_err()) {
            teardown_hw_token_runtime(hw_id->index);
            auto _ = m_hw_tokens.destroy(m_quotas, *hw_id);
            return attached.unwrap_err();
        }
        Guard<sync::SpinLock, IrqSave> const hw_guard{hw.lock};
        hw.attached_physical = true;
    }

    auto const cap = ecs_cap::Capability::make(
        ecs_cap::PrimitiveKind::HwToken,
        user_rights_to_ecs_for_kind(ecs_cap::PrimitiveKind::HwToken, effective), hw_id->index,
        hw_id->generation, quota, /*badge=*/0);
    auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
    if (!slot.has_value()) {
        teardown_hw_token_runtime(hw_id->index);
        auto _ = m_hw_tokens.destroy(m_quotas, *hw_id);
        return to_status(slot.error());
    }

    *out = slot_to_cap_uandle(*slot);
    return Status::Ok;
}

auto EventBroker::create_timer_token(KoId const domain_koid, Rights const rights,
                                     ours::Uandle *const out, u64 *const token_io) -> Status {
    if (domain_koid == 0 || out == nullptr) {
        return Status::InvArgs;
    }
    Rights effective = Rights::None;
    if (auto const st = check_requested_source_rights(rights, ASYNC_SOURCE_MAX_RIGHTS, &effective);
        st != Status::Ok) {
        return st;
    }

    Guard guard{m_lock};
    auto const domain_id = ensure_domain_locked(domain_koid, token_io);
    if (!domain_id.has_value()) {
        return domain_id.error();
    }
    auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
    auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
    if (space == nullptr || !domain_meta.has_value()) {
        return Status::InternalError;
    }
    auto const quota = (*domain_meta)->root_quota;

    auto const tm_id =
        m_timers.allocate(m_quotas, quota, TimerMeta{.owner = *domain_id, .manage_refs = 1});
    if (!tm_id.has_value()) {
        return to_status(tm_id.error());
    }
    {
        auto &tm = m_timer_runtimes[tm_id->index];
        Guard<sync::SpinLock, IrqSave> const st_guard{tm.state_lock};
        tm.broker = this;
        tm.live_generation = tm_id->generation;
        tm.bound_ring = {};
        tm.timer_badge = 0;
        tm.credit_reserved = false;
        tm.fast_generation.store(tm_id->generation, std::memory_order_release);
    }

    auto const cap = ecs_cap::Capability::make(
        ecs_cap::PrimitiveKind::TimerToken,
        user_rights_to_ecs_for_kind(ecs_cap::PrimitiveKind::TimerToken, effective), tm_id->index,
        tm_id->generation, quota, /*badge=*/0);
    auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
    if (!slot.has_value()) {
        teardown_timer_runtime(tm_id->index);
        auto _ = m_timers.destroy(m_quotas, *tm_id);
        return to_status(slot.error());
    }
    *out = slot_to_cap_uandle(*slot);
    return Status::Ok;
}

auto EventBroker::create_signal_token(KoId const domain_koid, ustl::Arc<object::Dispatcher> watched,
                                      Signals const default_signals, Rights const rights,
                                      ours::Uandle *const out, u64 *const token_io) -> Status {
    if (domain_koid == 0 || !watched || out == nullptr) {
        return Status::InvArgs;
    }
    Rights effective = Rights::None;
    if (auto const st = check_requested_source_rights(rights, ASYNC_SOURCE_MAX_RIGHTS, &effective);
        st != Status::Ok) {
        return st;
    }

    DoomedObjects doomed{};
    {
        Guard guard{m_lock};
        auto const domain_id = ensure_domain_locked(domain_koid, token_io);
        if (!domain_id.has_value()) {
            return domain_id.error();
        }
        auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
        auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
        if (space == nullptr || !domain_meta.has_value()) {
            return Status::InternalError;
        }
        auto const quota = (*domain_meta)->root_quota;

        auto const sig_id =
            m_signals.allocate(m_quotas, quota, SignalMeta{.owner = *domain_id, .manage_refs = 1});
        if (!sig_id.has_value()) {
            return to_status(sig_id.error());
        }
        {
            auto &sig = m_signal_runtimes[sig_id->index];
            Guard op_guard{sig.op_lock};
            sig.broker = this;
            sig.watched_koid = watched->koid();
            sig.default_signals = default_signals;
            sig.watched = ustl::move(watched);
            sig.attached = false;
            {
                Guard<sync::SpinLock, IrqSave> const st_guard{sig.state_lock};
                sig.live_generation = sig_id->generation;
                sig.bound_ring = {};
                sig.signal_badge = 0;
                sig.credit_reserved = false;
            }
            sig.fast_generation.store(sig_id->generation, std::memory_order_release);
        }

        auto const cap = ecs_cap::Capability::make(
            ecs_cap::PrimitiveKind::SignalToken,
            user_rights_to_ecs_for_kind(ecs_cap::PrimitiveKind::SignalToken, effective),
            sig_id->index, sig_id->generation, quota, /*badge=*/0);
        auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
        if (!slot.has_value()) {
            teardown_signal_runtime(sig_id->index, doomed);
            auto _ = m_signals.destroy(m_quotas, *sig_id);
            return to_status(slot.error());
        }
        *out = slot_to_cap_uandle(*slot);
    }
    return Status::Ok;
}

// =============================================================================
// Capability Duplication, Minting, Grant, Frame VMO, Closing, and Revocation
// =============================================================================

auto EventBroker::retain_manage_ref_locked(ecs_cap::Capability const &cap) noexcept -> bool {
    switch (cap.kind) {
        case ecs_cap::PrimitiveKind::EventRing: {
            auto const meta = m_rings.column<RingMeta>(
                RingId{.index = cap.entity_index, .generation = cap.entity_generation});
            if (!meta.has_value()) {
                return false;
            }
            ++(*meta)->manage_refs;
            return true;
        }
        case ecs_cap::PrimitiveKind::Endpoint: {
            auto const meta = m_endpoints.column<EndpointMeta>(
                EndpointId{.index = cap.entity_index, .generation = cap.entity_generation});
            if (!meta.has_value()) {
                return false;
            }
            ++(*meta)->manage_refs;
            return true;
        }
        case ecs_cap::PrimitiveKind::FrameObject: {
            auto const meta = m_frames.column<FrameMeta>(
                FrameId{.index = cap.entity_index, .generation = cap.entity_generation});
            if (!meta.has_value()) {
                return false;
            }
            ++(*meta)->manage_refs;
            return true;
        }
        case ecs_cap::PrimitiveKind::HwToken: {
            auto const meta = m_hw_tokens.column<HwTokenMeta>(
                HwTokenId{.index = cap.entity_index, .generation = cap.entity_generation});
            if (!meta.has_value()) {
                return false;
            }
            ++(*meta)->manage_refs;
            return true;
        }
        case ecs_cap::PrimitiveKind::TimerToken: {
            auto const meta = m_timers.column<TimerMeta>(
                TimerId{.index = cap.entity_index, .generation = cap.entity_generation});
            if (!meta.has_value()) {
                return false;
            }
            ++(*meta)->manage_refs;
            return true;
        }
        case ecs_cap::PrimitiveKind::SignalToken: {
            auto const meta = m_signals.column<SignalMeta>(
                SignalId{.index = cap.entity_index, .generation = cap.entity_generation});
            if (!meta.has_value()) {
                return false;
            }
            ++(*meta)->manage_refs;
            return true;
        }
        default:
            return false;
    }
}

auto EventBroker::release_manage_ref_locked(ecs_cap::Capability const &cap,
                                            bool const force_destroy,
                                            DoomedObjects &doomed) noexcept -> void {
    switch (cap.kind) {
        case ecs_cap::PrimitiveKind::EventRing: {
            RingId const ring_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (auto const meta = m_rings.column<RingMeta>(ring_id); meta.has_value()) {
                if (!force_destroy && (*meta)->manage_refs > 1u) {
                    --(*meta)->manage_refs;
                    return;
                }
                (*meta)->manage_refs = 0u;
                if (m_rings.destroy(m_quotas, ring_id).has_value()) {
                    detach_ring_from_endpoints_locked(ring_id);
                    teardown_ring_runtime(ring_id.index);
                    unbind_actors_for_ring_locked(ring_id);
                    drop_replies_for_ring_locked(ring_id);
                    if (m_ring_vmos[ring_id.index]) {
                        doomed.push_vmo(std::move(m_ring_vmos[ring_id.index]));
                    }
                }
            }
            break;
        }
        case ecs_cap::PrimitiveKind::Endpoint: {
            EndpointId const ep_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (auto const meta = m_endpoints.column<EndpointMeta>(ep_id); meta.has_value()) {
                if (!force_destroy && (*meta)->manage_refs > 1u) {
                    --(*meta)->manage_refs;
                    return;
                }
                (*meta)->manage_refs = 0u;
                if (m_endpoints.destroy(m_quotas, ep_id).has_value()) {
                    teardown_endpoint_runtime(ep_id.index);
                }
            }
            break;
        }
        case ecs_cap::PrimitiveKind::FrameObject: {
            FrameId const frame_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (auto const meta = m_frames.column<FrameMeta>(frame_id); meta.has_value()) {
                if (!force_destroy && (*meta)->manage_refs > 1u) {
                    --(*meta)->manage_refs;
                    return;
                }
                (*meta)->manage_refs = 0u;
                if (m_frames.destroy(m_quotas, frame_id).has_value() &&
                    m_frame_vmos[frame_id.index]) {
                    doomed.push_vmo(std::move(m_frame_vmos[frame_id.index]));
                }
            }
            break;
        }
        case ecs_cap::PrimitiveKind::HwToken: {
            HwTokenId const hw_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (auto const meta = m_hw_tokens.column<HwTokenMeta>(hw_id); meta.has_value()) {
                if (!force_destroy && (*meta)->manage_refs > 1u) {
                    --(*meta)->manage_refs;
                    return;
                }
                (*meta)->manage_refs = 0u;
                if (m_hw_tokens.destroy(m_quotas, hw_id).has_value()) {
                    teardown_hw_token_runtime(hw_id.index);
                }
            }
            break;
        }
        case ecs_cap::PrimitiveKind::TimerToken: {
            TimerId const tm_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (auto const meta = m_timers.column<TimerMeta>(tm_id); meta.has_value()) {
                if (!force_destroy && (*meta)->manage_refs > 1u) {
                    --(*meta)->manage_refs;
                    return;
                }
                (*meta)->manage_refs = 0u;
                if (m_timers.destroy(m_quotas, tm_id).has_value()) {
                    teardown_timer_runtime(tm_id.index);
                }
            }
            break;
        }
        case ecs_cap::PrimitiveKind::SignalToken: {
            SignalId const sig_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (auto const meta = m_signals.column<SignalMeta>(sig_id); meta.has_value()) {
                if (!force_destroy && (*meta)->manage_refs > 1u) {
                    --(*meta)->manage_refs;
                    return;
                }
                (*meta)->manage_refs = 0u;
                if (m_signals.destroy(m_quotas, sig_id).has_value()) {
                    teardown_signal_runtime(sig_id.index, doomed);
                }
            }
            break;
        }
        default:
            break;
    }
}

auto EventBroker::duplicate_cap(KoId const domain_koid, ours::Uandle const src_handle,
                                Rights const rights, ours::Uandle *const out, u64 *const token_io)
    -> Status {
    if (!is_cap_uandle(src_handle) || out == nullptr) {
        return Status::BadHandle;
    }
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const base = space->caps.resolve(cap_uandle_to_slot(src_handle), ecs_cap::Rights::None);
    if (!base.has_value()) {
        return to_status(base.error());
    }
    if (!m_quotas.is_active(base->quota)) {
        return Status::BadHandle;
    }

    {
        Guard guard{m_lock};
        if (!is_live_entity_locked(*base)) {
            return Status::BadHandle;
        }
    }

    if (!ecs_cap::has_all(base->rights, ecs_cap::Rights::Duplicate)) {
        return Status::AccessDenied;
    }
    auto const held_user = ecs_to_user_rights(base->rights);
    if (rights != Rights::SameRights &&
        (std::to_underlying(rights) & ~std::to_underlying(held_user)) != 0u) {
        return Status::InvArgs;
    }

    ecs_cap::Capability derived = *base;
    if (rights != Rights::SameRights) {
        derived.rights = base->rights & user_rights_to_ecs_for_kind(base->kind, rights);
    }

    bool const retain_manage =
        derived.badge == 0u && ecs_cap::has_all(derived.rights, ecs_cap::Rights::Manage);
    if (retain_manage) {
        Guard guard{m_lock};
        if (!retain_manage_ref_locked(derived)) {
            return Status::BadHandle;
        }
    }

    auto const installed = space->caps.insert_reclaiming(derived, m_quotas);
    if (!installed.has_value()) {
        if (retain_manage) {
            DoomedObjects doomed{};
            Guard guard{m_lock};
            release_manage_ref_locked(derived, /*force_destroy=*/false, doomed);
        }
        return to_status(installed.error());
    }

    *out = slot_to_cap_uandle(*installed);
    return Status::Ok;
}

auto EventBroker::cancel_reply_handle(KoId const domain_koid, ours::Uandle const reply_handle,
                                      u64 *const token_io) -> Status {
    u32 ring_idx = 0;
    u32 slot_idx = 0;
    u32 expected_gen = 0;
    if (!unpack_reply_uandle(reply_handle, &ring_idx, &slot_idx, &expected_gen) ||
        ring_idx >= MAX_RINGS || slot_idx >= LOCAL_REPLIES_PER_RING) {
        return Status::BadHandle;
    }
    DomainId domain_id{};
    if (resolve_domain_fast(domain_koid, token_io, &domain_id) == nullptr) {
        return Status::BadHandle;
    }
    auto &rt = m_ring_runtimes[ring_idx];
    if (unpack_domain_token(rt.packed_consumer_domain.load(std::memory_order_acquire)) !=
        domain_id) {
        return Status::BadHandle;
    }
    LocalReplyEntry call{};
    {
        Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
        auto const bit = u64{1} << slot_idx;
        if (rt.live_generation == 0u || (rt.reply_used_mask & bit) == 0u ||
            rt.reply_gens[slot_idx] != expected_gen) {
            return Status::BadHandle;
        }
        call = rt.reply_entries[slot_idx];
        rt.reply_used_mask &= ~bit;
        rt.reply_gens[slot_idx] = (expected_gen + 1u) & CAP_GENERATION_MASK;
    }
    fail_call(call, Status::Cancelled);
    return Status::Ok;
}

auto EventBroker::close_cap_handle(KoId const domain_koid, ours::Uandle const target_handle,
                                   u64 *const token_io) -> Status {
    if (!is_cap_uandle(target_handle)) {
        return Status::BadHandle;
    }
    if (auto *const fast_space = resolve_domain_fast(domain_koid, token_io);
        fast_space != nullptr) {
        auto const slot = cap_uandle_to_slot(target_handle);
        auto const peeked = fast_space->caps.resolve(slot, ecs_cap::Rights::None);
        if (peeked.has_value()) {
            if (peeked->badge != 0u || !ecs_cap::has_all(peeked->rights, ecs_cap::Rights::Manage)) {
                auto const removed = fast_space->caps.remove(slot);
                return removed.has_value() ? Status::Ok : to_status(removed.error());
            }
        }
    }

    DoomedObjects doomed{};
    {
        Guard guard{m_lock};
        auto const domain_id = find_domain_locked(domain_koid, token_io);
        if (domain_id.is_none()) {
            return Status::BadHandle;
        }
        auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
        if (space == nullptr) {
            return Status::BadHandle;
        }
        auto const removed = space->caps.remove(cap_uandle_to_slot(target_handle));
        if (!removed.has_value()) {
            return to_status(removed.error());
        }
        if (removed->badge == 0u && ecs_cap::has_all(removed->rights, ecs_cap::Rights::Manage)) {
            release_manage_ref_locked(*removed, /*force_destroy=*/false, doomed);
        }
    }
    return Status::Ok;
}

auto EventBroker::precheck_mint(KoId const domain_koid, ours::Uandle const src_handle,
                                Rights const rights_mask, u64 const badge, u64 *const token_io)
    -> Status {
    if (!is_cap_uandle(src_handle)) {
        return Status::BadHandle;
    }
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const base = space->caps.resolve(cap_uandle_to_slot(src_handle), ecs_cap::Rights::None);
    if (!base.has_value()) {
        return to_status(base.error());
    }
    if (!m_quotas.is_active(base->quota)) {
        return Status::BadHandle;
    }
    {
        Guard guard{m_lock};
        if (!is_live_entity_locked(*base)) {
            return Status::BadHandle;
        }
    }
    auto const derived =
        base->attenuate(user_rights_to_ecs_for_kind(base->kind, rights_mask), badge);
    if (!derived.has_value()) {
        return to_status(derived.error());
    }
    if (has_unknown_cap_user_rights(rights_mask)) {
        return Status::InvArgs;
    }
    return Status::Ok;
}

auto EventBroker::mint_handle(KoId const domain_koid, ours::Uandle const src_handle,
                              Rights const rights_mask, u64 const badge, ours::Uandle *const out,
                              u64 *const token_io) -> Status {
    return grant_cap(domain_koid, src_handle, rights_mask, badge, domain_koid, out, token_io,
                     token_io);
}

auto EventBroker::grant_cap(KoId const src_domain_koid, ours::Uandle const src_handle,
                            Rights const rights_mask, u64 const badge, KoId const dst_domain_koid,
                            ours::Uandle *const out_dst, u64 *const src_token_io,
                            u64 *const dst_token_io) -> Status {
    if (!is_cap_uandle(src_handle)) {
        return Status::BadHandle;
    }
    DoomedObjects doomed{};
    Guard guard{m_lock};
    auto const src_domain = find_domain_locked(src_domain_koid, src_token_io);
    if (src_domain.is_none()) {
        return Status::BadHandle;
    }
    auto *const src_space = m_domain_spaces[src_domain->index].load(std::memory_order_relaxed);
    if (src_space == nullptr) {
        return Status::BadHandle;
    }

    auto const required =
        (src_domain_koid == dst_domain_koid) ? ecs_cap::Rights::None : ecs_cap::Rights::Grant;
    auto const base = src_space->caps.resolve(cap_uandle_to_slot(src_handle), required);
    if (!base.has_value()) {
        return to_status(base.error());
    }
    if (!m_quotas.is_active(base->quota) || !is_live_entity_locked(*base)) {
        return Status::BadHandle;
    }
    auto derived = base->attenuate(user_rights_to_ecs_for_kind(base->kind, rights_mask), badge);
    if (!derived.has_value()) {
        return to_status(derived.error());
    }
    if (has_unknown_cap_user_rights(rights_mask) || dst_domain_koid == 0 || out_dst == nullptr) {
        return Status::InvArgs;
    }

    auto const dst_domain = (src_domain_koid == dst_domain_koid)
                                ? std::expected<DomainId, Status>{*src_domain}
                                : ensure_domain_locked(dst_domain_koid, dst_token_io);
    if (!dst_domain.has_value()) {
        return dst_domain.error();
    }
    auto *const dst_space = m_domain_spaces[dst_domain->index].load(std::memory_order_relaxed);
    if (dst_space == nullptr) {
        return Status::InternalError;
    }

    ecs_cap::QuotaId minted_session_quota{};
    if (badge != 0) {
        auto const session_q = derive_session_quota_locked(base->quota);
        if (!session_q.has_value()) {
            return session_q.error();
        }
        minted_session_quota = *session_q;
        derived->quota = minted_session_quota;
    }

    bool const retain_manage =
        derived->badge == 0u && ecs_cap::has_all(derived->rights, ecs_cap::Rights::Manage);
    if (retain_manage && !retain_manage_ref_locked(*derived)) {
        return Status::BadHandle;
    }

    auto const installed = dst_space->caps.insert_reclaiming(*derived, m_quotas);
    if (!installed.has_value()) {
        if (retain_manage) {
            release_manage_ref_locked(*derived, /*force_destroy=*/false, doomed);
        }
        if (minted_session_quota.alive()) {
            auto _ = m_quotas.revoke(minted_session_quota);
            auto _ = m_quotas.reclaim_inactive();
        }
        return to_status(installed.error());
    }

    if (derived->kind == ecs_cap::PrimitiveKind::EventRing &&
        ecs_cap::has_all(derived->rights, ecs_cap::Rights::Receive)) {
        m_ring_runtimes[derived->entity_index].packed_consumer_domain.store(
            pack_domain_token(*dst_domain), std::memory_order_release);
    }

    *out_dst = slot_to_cap_uandle(*installed);
    return Status::Ok;
}

auto EventBroker::register_frame_vmo(KoId const domain_koid, ustl::Arc<mm::VmObject> vmo,
                                     Rights const rights, ours::Uandle *const out,
                                     u64 *const token_io) -> Status {
    if (domain_koid == 0 || !vmo || has_unknown_cap_user_rights(rights) || out == nullptr) {
        return Status::InvArgs;
    }
    auto const size_bytes = vmo->size();

    ustl::Arc<mm::VmObject> doomed_vmo;
    {
        Guard guard{m_lock};
        auto const domain_id = ensure_domain_locked(domain_koid, token_io);
        if (!domain_id.has_value()) {
            return domain_id.error();
        }
        auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
        auto const domain_meta = m_domains.column<DomainMeta>(*domain_id);
        if (space == nullptr || !domain_meta.has_value()) {
            return Status::InternalError;
        }
        auto const quota = (*domain_meta)->root_quota;

        auto const frame_id = m_frames.allocate(
            m_quotas, quota,
            FrameMeta{.owner = *domain_id, .size_bytes = size_bytes, .manage_refs = 1});
        if (!frame_id.has_value()) {
            return to_status(frame_id.error());
        }
        m_frame_vmos[frame_id->index] = ustl::move(vmo);

        auto const cap = ecs_cap::Capability::make(
            ecs_cap::PrimitiveKind::FrameObject,
            user_rights_to_ecs_for_kind(ecs_cap::PrimitiveKind::FrameObject, rights),
            frame_id->index, frame_id->generation, quota, /*badge=*/0);
        auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
        if (!slot.has_value()) {
            doomed_vmo = std::move(m_frame_vmos[frame_id->index]);
            auto _ = m_frames.destroy(m_quotas, *frame_id);
            return to_status(slot.error());
        }
        *out = slot_to_cap_uandle(*slot);
    }
    return Status::Ok;
}

auto EventBroker::resolve_frame_vmo(KoId const domain_koid, ours::Uandle const frame_handle,
                                    Rights const required, ustl::Arc<mm::VmObject> *const vmo_out,
                                    Rights *const rights_out, u64 *const token_io) -> Status {
    if (has_unknown_cap_user_rights(required) || vmo_out == nullptr) {
        return Status::InvArgs;
    }
    if (!is_cap_uandle(frame_handle)) {
        return Status::BadHandle;
    }

    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const resolved =
        space->caps.resolve(cap_uandle_to_slot(frame_handle), ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::FrameObject) {
        return Status::BadType;
    }
    auto const req_ecs = user_rights_to_ecs_for_kind(ecs_cap::PrimitiveKind::FrameObject, required);
    if (!ecs_cap::has_all(resolved->rights, req_ecs)) {
        return Status::AccessDenied;
    }

    Guard guard{m_lock};
    FrameId const frame_id{.index = resolved->entity_index,
                           .generation = resolved->entity_generation};
    if (!m_frames.column<FrameMeta>(frame_id).has_value() || !m_frame_vmos[frame_id.index]) {
        return Status::BadHandle;
    }
    *vmo_out = m_frame_vmos[frame_id.index];
    if (rights_out != nullptr) {
        *rights_out = ecs_to_user_rights(resolved->rights);
    }
    return Status::Ok;
}

auto EventBroker::resolve_notify_ring_locked(KoId const domain_koid, ours::Uandle const notify_ring,
                                             u64 *const token_io, RingId *const out) -> Status {
    if (!is_cap_uandle(notify_ring)) {
        return Status::BadHandle;
    }
    auto const domain_id = find_domain_locked(domain_koid, token_io);
    if (domain_id.is_none()) {
        return Status::BadHandle;
    }
    auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const notify = space->caps.resolve(cap_uandle_to_slot(notify_ring), ecs_cap::Rights::None);
    if (!notify.has_value()) {
        return to_status(notify.error());
    }
    if (!m_quotas.is_active(notify->quota)) {
        return Status::BadHandle;
    }
    if (notify->kind != ecs_cap::PrimitiveKind::EventRing) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(notify->rights, ecs_cap::Rights::Receive)) {
        return Status::AccessDenied;
    }
    auto const ring_id = RingId{
        .index = notify->entity_index,
        .generation = notify->entity_generation,
    };
    if (!m_rings.column<RingMeta>(ring_id).has_value()) {
        return Status::BadHandle;
    }
    *out = ring_id;
    return Status::Ok;
}

auto EventBroker::push_badge_revoked_locked(RingId const ring_id, u64 const badge) -> Status {
    ::event_ring::CompletionEntry const notice{
        .kind = ::event_ring::CompletionKind::BadgeRevoked,
        .mode = ::event_ring::PayloadMode::Inline,
        .inline_size = 0,
        .status = 0,
        .correlation_id = 0,
        .sender_badge = badge,
        .reply = ours::Uandle::Invalid,
        .ordinal = 0,
    };
    return push_cqe_to_ring(ring_id, notice);
}

auto EventBroker::check_notify_ring(KoId const domain_koid, ours::Uandle const notify_ring,
                                    u64 *const token_io) -> Status {
    Guard guard{m_lock};
    RingId ignored{};
    return resolve_notify_ring_locked(domain_koid, notify_ring, token_io, &ignored);
}

auto EventBroker::post_badge_revoked(KoId const domain_koid, ours::Uandle const notify_ring,
                                     u64 const badge, u64 *const token_io) -> Status {
    Guard guard{m_lock};
    RingId ring_id{};
    if (auto const status =
            resolve_notify_ring_locked(domain_koid, notify_ring, token_io, &ring_id);
        status != Status::Ok) {
        return status;
    }
    return push_badge_revoked_locked(ring_id, badge);
}

auto EventBroker::revoke_handle(KoId const domain_koid, ours::Uandle const target_handle,
                                ours::Uandle const notify_ring, u64 *const token_io) -> Status {
    if (!is_cap_uandle(target_handle)) {
        return Status::BadHandle;
    }
    if (notify_ring != ours::Uandle::Invalid && !is_cap_uandle(notify_ring)) {
        return Status::BadHandle;
    }
    // Fast lock-free path for releasing a temporary unmanaged borrowed handle without
    // touching the broker's global mutex.
    if (notify_ring == ours::Uandle::Invalid) {
        if (auto *const fast_space = resolve_domain_fast(domain_koid, token_io);
            fast_space != nullptr) {
            auto const slot = cap_uandle_to_slot(target_handle);
            auto const peeked = fast_space->caps.resolve(slot, ecs_cap::Rights::None);
            if (peeked.has_value() && peeked->badge == 0u) {
                if (!ecs_cap::has_all(peeked->rights, ecs_cap::Rights::Manage)) {
                    auto const removed = fast_space->caps.remove(slot);
                    return removed.has_value() ? Status::Ok : to_status(removed.error());
                }
            }
        }
    }

    DoomedObjects doomed{};
    {
        Guard guard{m_lock};
        auto const domain_id = find_domain_locked(domain_koid, token_io);
        if (domain_id.is_none()) {
            return Status::BadHandle;
        }
        auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
        if (space == nullptr) {
            return Status::BadHandle;
        }
        auto &caps = space->caps;
        auto const target_slot = cap_uandle_to_slot(target_handle);
        auto const target = caps.resolve(target_slot, ecs_cap::Rights::None);
        if (!target.has_value()) {
            return to_status(target.error());
        }

        RingId notify_ring_id{};
        if (notify_ring != ours::Uandle::Invalid) {
            if (auto const st =
                    resolve_notify_ring_locked(domain_koid, notify_ring, token_io, &notify_ring_id);
                st != Status::Ok) {
                return st;
            }
        }

        if (target->badge != 0) {
            auto const revoked_badge = target->badge;
            auto const session_quota = target->quota;
            if (!m_quotas.revoke(session_quota).has_value()) {
                return Status::BadHandle;
            }
            auto _ = caps.remove(target_slot);
            if (!m_quotas.has_children(session_quota) && m_quotas.used(session_quota) == 0u) {
                auto _ = m_quotas.try_reclaim_leaf(session_quota);
                // Nothing else to sweep, but calls made under the badge may still be waiting.
                fail_revoked_replies_locked();
            } else {
                sweep_all_locked(doomed);
            }

            if (notify_ring_id.alive() && m_rings.column<RingMeta>(notify_ring_id).has_value()) {
                return push_badge_revoked_locked(notify_ring_id, revoked_badge);
            }
            return Status::Ok;
        }

        auto const removed = caps.remove(target_slot);
        if (!removed.has_value()) {
            return to_status(removed.error());
        }
        if (ecs_cap::has_all(removed->rights, ecs_cap::Rights::Manage)) {
            release_manage_ref_locked(*removed, /*force_destroy=*/true, doomed);
        }
    }
    return Status::Ok;
}

// =============================================================================
// Lock-Free Hot Path: validate_enter_cap, Endpoint Selection, Coalesced Routing
// =============================================================================

auto EventBroker::validate_enter_cap(KoId const domain_koid, ours::Uandle const ring_handle,
                                     u64 *const token_io) -> Status {
    if (!is_cap_uandle(ring_handle)) {
        return Status::BadHandle;
    }
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const resolved =
        space->caps.resolve(cap_uandle_to_slot(ring_handle), ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::EventRing) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(resolved->rights, ecs_cap::Rights::Receive)) {
        return Status::AccessDenied;
    }
    if (resolved->entity_index >= MAX_RINGS ||
        m_ring_runtimes[resolved->entity_index].fast_generation.load(std::memory_order_acquire) !=
            resolved->entity_generation) {
        return Status::BadHandle;
    }
    return Status::Ok;
}

auto EventBroker::select_endpoint_worker_fast(EndpointId const ep_id, u64 const badge,
                                              RingId *const wait_ring_out) noexcept
    -> std::expected<RingId, RouteOutcome> {
    if (!ep_id.alive() || ep_id.index >= MAX_ENDPOINTS) {
        return std::unexpected(RouteOutcome::Rejected);
    }
    auto &ep = m_endpoint_runtimes[ep_id.index];
    if (ep.live_generation.load(std::memory_order_acquire) != ep_id.generation) {
        return std::unexpected(RouteOutcome::Rejected);
    }
    auto const count = ep.worker_count.load(std::memory_order_acquire);
    if (count == 0u || count > MAX_ENDPOINT_WORKERS) {
        if (wait_ring_out != nullptr) {
            *wait_ring_out = {};
        }
        return std::unexpected(RouteOutcome::Backpressured);
    }
    if (count == 1u) {
        auto const worker = unpack_ring_id(ep.packed_workers[0].load(std::memory_order_acquire));
        if (!worker.alive() || worker.index >= MAX_RINGS ||
            m_ring_runtimes[worker.index].fast_generation.load(std::memory_order_acquire) !=
                worker.generation) {
            if (wait_ring_out != nullptr) {
                *wait_ring_out = {};
            }
            return std::unexpected(RouteOutcome::Backpressured);
        }
        return worker;
    }

    u32 const start = badge != 0u ? static_cast<u32>((badge ^ (badge >> 32u)) % count)
                                  : (ep.rr_cursor.fetch_add(1u, std::memory_order_relaxed) % count);
    RingId first_live{};
    for (u32 off = 0; off < count; ++off) {
        auto const candidate = unpack_ring_id(
            ep.packed_workers[(start + off) % count].load(std::memory_order_acquire));
        if (!candidate.alive() || candidate.index >= MAX_RINGS ||
            m_ring_runtimes[candidate.index].fast_generation.load(std::memory_order_acquire) !=
                candidate.generation) {
            continue;
        }
        if (!first_live.alive()) {
            first_live = candidate;
        }
        if (ring_unreserved_free(candidate) > 0u) {
            return candidate;
        }
    }
    if (wait_ring_out != nullptr) {
        *wait_ring_out = first_live;
    }
    return std::unexpected(RouteOutcome::Backpressured);
}

auto EventBroker::commit_fast_inline_run(DomainCapSpace &sender_space,
                                         ecs_cap::QuotaId const sender_quota,
                                         RingId const source_ring,
                                         std::span<::event_ring::SubmissionEntry const> const sqes,
                                         u32 *const committed_out,
                                         RingId *const blocked_ring_out) noexcept -> RouteOutcome {
    *committed_out = 0u;
    if (sqes.empty()) {
        return RouteOutcome::Delivered;
    }
    auto const &first = sqes[0];

    // Fast Sub-Path A: Coalesced run of Inline `Reply` descriptors from `source_ring`. A call is
    // claimed as it is read -- from then on this run owes it its completion -- and the answers go
    // into the slots their Sends set aside, so a reply is never held back.
    if (first.op == ::event_ring::SubmissionOp::Reply) {
        static constexpr usize MAX_REPLY_RUN = 16;
        alignas(::event_ring::CompletionEntry)
            std::byte raw_run[MAX_REPLY_RUN * sizeof(::event_ring::CompletionEntry)];
        auto *const run = reinterpret_cast<::event_ring::CompletionEntry *>(raw_run);
        usize run_len = 0;
        RingId common_dst{};
        LocalReplyEntry revoked{};
        bool has_revoked = false;
        auto &src_rt = m_ring_runtimes[source_ring.index];

        {
            Guard<sync::SpinLock, IrqSave> const src_guard{src_rt.cq_lock};
            if (src_rt.live_generation != source_ring.generation) {
                return RouteOutcome::Rejected;
            }
            auto const max_scan = sqes.size() < MAX_REPLY_RUN ? sqes.size() : MAX_REPLY_RUN;
            for (usize i = 0; i < max_scan; ++i) {
                auto const &sqe = sqes[i];
                if ((sqe.flags & ::event_ring::SQE_FLAG_CHAIN) != 0u ||
                    sqe.op != ::event_ring::SubmissionOp::Reply ||
                    sqe.mode != ::event_ring::PayloadMode::Inline) {
                    break;
                }
                u32 ring_idx = 0;
                u32 slot_idx = 0;
                u32 expected_reply_gen = 0;
                if (!unpack_reply_uandle(sqe.target, &ring_idx, &slot_idx, &expected_reply_gen) ||
                    ring_idx != source_ring.index || slot_idx >= LOCAL_REPLIES_PER_RING) {
                    break;
                }
                auto const bit = u64{1} << slot_idx;
                if ((src_rt.reply_used_mask & bit) == 0u ||
                    src_rt.reply_gens[slot_idx] != expected_reply_gen) {
                    break;
                }
                auto const entry = src_rt.reply_entries[slot_idx];
                bool const is_revoked = !m_quotas.is_active(entry.quota);
                if (run_len != 0u && (is_revoked || entry.client_reply_ring != common_dst)) {
                    break;
                }
                src_rt.reply_used_mask &= ~bit;
                src_rt.reply_gens[slot_idx] =
                    (src_rt.reply_gens[slot_idx] + 1u) & CAP_GENERATION_MASK;
                if (is_revoked) {
                    revoked = entry;
                    has_revoked = true;
                    break;
                }
                common_dst = entry.client_reply_ring;
                run[run_len++] = ::event_ring::CompletionEntry{
                    .kind = ::event_ring::CompletionKind::RpcResponse,
                    .mode = ::event_ring::PayloadMode::Inline,
                    .inline_size = sqe.inline_size,
                    .status = 0,
                    .correlation_id = entry.correlation_id,
                    .sender_badge = 0,
                    .reply = ours::Uandle::Invalid,
                    .ordinal = sqe.ordinal,
                    .payload = sqe.payload,
                };
            }
        }

        if (has_revoked) {
            fail_call(revoked, Status::Cancelled);
            return RouteOutcome::Rejected;
        }
        if (run_len == 0u) {
            return RouteOutcome::Rejected;
        }
        // The calls are claimed, so these entries are used up whatever becomes of the caller.
        *committed_out = static_cast<u32>(run_len);

        auto &dst_rt = m_ring_runtimes[common_dst.index];
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const dst_guard{dst_rt.cq_lock};
        if (dst_rt.live_generation != common_dst.generation || !dst_rt.view.valid()) {
            return RouteOutcome::Rejected;
        }
        auto const cap = dst_rt.view.capacity();
        auto &cq_ctrl = dst_rt.view.cq_ctrl();
        auto const user_head = cq_ctrl.head.load(std::memory_order_acquire);
        auto const tail = dst_rt.kernel_cq_tail;
        auto const used = tail - user_head;
        if (cq_ctrl.capacity != cap || cq_ctrl.tail.load(std::memory_order_relaxed) != tail ||
            used > cap) {
            return RouteOutcome::Rejected;
        }
        // Short only if the caller moved its head backwards; what does not fit is then lost.
        auto pushed = static_cast<u32>(run_len);
        if (pushed > cap - used) {
            pushed = cap - used;
        }
        auto const entries = dst_rt.view.cq_entries();
        for (u32 i = 0; i < pushed; ++i) {
            entries[(tail + i) & (cap - 1u)] = run[i];
        }
        dst_rt.kernel_cq_tail = tail + pushed;
        cq_ctrl.tail.store(tail + pushed, std::memory_order_release);
        if (dst_rt.reserved_async_slots > run_len) {
            dst_rt.reserved_async_slots -= static_cast<u32>(run_len);
        } else {
            dst_rt.reserved_async_slots = 0u;
        }
        if (dst_rt.cq_waiters > 0u) {
            dst_rt.wake_event.signal();
        }
        return RouteOutcome::Delivered;
    }

    // Fast Sub-Path B: Coalesced run of Inline `Send` / `OneWay` targeting the same destination
    // `RingRuntime` (via direct `EventRing` capabilities or `Endpoint` capabilities).
    struct PendingSend {
        bool needs_reply = false;
        RingId reply_ring{};
        ecs_cap::QuotaId reply_quota{};
        ::event_ring::CompletionEntry cqe{};
    };
    static constexpr usize MAX_SEND_RUN = 16;
    alignas(PendingSend) std::byte raw_sends[MAX_SEND_RUN * sizeof(PendingSend)];
    auto *const sends = reinterpret_cast<PendingSend *>(raw_sends);
    usize send_len = 0;
    RingId common_dst{};
    // The calls of a run are answered on one ring, so their slots are set aside in one go.
    u32 calls = 0;
    RingId common_reply{};

    // Cache last resolved reply ring across the batch (clients reuse their own reply ring on all
    // 16 entries in a pipelined batch, avoiding 15 redundant CapTable lookups!).
    ours::Uandle cached_reply_handle = ours::Uandle::Invalid;
    RingId cached_reply_ring{};

    auto const max_scan = sqes.size() < MAX_SEND_RUN ? sqes.size() : MAX_SEND_RUN;
    for (usize i = 0; i < max_scan; ++i) {
        auto const &sqe = sqes[i];
        if ((sqe.flags & ::event_ring::SQE_FLAG_CHAIN) != 0u ||
            sqe.mode != ::event_ring::PayloadMode::Inline ||
            (sqe.op != ::event_ring::SubmissionOp::Send &&
             sqe.op != ::event_ring::SubmissionOp::OneWay)) {
            break;
        }
        auto const target_any =
            sender_space.caps.resolve(cap_uandle_to_slot(sqe.target), ecs_cap::Rights::None);
        if (!target_any.has_value() || !m_quotas.is_active(target_any->quota)) {
            if (send_len == 0u) {
                return RouteOutcome::Rejected;
            }
            break;
        }

        // Dispatch local actor commands (HwToken, TimerToken, SignalToken, Endpoint control).
        if (target_any->kind == ecs_cap::PrimitiveKind::HwToken) {
            if (send_len > 0u) {
                break;
            }
            *committed_out = 1u;
            return route_hw_token_op(sender_space, *target_any, sqe) ? RouteOutcome::Delivered
                                                                     : RouteOutcome::Rejected;
        }
        if (target_any->kind == ecs_cap::PrimitiveKind::TimerToken) {
            if (send_len > 0u) {
                break;
            }
            *committed_out = 1u;
            return route_timer_op(sender_space, *target_any, sqe) ? RouteOutcome::Delivered
                                                                  : RouteOutcome::Rejected;
        }
        if (target_any->kind == ecs_cap::PrimitiveKind::SignalToken) {
            if (send_len > 0u) {
                break;
            }
            *committed_out = 1u;
            return route_signal_op(sender_space, *target_any, sqe) ? RouteOutcome::Delivered
                                                                   : RouteOutcome::Rejected;
        }
        if (target_any->kind == ecs_cap::PrimitiveKind::Endpoint &&
            sqe.op == ::event_ring::SubmissionOp::OneWay &&
            (sqe.ordinal == static_cast<u64>(::event_ring::EndpointOp::AttachRing) ||
             sqe.ordinal == static_cast<u64>(::event_ring::EndpointOp::DetachRing)) &&
            ecs_cap::has_all(target_any->rights,
                             ecs_cap::Rights::Manage | ecs_cap::Rights::Receive)) {
            if (send_len > 0u) {
                break;
            }
            *committed_out = 1u;
            return route_endpoint_op(sender_space, *target_any, sqe) ? RouteOutcome::Delivered
                                                                     : RouteOutcome::Rejected;
        }

        if (!ecs_cap::has_all(target_any->rights, ecs_cap::Rights::Send)) {
            if (send_len == 0u) {
                return RouteOutcome::Rejected;
            }
            break;
        }

        RingId dst_ring{};
        if (target_any->kind == ecs_cap::PrimitiveKind::EventRing) {
            dst_ring = RingId{
                .index = target_any->entity_index,
                .generation = target_any->entity_generation,
            };
            if (dst_ring.index >= MAX_RINGS ||
                m_ring_runtimes[dst_ring.index].fast_generation.load(std::memory_order_acquire) !=
                    dst_ring.generation) {
                if (send_len == 0u) {
                    return RouteOutcome::Rejected;
                }
                break;
            }
        } else if (target_any->kind == ecs_cap::PrimitiveKind::Endpoint) {
            RingId wait_ring{};
            auto const chosen = select_endpoint_worker_fast(
                EndpointId{
                    .index = target_any->entity_index,
                    .generation = target_any->entity_generation,
                },
                target_any->badge, &wait_ring);
            if (!chosen.has_value()) {
                if (send_len > 0u) {
                    break;
                }
                if (blocked_ring_out != nullptr) {
                    *blocked_ring_out = wait_ring;
                }
                return chosen.error();
            }
            dst_ring = *chosen;
        } else {
            if (send_len == 0u) {
                return RouteOutcome::Rejected;
            }
            break;
        }

        if (send_len == 0u) {
            common_dst = dst_ring;
        } else if (dst_ring != common_dst) {
            break;
        }

        RingId reply_ring{};
        ecs_cap::QuotaId reply_quota{};
        bool const is_send = (sqe.op == ::event_ring::SubmissionOp::Send);
        if (is_send) {
            if (cached_reply_handle != ours::Uandle::Invalid && sqe.aux == cached_reply_handle) {
                reply_ring = cached_reply_ring;
            } else {
                auto const reply_cap = sender_space.caps.resolve(cap_uandle_to_slot(sqe.aux),
                                                                 ecs_cap::Rights::Receive);
                if (!reply_cap.has_value() ||
                    reply_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
                    !m_quotas.is_active(reply_cap->quota)) {
                    if (send_len == 0u) {
                        return RouteOutcome::Rejected;
                    }
                    break;
                }
                reply_ring = RingId{
                    .index = reply_cap->entity_index,
                    .generation = reply_cap->entity_generation,
                };
                if (reply_ring.index >= MAX_RINGS ||
                    m_ring_runtimes[reply_ring.index].fast_generation.load(
                        std::memory_order_acquire) != reply_ring.generation) {
                    if (send_len == 0u) {
                        return RouteOutcome::Rejected;
                    }
                    break;
                }
                cached_reply_handle = sqe.aux;
                cached_reply_ring = reply_ring;
            }
            reply_quota = (target_any->badge != 0u) ? target_any->quota : sender_quota;
            if (calls != 0u && reply_ring != common_reply) {
                break;
            }
            common_reply = reply_ring;
            ++calls;
        }

        sends[send_len++] = PendingSend{
            .needs_reply = is_send,
            .reply_ring = reply_ring,
            .reply_quota = reply_quota,
            .cqe =
                ::event_ring::CompletionEntry{
                    .kind = is_send ? ::event_ring::CompletionKind::RpcRequest
                                    : ::event_ring::CompletionKind::OneWayMessage,
                    .mode = ::event_ring::PayloadMode::Inline,
                    .inline_size = sqe.inline_size,
                    .status = 0,
                    .correlation_id = sqe.correlation_id,
                    .sender_badge = target_any->badge,
                    .reply = ours::Uandle::Invalid,
                    .ordinal = sqe.ordinal,
                    .payload = sqe.payload,
                },
        };
    }

    if (send_len == 0u) {
        return RouteOutcome::Rejected;
    }

    // Every call sets aside the slot its answer will take before the server can see the request;
    // the run ends at the first call that gets none.
    u32 granted = 0;
    if (calls != 0u) {
        granted = reserve_async_slots(common_reply, calls);
    }
    if (granted < calls) {
        u32 kept_calls = 0;
        usize keep = 0;
        for (; keep < send_len; ++keep) {
            if (sends[keep].needs_reply) {
                if (kept_calls == granted) {
                    break;
                }
                ++kept_calls;
            }
        }
        send_len = keep;
        if (send_len == 0u) {
            if (blocked_ring_out != nullptr) {
                *blocked_ring_out = common_reply;
            }
            return RouteOutcome::NoReplyCredit;
        }
    }

    // Calls whose request reached the server, each now holding one of those slots.
    u32 placed = 0;
    auto const outcome = [&]() noexcept -> RouteOutcome {
        // Single coalesced lock hold on `common_dst`: mints all local reply handles + commits all CQEs!
        auto &dst_rt = m_ring_runtimes[common_dst.index];
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const dst_guard{dst_rt.cq_lock};
        if (dst_rt.live_generation != common_dst.generation || !dst_rt.view.valid()) {
            return RouteOutcome::Rejected;
        }
        auto const cap = dst_rt.view.capacity();
        auto &cq_ctrl = dst_rt.view.cq_ctrl();
        auto const user_head = cq_ctrl.head.load(std::memory_order_acquire);
        auto const tail = dst_rt.kernel_cq_tail;
        auto const used = tail - user_head;
        if (cq_ctrl.capacity != cap || cq_ctrl.tail.load(std::memory_order_relaxed) != tail ||
            used > cap) {
            return RouteOutcome::Rejected;
        }
        auto const total_free = cap - used;
        auto const avail_cq = total_free > dst_rt.reserved_async_slots
                                  ? (total_free - dst_rt.reserved_async_slots)
                                  : 0u;
        if (avail_cq == 0u) {
            if (blocked_ring_out != nullptr) {
                *blocked_ring_out = common_dst;
            }
            return RouteOutcome::Backpressured;
        }

        auto const max_take = send_len < avail_cq ? send_len : static_cast<usize>(avail_cq);
        auto const entries = dst_rt.view.cq_entries();
        usize committed = 0;
        for (usize i = 0; i < max_take; ++i) {
            auto item = sends[i];
            if (item.needs_reply) {
                u64 const free_replies = ~dst_rt.reply_used_mask;
                if (free_replies == 0u) {
                    if (committed == 0u) {
                        if (blocked_ring_out != nullptr) {
                            *blocked_ring_out = common_dst;
                        }
                        return RouteOutcome::Backpressured;
                    }
                    break;
                }
                auto const r_slot = static_cast<u32>(std::countr_zero(free_replies));
                dst_rt.reply_used_mask |= (u64{1} << r_slot);
                auto const odd_gen = (dst_rt.reply_gens[r_slot] + 1u) & CAP_GENERATION_MASK;
                dst_rt.reply_gens[r_slot] = odd_gen;
                dst_rt.reply_entries[r_slot] = LocalReplyEntry{
                    .client_reply_ring = item.reply_ring,
                    .quota = item.reply_quota,
                    .correlation_id = item.cqe.correlation_id,
                };
                item.cqe.reply = pack_reply_uandle(common_dst.index, r_slot, odd_gen);
                ++placed;
            }
            entries[(tail + static_cast<u32>(committed)) & (cap - 1u)] = item.cqe;
            ++committed;
        }

        dst_rt.kernel_cq_tail = tail + static_cast<u32>(committed);
        cq_ctrl.tail.store(tail + static_cast<u32>(committed), std::memory_order_release);
        if (dst_rt.cq_waiters > 0u) {
            dst_rt.wake_event.signal();
        }
        *committed_out = static_cast<u32>(committed);
        return RouteOutcome::Delivered;
    }();
    if (granted > placed) {
        release_async_slots(common_reply, granted - placed);
    }
    if (outcome == RouteOutcome::Backpressured && calls != 0u && common_reply == common_dst) {
        // A ring calling itself: the slot set aside may be what left no room, and only the caller
        // drains that ring.
        if (blocked_ring_out != nullptr) {
            *blocked_ring_out = common_reply;
        }
        return RouteOutcome::NoReplyCredit;
    }
    return outcome;
}

// =============================================================================
// Actor Operations (EndpointOp, HwTokenOp, TimerOp, SignalOp)
// =============================================================================

auto EventBroker::route_endpoint_op(DomainCapSpace &sender_space, ecs_cap::Capability const &ep_cap,
                                    ::event_ring::SubmissionEntry const &sqe) noexcept -> bool {
    if (sqe.op != ::event_ring::SubmissionOp::OneWay ||
        !ecs_cap::has_all(ep_cap.rights, ecs_cap::Rights::Manage | ecs_cap::Rights::Receive) ||
        !m_quotas.is_active(ep_cap.quota)) {
        return false;
    }
    auto const ring_cap =
        sender_space.caps.resolve(cap_uandle_to_slot(sqe.aux), ecs_cap::Rights::Receive);
    if (!ring_cap.has_value() || ring_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
        !m_quotas.is_active(ring_cap->quota)) {
        return false;
    }
    EndpointId const ep_id{.index = ep_cap.entity_index, .generation = ep_cap.entity_generation};
    RingId const worker_id{.index = ring_cap->entity_index,
                           .generation = ring_cap->entity_generation};
    auto const packed = pack_ring_id(worker_id);

    Guard guard{m_lock};
    if (!m_endpoints.column<EndpointMeta>(ep_id).has_value() ||
        !m_rings.column<RingMeta>(worker_id).has_value()) {
        return false;
    }
    auto &ep = m_endpoint_runtimes[ep_id.index];
    auto const count = ep.worker_count.load(std::memory_order_relaxed);

    if (sqe.ordinal == static_cast<u64>(::event_ring::EndpointOp::AttachRing)) {
        for (u32 i = 0; i < count; ++i) {
            if (ep.packed_workers[i].load(std::memory_order_relaxed) == packed) {
                return true;
            }
        }
        if (count >= MAX_ENDPOINT_WORKERS) {
            return false;
        }
        ep.packed_workers[count].store(packed, std::memory_order_release);
        ep.worker_count.store(count + 1u, std::memory_order_release);
        return true;
    }
    if (sqe.ordinal == static_cast<u64>(::event_ring::EndpointOp::DetachRing)) {
        for (u32 i = 0; i < count; ++i) {
            if (ep.packed_workers[i].load(std::memory_order_relaxed) == packed) {
                for (u32 j = i + 1u; j < count; ++j) {
                    ep.packed_workers[j - 1u].store(
                        ep.packed_workers[j].load(std::memory_order_relaxed),
                        std::memory_order_release);
                }
                ep.packed_workers[count - 1u].store(0u, std::memory_order_release);
                ep.worker_count.store(count - 1u, std::memory_order_release);
                return true;
            }
        }
        return false;
    }
    return false;
}

auto EventBroker::route_hw_token_op(DomainCapSpace &sender_space, ecs_cap::Capability const &hw_cap,
                                    ::event_ring::SubmissionEntry const &sqe) noexcept -> bool {
    if (sqe.op != ::event_ring::SubmissionOp::OneWay || !m_quotas.is_active(hw_cap.quota) ||
        hw_cap.entity_index >= MAX_HW_TOKENS) {
        return false;
    }
    HwTokenId const hw_id{.index = hw_cap.entity_index, .generation = hw_cap.entity_generation};
    auto &hw = m_hw_runtimes[hw_id.index];
    auto const op = static_cast<::event_ring::HwTokenOp>(sqe.ordinal);

    switch (op) {
        case ::event_ring::HwTokenOp::Bind: {
            if (!ecs_cap::has_all(hw_cap.rights, ecs_cap::Rights::Receive)) {
                return false;
            }
            auto const bind_req = sqe.read_inline<::event_ring::HwBindPayload>();
            if (!bind_req.has_value() || bind_req->reserved != 0u) {
                return false;
            }
            auto const target_ring_cap =
                sender_space.caps.resolve(cap_uandle_to_slot(sqe.aux), ecs_cap::Rights::Receive);
            if (!target_ring_cap.has_value() ||
                target_ring_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
                !m_quotas.is_active(target_ring_cap->quota)) {
                return false;
            }
            RingId const target_ring{
                .index = target_ring_cap->entity_index,
                .generation = target_ring_cap->entity_generation,
            };
            if (target_ring.index >= MAX_RINGS ||
                m_ring_runtimes[target_ring.index].fast_generation.load(
                    std::memory_order_acquire) != target_ring.generation) {
                return false;
            }

            ustl::Option<irq::LineMode> mode{ustl::NONE};
            if (!decode_line_mode(bind_req->line_options, &mode)) {
                return false;
            }
            if (!reserve_async_slot(target_ring)) {
                return false;
            }

            bool is_virtual = true;
            VIrqNum virq = VIrqNum::Invalid;
            bool need_reattach = false;
            {
                Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{hw.lock};
                if (hw.live_generation != hw_id.generation || hw.line_revoked ||
                    hw.bound_ring.alive() || (hw.is_virtual && bind_req->line_options != 0u) ||
                    (!hw.is_virtual && !hw.attached_physical)) {
                    // Release outside hw.lock below.
                    is_virtual = false;
                    virq = VIrqNum::Invalid;
                } else {
                    is_virtual = hw.is_virtual;
                    virq = hw.virq;
                    need_reattach = (!is_virtual && bind_req->line_options != 0u);
                    hw.bound_ring = target_ring;
                    hw.vector_badge = bind_req->vector_badge;
                    hw.credit_reserved = true;
                    if (is_virtual) {
                        if (hw.pending_coalesced && !hw.in_flight) {
                            auto const cqe = make_irq_cqe(hw.vector_badge, hw.pending_timestamp);
                            if (push_cqe_to_ring(target_ring, cqe, /*use_reserved_async=*/true,
                                                 /*consume_reserved_async=*/false) == Status::Ok) {
                                hw.in_flight = true;
                                hw.pending_coalesced = false;
                                hw.pending_timestamp = 0;
                            }
                        }
                        return true;
                    }
                    hw.in_flight = false;
                    hw.pending_coalesced = false;
                    hw.pending_timestamp = 0;
                }
            }
            if (virq == VIrqNum::Invalid) {
                release_async_slots(target_ring);
                return false;
            }

            if (need_reattach) {
                auto _ = irq::detach(hw.registration);
                if (auto const attached = irq::attach(virq, hw.registration, mode);
                    attached.is_err()) {
                    bool release = false;
                    {
                        Guard<sync::SpinLock, IrqSave> const guard{hw.lock};
                        hw.attached_physical = false;
                        release = hw.credit_reserved;
                        hw.bound_ring = {};
                        hw.vector_badge = 0;
                        hw.credit_reserved = false;
                    }
                    if (release) {
                        release_async_slots(target_ring);
                    }
                    return false;
                }
            }
            if (irq::unmask(virq) != Status::Ok) {
                bool release = false;
                {
                    Guard<sync::SpinLock, IrqSave> const guard{hw.lock};
                    release = hw.credit_reserved;
                    hw.bound_ring = {};
                    hw.vector_badge = 0;
                    hw.credit_reserved = false;
                }
                if (release) {
                    release_async_slots(target_ring);
                }
                return false;
            }
            return true;
        }

        case ::event_ring::HwTokenOp::Ack: {
            if (!ecs_cap::has_all(hw_cap.rights, ecs_cap::Rights::Receive)) {
                return false;
            }
            bool finalize_physical = false;
            VIrqNum virq = VIrqNum::Invalid;
            {
                Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{hw.lock};
                if (hw.live_generation != hw_id.generation || hw.line_revoked ||
                    !hw.bound_ring.alive()) {
                    return false;
                }
                if (!hw.in_flight) {
                    return true;
                }
                if (hw.pending_coalesced) {
                    auto const cqe = make_irq_cqe(hw.vector_badge, hw.pending_timestamp);
                    if (push_cqe_to_ring(hw.bound_ring, cqe, /*use_reserved_async=*/true,
                                         /*consume_reserved_async=*/false) != Status::Ok) {
                        return false;
                    }
                    hw.pending_coalesced = false;
                    hw.pending_timestamp = 0;
                    return true;
                }
                hw.in_flight = false;
                finalize_physical = !hw.is_virtual;
                virq = hw.virq;
            }
            if (finalize_physical) {
                irq::finalize_oneshot(virq, hw.registration);
            }
            return true;
        }

        case ::event_ring::HwTokenOp::Unbind: {
            if (!ecs_cap::has_all(hw_cap.rights, ecs_cap::Rights::Receive)) {
                return false;
            }
            VIrqNum mask_virq = VIrqNum::Invalid;
            RingId old_ring{};
            bool had_credit = false;
            {
                Guard<sync::SpinLock, IrqSave> const guard{hw.lock};
                if (hw.live_generation != hw_id.generation || !hw.bound_ring.alive()) {
                    return false;
                }
                if (!hw.is_virtual && hw.attached_physical) {
                    mask_virq = hw.virq;
                }
                old_ring = hw.bound_ring;
                had_credit = hw.credit_reserved;
                hw.bound_ring = {};
                hw.vector_badge = 0;
                hw.credit_reserved = false;
                hw.in_flight = false;
                hw.pending_coalesced = false;
                hw.pending_timestamp = 0;
            }
            if (mask_virq != VIrqNum::Invalid) {
                auto _ = irq::mask(mask_virq);
            }
            if (had_credit && old_ring.alive()) {
                release_async_slots(old_ring);
            }
            return true;
        }

        case ::event_ring::HwTokenOp::Trigger: {
            if (!ecs_cap::has_all(hw_cap.rights, ecs_cap::Rights::Send)) {
                return false;
            }
            auto const ts = sqe.read_inline<u64>();
            if (!ts.has_value()) {
                return false;
            }
            Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{hw.lock};
            if (hw.live_generation != hw_id.generation || !hw.is_virtual || hw.line_revoked) {
                return false;
            }
            deliver_hw_irq_locked(hw, *ts);
            return true;
        }
    }
    return false;
}

auto EventBroker::route_timer_op(DomainCapSpace &sender_space, ecs_cap::Capability const &timer_cap,
                                 ::event_ring::SubmissionEntry const &sqe) noexcept -> bool {
    if (sqe.op != ::event_ring::SubmissionOp::OneWay ||
        !ecs_cap::has_all(timer_cap.rights, ecs_cap::Rights::Receive) ||
        !m_quotas.is_active(timer_cap.quota) || timer_cap.entity_index >= MAX_TIMERS) {
        return false;
    }
    auto &tm = m_timer_runtimes[timer_cap.entity_index];
    if (tm.fast_generation.load(std::memory_order_acquire) != timer_cap.entity_generation) {
        return false;
    }
    auto const op = static_cast<::event_ring::TimerOp>(sqe.ordinal);

    Guard op_guard{tm.op_lock};
    if (tm.fast_generation.load(std::memory_order_acquire) != timer_cap.entity_generation) {
        return false;
    }

    if (op == ::event_ring::TimerOp::Cancel) {
        auto _ = tm.timer.cancel();
        RingId old_ring{};
        bool had_credit = false;
        {
            Guard<sync::SpinLock, IrqSave> const guard{tm.state_lock};
            old_ring = tm.bound_ring;
            had_credit = tm.credit_reserved;
            tm.bound_ring = {};
            tm.timer_badge = 0;
            tm.credit_reserved = false;
        }
        if (had_credit && old_ring.alive()) {
            release_async_slots(old_ring);
        }
        return true;
    }

    if (op == ::event_ring::TimerOp::ArmAbsolute) {
        auto const arm_req = sqe.read_inline<::event_ring::TimerArmPayload>();
        if (!arm_req.has_value()) {
            return false;
        }
        auto const target_ring_cap =
            sender_space.caps.resolve(cap_uandle_to_slot(sqe.aux), ecs_cap::Rights::Receive);
        if (!target_ring_cap.has_value() ||
            target_ring_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
            !m_quotas.is_active(target_ring_cap->quota)) {
            return false;
        }
        RingId const target_ring{
            .index = target_ring_cap->entity_index,
            .generation = target_ring_cap->entity_generation,
        };
        if (target_ring.index >= MAX_RINGS ||
            m_ring_runtimes[target_ring.index].fast_generation.load(std::memory_order_acquire) !=
                target_ring.generation) {
            return false;
        }

        // Cancel any previous arming with state_lock dropped before reserving the new credit.
        auto _ = tm.timer.cancel();
        RingId old_ring{};
        bool had_credit = false;
        {
            Guard<sync::SpinLock, IrqSave> const guard{tm.state_lock};
            old_ring = tm.bound_ring;
            had_credit = tm.credit_reserved;
            tm.bound_ring = {};
            tm.credit_reserved = false;
        }
        if (had_credit && old_ring.alive()) {
            release_async_slots(old_ring);
        }

        if (!reserve_async_slot(target_ring)) {
            return false;
        }
        {
            Guard<sync::SpinLock, IrqSave> const guard{tm.state_lock};
            if (tm.live_generation != timer_cap.entity_generation) {
                release_async_slots(target_ring);
                return false;
            }
            tm.bound_ring = target_ring;
            tm.timer_badge = arm_req->timer_badge;
            tm.credit_reserved = true;
        }
        tm.timer.activate(to_kernel_deadline(arm_req->deadline), &EventBroker::on_timer_expired,
                          &tm);
        return true;
    }
    return false;
}

auto EventBroker::route_signal_op(DomainCapSpace &sender_space, ecs_cap::Capability const &sig_cap,
                                  ::event_ring::SubmissionEntry const &sqe) noexcept -> bool {
    if (sqe.op != ::event_ring::SubmissionOp::OneWay ||
        !ecs_cap::has_all(sig_cap.rights, ecs_cap::Rights::Receive) ||
        !m_quotas.is_active(sig_cap.quota) || sig_cap.entity_index >= MAX_SIGNALS) {
        return false;
    }
    auto &sig = m_signal_runtimes[sig_cap.entity_index];
    if (sig.fast_generation.load(std::memory_order_acquire) != sig_cap.entity_generation) {
        return false;
    }
    auto const op = static_cast<::event_ring::SignalOp>(sqe.ordinal);

    Guard op_guard{sig.op_lock};
    if (sig.fast_generation.load(std::memory_order_acquire) != sig_cap.entity_generation ||
        !sig.watched) {
        return false;
    }

    if (op == ::event_ring::SignalOp::Unbind) {
        if (sig.attached) {
            auto _ = sig.watched->detach_observer(&sig, nullptr);
            sig.attached = false;
        }
        RingId old_ring{};
        bool had_credit = false;
        {
            Guard<sync::SpinLock, IrqSave> const guard{sig.state_lock};
            old_ring = sig.bound_ring;
            had_credit = sig.credit_reserved;
            sig.bound_ring = {};
            sig.signal_badge = 0;
            sig.credit_reserved = false;
        }
        if (had_credit && old_ring.alive()) {
            release_async_slots(old_ring);
        }
        return true;
    }

    if (op == ::event_ring::SignalOp::Bind) {
        auto const bind_req = sqe.read_inline<::event_ring::SignalBindPayload>();
        if (!bind_req.has_value() || bind_req->reserved != 0u) {
            return false;
        }
        auto const target_ring_cap =
            sender_space.caps.resolve(cap_uandle_to_slot(sqe.aux), ecs_cap::Rights::Receive);
        if (!target_ring_cap.has_value() ||
            target_ring_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
            !m_quotas.is_active(target_ring_cap->quota)) {
            return false;
        }
        RingId const target_ring{
            .index = target_ring_cap->entity_index,
            .generation = target_ring_cap->entity_generation,
        };
        if (target_ring.index >= MAX_RINGS ||
            m_ring_runtimes[target_ring.index].fast_generation.load(std::memory_order_acquire) !=
                target_ring.generation) {
            return false;
        }

        Signals const mask = bind_req->trigger_signals != 0u
                                 ? static_cast<Signals>(bind_req->trigger_signals)
                                 : sig.default_signals;
        if (mask == Signals::None) {
            return false;
        }

        if (sig.attached) {
            auto _ = sig.watched->detach_observer(&sig, nullptr);
            sig.attached = false;
        }
        RingId old_ring{};
        bool had_credit = false;
        {
            Guard<sync::SpinLock, IrqSave> const guard{sig.state_lock};
            old_ring = sig.bound_ring;
            had_credit = sig.credit_reserved;
            sig.bound_ring = {};
            sig.credit_reserved = false;
        }
        if (had_credit && old_ring.alive()) {
            release_async_slots(old_ring);
        }

        if (!reserve_async_slot(target_ring)) {
            return false;
        }
        {
            Guard<sync::SpinLock, IrqSave> const guard{sig.state_lock};
            if (sig.live_generation != sig_cap.entity_generation) {
                release_async_slots(target_ring);
                return false;
            }
            sig.bound_ring = target_ring;
            sig.signal_badge = bind_req->signal_badge;
            sig.credit_reserved = true;
        }
        if (sig.watched->attach_observer(&sig, &sig, mask) != Status::Ok) {
            bool release = false;
            {
                Guard<sync::SpinLock, IrqSave> const guard{sig.state_lock};
                release = sig.credit_reserved;
                sig.bound_ring = {};
                sig.credit_reserved = false;
            }
            if (release) {
                release_async_slots(target_ring);
            }
            return false;
        }
        sig.attached = true;
        return true;
    }
    return false;
}

// =============================================================================
// Chained & Delegated-Capability Transactions (`FrameSlice`, `HandleTransfer`, `SQE_FLAG_CHAIN`)
// =============================================================================

auto EventBroker::commit_chain_transaction(
    DomainId const sender_domain, DomainCapSpace &sender_space, ecs_cap::QuotaId const sender_quota,
    RingId const source_ring, std::span<::event_ring::SubmissionEntry const> const chain,
    RingId *const blocked_ring_out, u32 *const answered_out) noexcept -> RouteOutcome {
    *answered_out = 0u;
    struct PreparedStep {
        bool is_send = false;
        bool is_reply = false;
        RingId dst_ring{};
        RingId reply_ring{};
        ecs_cap::QuotaId reply_quota{};
        u32 consumed_local_slot = 0;
        u32 consumed_gen = 0;
        u32 minted_local_slot = 0;
        u32 minted_gen = 0;
        bool has_minted_reply = false;
        bool has_credit = false;
        ::event_ring::CompletionEntry cqe{};
        DelegatedCapCleanup cleanup{};
    };
    std::array<PreparedStep, ::event_ring::MAX_CHAIN_LENGTH> steps{};
    usize prepared = 0;

    // Takes the cq_lock of the ring a step minted on -- which may be the source ring or the ring
    // the failing step was looking at -- and of its reply ring, so it is called with no cq_lock
    // held. False when someone else has already answered the step's call.
    auto unwind_step = [&](PreparedStep &st) noexcept -> bool {
        bool unanswered = true;
        if (st.has_minted_reply) {
            unanswered = claim_reply(st.dst_ring, st.minted_local_slot, st.minted_gen, nullptr);
        }
        if (st.has_credit && unanswered) {
            release_async_slots(st.reply_ring);
        }
        rollback_delegated_payload(st.cleanup);
        return unanswered;
    };
    auto rollback_steps = [&](usize const count) noexcept {
        for (usize rev = count; rev > 0; --rev) {
            if (!unwind_step(steps[rev - 1u])) {
                *answered_out |= 1u << (rev - 1u);
            }
        }
    };
    // Where to report no room on |blocked|. A slot this chain set aside there may be what left
    // none, and only the caller drains its reply ring.
    auto backpressure = [&](RingId const blocked, PreparedStep const &current,
                            usize const count) noexcept -> RouteOutcome {
        if (blocked_ring_out != nullptr) {
            *blocked_ring_out = blocked;
        }
        bool own_reply_ring = current.is_send && current.reply_ring == blocked;
        for (usize p = 0; p < count; ++p) {
            own_reply_ring = own_reply_ring || (steps[p].is_send && steps[p].reply_ring == blocked);
        }
        if (own_reply_ring) {
            return RouteOutcome::NoReplyCredit;
        }
        return RouteOutcome::Backpressured;
    };

    for (usize i = 0; i < chain.size(); ++i) {
        auto const &sqe = chain[i];
        PreparedStep step{};

        if (sqe.op == ::event_ring::SubmissionOp::Reply) {
            u32 ring_idx = 0;
            u32 slot_idx = 0;
            u32 expected_gen = 0;
            if (!unpack_reply_uandle(sqe.target, &ring_idx, &slot_idx, &expected_gen) ||
                ring_idx != source_ring.index || slot_idx >= LOCAL_REPLIES_PER_RING) {
                rollback_steps(prepared);
                return RouteOutcome::Rejected;
            }
            for (usize p = 0; p < prepared; ++p) {
                if (steps[p].is_reply && steps[p].consumed_local_slot == slot_idx) {
                    rollback_steps(prepared);
                    return RouteOutcome::Rejected;
                }
            }
            LocalReplyEntry entry{};
            bool pending = false;
            {
                auto &src_rt = m_ring_runtimes[source_ring.index];
                Guard<sync::SpinLock, IrqSave> const guard{src_rt.cq_lock};
                if (src_rt.live_generation == source_ring.generation &&
                    (src_rt.reply_used_mask & (u64{1} << slot_idx)) != 0u &&
                    src_rt.reply_gens[slot_idx] == expected_gen) {
                    entry = src_rt.reply_entries[slot_idx];
                    pending = true;
                }
            }
            if (pending && !m_quotas.is_active(entry.quota)) {
                rollback_steps(prepared);
                if (claim_reply(source_ring, slot_idx, expected_gen, nullptr)) {
                    fail_call(entry, Status::Cancelled);
                }
                return RouteOutcome::Rejected;
            }
            if (!pending || !entry.client_reply_ring.alive() ||
                entry.client_reply_ring.index >= MAX_RINGS ||
                m_ring_runtimes[entry.client_reply_ring.index].fast_generation.load(
                    std::memory_order_acquire) != entry.client_reply_ring.generation) {
                rollback_steps(prepared);
                return RouteOutcome::Rejected;
            }
            step.is_reply = true;
            step.dst_ring = entry.client_reply_ring;
            step.consumed_local_slot = slot_idx;
            step.consumed_gen = expected_gen;
            step.cqe = ::event_ring::CompletionEntry{
                .kind = ::event_ring::CompletionKind::RpcResponse,
                .mode = sqe.mode,
                .inline_size = sqe.inline_size,
                .status = 0,
                .correlation_id = entry.correlation_id,
                .sender_badge = 0,
                .reply = ours::Uandle::Invalid,
                .ordinal = sqe.ordinal,
                .payload = sqe.payload,
            };
        } else if (sqe.op == ::event_ring::SubmissionOp::Send ||
                   sqe.op == ::event_ring::SubmissionOp::OneWay) {
            if (chain.size() == 1u && sqe.mode == ::event_ring::PayloadMode::Inline) {
                // Single-element inline actor/message should already take commit_fast_inline_run;
                // support fallback cleanly if reached.
                u32 one = 0;
                return commit_fast_inline_run(sender_space, sender_quota, source_ring, chain, &one,
                                              blocked_ring_out);
            }
            auto const target_cap =
                sender_space.caps.resolve(cap_uandle_to_slot(sqe.target), ecs_cap::Rights::Send);
            if (!target_cap.has_value() || !m_quotas.is_active(target_cap->quota)) {
                rollback_steps(prepared);
                return RouteOutcome::Rejected;
            }
            if (target_cap->kind == ecs_cap::PrimitiveKind::EventRing) {
                step.dst_ring = RingId{
                    .index = target_cap->entity_index,
                    .generation = target_cap->entity_generation,
                };
            } else if (target_cap->kind == ecs_cap::PrimitiveKind::Endpoint) {
                RingId wait_ring{};
                auto const chosen = select_endpoint_worker_fast(
                    EndpointId{
                        .index = target_cap->entity_index,
                        .generation = target_cap->entity_generation,
                    },
                    target_cap->badge, &wait_ring);
                if (!chosen.has_value()) {
                    rollback_steps(prepared);
                    if (blocked_ring_out != nullptr) {
                        *blocked_ring_out = wait_ring;
                    }
                    return chosen.error();
                }
                step.dst_ring = *chosen;
            } else {
                rollback_steps(prepared);
                return RouteOutcome::Rejected;
            }
            if (step.dst_ring.index >= MAX_RINGS ||
                m_ring_runtimes[step.dst_ring.index].fast_generation.load(
                    std::memory_order_acquire) != step.dst_ring.generation) {
                rollback_steps(prepared);
                return RouteOutcome::Rejected;
            }

            if (sqe.op == ::event_ring::SubmissionOp::Send) {
                auto const reply_cap = sender_space.caps.resolve(cap_uandle_to_slot(sqe.aux),
                                                                 ecs_cap::Rights::Receive);
                if (!reply_cap.has_value() ||
                    reply_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
                    !m_quotas.is_active(reply_cap->quota)) {
                    rollback_steps(prepared);
                    return RouteOutcome::Rejected;
                }
                step.reply_ring = RingId{
                    .index = reply_cap->entity_index,
                    .generation = reply_cap->entity_generation,
                };
                if (step.reply_ring.index >= MAX_RINGS ||
                    m_ring_runtimes[step.reply_ring.index].fast_generation.load(
                        std::memory_order_acquire) != step.reply_ring.generation) {
                    rollback_steps(prepared);
                    return RouteOutcome::Rejected;
                }
                step.is_send = true;
                step.reply_quota = (target_cap->badge != 0u) ? target_cap->quota : sender_quota;
                if (!reserve_async_slot(step.reply_ring)) {
                    rollback_steps(prepared);
                    if (blocked_ring_out != nullptr) {
                        *blocked_ring_out = step.reply_ring;
                    }
                    return RouteOutcome::NoReplyCredit;
                }
                step.has_credit = true;
            }

            step.cqe = ::event_ring::CompletionEntry{
                .kind = step.is_send ? ::event_ring::CompletionKind::RpcRequest
                                     : ::event_ring::CompletionKind::OneWayMessage,
                .mode = sqe.mode,
                .inline_size = sqe.inline_size,
                .status = 0,
                .correlation_id = sqe.correlation_id,
                .sender_badge = target_cap->badge,
                .reply = ours::Uandle::Invalid,
                .ordinal = sqe.ordinal,
                .payload = sqe.payload,
            };
        } else {
            rollback_steps(prepared);
            return RouteOutcome::Rejected;
        }

        // Check destination CQ capacity across all steps targeting `step.dst_ring` in this chain.
        // A reply takes the slot its call set aside, so it needs no room of its own.
        if (!step.is_reply) {
            u32 prior_to_dst = 0;
            for (usize p = 0; p < prepared; ++p) {
                if (!steps[p].is_reply && steps[p].dst_ring == step.dst_ring) {
                    ++prior_to_dst;
                }
            }
            if (ring_unreserved_free(step.dst_ring) <= prior_to_dst) {
                auto const _ = unwind_step(step);
                rollback_steps(prepared);
                return backpressure(step.dst_ring, step, prepared);
            }
        }

        // Mint a local reply handle on `step.dst_ring` if needed.
        if (step.is_send) {
            auto refused = RouteOutcome::Delivered;
            {
                auto &dst_rt = m_ring_runtimes[step.dst_ring.index];
                Guard<sync::SpinLock, IrqSave> const guard{dst_rt.cq_lock};
                u64 const free_replies = ~dst_rt.reply_used_mask;
                if (dst_rt.live_generation != step.dst_ring.generation) {
                    refused = RouteOutcome::Rejected;
                } else if (free_replies == 0u) {
                    refused = RouteOutcome::Backpressured;
                } else {
                    auto const r_slot = static_cast<u32>(std::countr_zero(free_replies));
                    dst_rt.reply_used_mask |= (u64{1} << r_slot);
                    auto const odd_gen = (dst_rt.reply_gens[r_slot] + 1u) & CAP_GENERATION_MASK;
                    dst_rt.reply_gens[r_slot] = odd_gen;
                    dst_rt.reply_entries[r_slot] = LocalReplyEntry{
                        .client_reply_ring = step.reply_ring,
                        .quota = step.reply_quota,
                        .correlation_id = step.cqe.correlation_id,
                    };
                    step.has_minted_reply = true;
                    step.minted_local_slot = r_slot;
                    step.minted_gen = odd_gen;
                    step.cqe.reply = pack_reply_uandle(step.dst_ring.index, r_slot, odd_gen);
                }
            }
            if (refused != RouteOutcome::Delivered) {
                auto const _ = unwind_step(step);
                rollback_steps(prepared);
                if (refused == RouteOutcome::Backpressured) {
                    return backpressure(step.dst_ring, step, prepared);
                }
                return refused;
            }
        }

        // Prepare the delegated payload (`FrameSlice` or `HandleTransfer`) if non-inline.
        if (sqe.mode != ::event_ring::PayloadMode::Inline) {
            auto dst_domain = unpack_domain_token(
                m_ring_runtimes[step.dst_ring.index].packed_consumer_domain.load(
                    std::memory_order_acquire));
            bool domain_ok = true;
            {
                Guard guard{m_lock};
                if (auto const meta = m_rings.column<RingMeta>(step.dst_ring); !meta.has_value()) {
                    domain_ok = false;
                } else if (!m_domains.column<DomainMeta>(dst_domain).has_value()) {
                    dst_domain = (*meta)->owner;
                }
            }
            if (domain_ok) {
                domain_ok = prepare_delegated_payload(sender_domain, sender_space, dst_domain, sqe,
                                                      step.cqe, step.cleanup);
            }
            if (!domain_ok) {
                if (!unwind_step(step)) {
                    *answered_out |= 1u << prepared;
                }
                rollback_steps(prepared);
                return RouteOutcome::Rejected;
            }
        }

        steps[prepared++] = ustl::move(step);
    }

    // Commit phase: push every prepared CQE; if a concurrent sender filled a destination CQ in the
    // narrow window since the check above, roll back any uncommitted steps cleanly if i == 0.
    for (usize i = 0; i < prepared; ++i) {
        auto &step = steps[i];
        if (step.is_reply) {
            if (!claim_reply(source_ring, step.consumed_local_slot, step.consumed_gen, nullptr)) {
                // Closed or swept since it was checked, and answered by whoever did that.
                if (i == 0u) {
                    rollback_steps(prepared);
                    return RouteOutcome::Rejected;
                }
                continue;
            }
            if (push_cqe_to_ring(step.dst_ring, step.cqe, /*use_reserved_async=*/true,
                                 /*consume_reserved_async=*/true) != Status::Ok) {
                release_async_slots(step.dst_ring);
                rollback_delegated_payload(step.cleanup);
            }
            continue;
        }
        auto const st = push_cqe_to_ring(step.dst_ring, step.cqe);
        if (st == Status::Ok) {
            continue;
        }
        if (i == 0u) {
            rollback_steps(prepared);
            if (st == Status::ShouldWait) {
                return backpressure(step.dst_ring, step, prepared);
            }
            return RouteOutcome::Rejected;
        }
        // Earlier steps are already delivered, so this one is dropped; a call's sender is told.
        LocalReplyEntry call{};
        if (step.has_minted_reply &&
            claim_reply(step.dst_ring, step.minted_local_slot, step.minted_gen, &call)) {
            fail_call(call, st);
        }
        rollback_delegated_payload(step.cleanup);
    }
    return RouteOutcome::Delivered;
}

// =============================================================================
// Main `enter_ring` Entry Point (Lock-Free Hot Path + In-Place Backpressure + Deadlines)
// =============================================================================

auto EventBroker::enter_ring(KoId const domain_koid, ours::Uandle const ring_handle,
                             u32 const max_submit, RingEnterOptions const options,
                             Instant const deadline, u32 *const submitted_out,
                             u32 *const cq_ready_out, u64 *const token_io) -> Status {
    if (!is_cap_uandle(ring_handle)) {
        return Status::BadHandle;
    }
    DomainId domain_id{};
    auto *const sender_space = resolve_domain_fast(domain_koid, token_io, &domain_id);
    if (sender_space == nullptr) {
        return Status::BadHandle;
    }
    auto const resolved =
        sender_space->caps.resolve(cap_uandle_to_slot(ring_handle), ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::EventRing) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(resolved->rights, ecs_cap::Rights::Receive)) {
        return Status::AccessDenied;
    }
    if (has_unknown_enter_options(options) || submitted_out == nullptr || cq_ready_out == nullptr) {
        return Status::InvArgs;
    }

    RingId const ring_id{.index = resolved->entity_index,
                         .generation = resolved->entity_generation};
    if (ring_id.index >= MAX_RINGS) {
        return Status::BadHandle;
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    if (rt.fast_generation.load(std::memory_order_acquire) != ring_id.generation) {
        return Status::BadHandle;
    }

    auto const packed_self_dom = pack_domain_token(domain_id);
    if (rt.packed_consumer_domain.load(std::memory_order_relaxed) != packed_self_dom) {
        rt.packed_consumer_domain.store(packed_self_dom, std::memory_order_release);
    }
    // If any sender was parked in WaitSend waiting for us to drain CQ entries in user space, wake
    // them immediately now that user space has re-entered the kernel.
    if (rt.space_waiters.load(std::memory_order_acquire) > 0u) {
        rt.space_wake_event.signal();
    }

    auto const sender_quota =
        unpack_quota_id(sender_space->packed_root_quota.load(std::memory_order_acquire));
    auto const wait_deadline = to_kernel_deadline(deadline);
    bool const wait_send = !!(options & RingEnterOptions::WaitSend);

    u32 total_delivered = 0;
    u32 remaining_budget = max_submit;
    bool out_of_reply_slots = false;

    RingId blocked_dst{};
    for (;;) {
        blocked_dst = RingId{};
        bool hit_backpressure = false;
        {
            Guard sq_guard{rt.sq_lock};
            if (rt.fast_generation.load(std::memory_order_acquire) != ring_id.generation ||
                rt.sq_base == nullptr || rt.sq_capacity == 0u) {
                return Status::BadHandle;
            }
            ::event_ring::DynamicRingView const sq_dyn{rt.sq_base, rt.sq_capacity};
            auto sq = sq_dyn.sq_view();
            static constexpr u32 SQ_WINDOW = 16;
            alignas(::event_ring::SubmissionEntry)
                std::byte raw_window[(SQ_WINDOW + ::event_ring::MAX_CHAIN_LENGTH) *
                                     sizeof(::event_ring::SubmissionEntry)];
            auto *const snapshot = reinterpret_cast<::event_ring::SubmissionEntry *>(raw_window);

            while (remaining_budget > 0u) {
                auto const avail_res = sq.available();
                if (!avail_res.has_value()) {
                    return Status::BadState;
                }
                if (*avail_res == 0u) {
                    break;
                }
                auto const chunk_budget =
                    remaining_budget < SQ_WINDOW ? remaining_budget : SQ_WINDOW;
                auto const limit = *avail_res < chunk_budget ? *avail_res : chunk_budget;
                auto const peek_cap =
                    chunk_budget + static_cast<u32>(::event_ring::MAX_CHAIN_LENGTH);
                auto const peek_count = *avail_res < peek_cap ? *avail_res : peek_cap;
                for (u32 i = 0; i < peek_count; ++i) {
                    snapshot[i] = sq.peek_at(i);
                }

                u32 cursor = 0;
                while (cursor < limit) {
                    auto const &head_sqe = snapshot[cursor];
                    bool const is_fast_inline =
                        (head_sqe.flags & ::event_ring::SQE_FLAG_CHAIN) == 0u &&
                        head_sqe.mode == ::event_ring::PayloadMode::Inline;

                    if (is_fast_inline) {
                        u32 committed = 0;
                        auto const outcome =
                            commit_fast_inline_run(*sender_space, sender_quota, ring_id,
                                                   std::span<::event_ring::SubmissionEntry const>{
                                                       snapshot + cursor, limit - cursor},
                                                   &committed, &blocked_dst);
                        if (outcome == RouteOutcome::Backpressured) {
                            hit_backpressure = true;
                            break;
                        }
                        if (outcome == RouteOutcome::NoReplyCredit) {
                            out_of_reply_slots = true;
                            break;
                        }
                        if (outcome == RouteOutcome::Rejected) {
                            auto const skipped = committed > 0u ? committed : 1u;
                            if (!fail_refused_sends(*sender_space, ring_id,
                                                    {snapshot + cursor, skipped}, 0u,
                                                    &blocked_dst)) {
                                out_of_reply_slots = true;
                                break;
                            }
                            cursor += skipped;
                            continue;
                        }
                        cursor += committed;
                        total_delivered += committed;
                        continue;
                    }

                    usize chain_len = 0;
                    bool incomplete = false;
                    bool malformed = false;
                    while (true) {
                        if (cursor + static_cast<u32>(chain_len) >= peek_count) {
                            incomplete = (cursor + static_cast<u32>(chain_len) >= *avail_res);
                            malformed = !incomplete;
                            break;
                        }
                        if (chain_len >= ::event_ring::MAX_CHAIN_LENGTH) {
                            malformed = true;
                            break;
                        }
                        auto const &e = snapshot[cursor + chain_len];
                        ++chain_len;
                        if ((e.flags & ::event_ring::SQE_FLAG_CHAIN) == 0u) {
                            break;
                        }
                    }
                    if (incomplete) {
                        break;
                    }
                    if (malformed) {
                        u32 end = cursor;
                        while (end < peek_count) {
                            auto const &skipped = snapshot[end++];
                            if ((skipped.flags & ::event_ring::SQE_FLAG_CHAIN) == 0u) {
                                break;
                            }
                        }
                        if (!fail_refused_sends(*sender_space, ring_id,
                                                {snapshot + cursor, end - cursor}, 0u,
                                                &blocked_dst)) {
                            out_of_reply_slots = true;
                            break;
                        }
                        cursor = end;
                        continue;
                    }
                    if (cursor + static_cast<u32>(chain_len) > limit && cursor > 0u) {
                        break;
                    }

                    u32 answered = 0;
                    auto const outcome =
                        commit_chain_transaction(domain_id, *sender_space, sender_quota, ring_id,
                                                 std::span<::event_ring::SubmissionEntry const>{
                                                     snapshot + cursor, chain_len},
                                                 &blocked_dst, &answered);
                    if (outcome == RouteOutcome::Backpressured) {
                        hit_backpressure = true;
                        break;
                    }
                    if (outcome == RouteOutcome::NoReplyCredit ||
                        (outcome == RouteOutcome::Rejected &&
                         !fail_refused_sends(*sender_space, ring_id, {snapshot + cursor, chain_len},
                                             answered, &blocked_dst))) {
                        out_of_reply_slots = true;
                        break;
                    }
                    cursor += static_cast<u32>(chain_len);
                    if (outcome == RouteOutcome::Delivered) {
                        total_delivered += static_cast<u32>(chain_len);
                    }
                }

                sq.advance_head(cursor);
                if (remaining_budget >= cursor) {
                    remaining_budget -= cursor;
                } else {
                    remaining_budget = 0u;
                }
                if (hit_backpressure || out_of_reply_slots || cursor == 0u) {
                    break;
                }
            }
        }

        if (!hit_backpressure || !wait_send) {
            break;
        }
        if (deadline <= 0 || (deadline != INSTANT_INFINITE &&
                              time::SteadyClock::now().time_since_epoch().count() >= deadline)) {
            *submitted_out = total_delivered;
            *cq_ready_out = 0;
            return Status::TimeOut;
        }
        if (!blocked_dst.alive() || blocked_dst.index >= MAX_RINGS) {
            *submitted_out = total_delivered;
            *cq_ready_out = 0;
            return Status::ShouldWait;
        }

        auto &dst_rt = m_ring_runtimes[blocked_dst.index];
        bool should_sleep = false;
        dst_rt.space_waiters.fetch_add(1u, std::memory_order_acq_rel);
        {
            Guard<sync::SpinLock, IrqSave> const dst_guard{dst_rt.cq_lock};
            if (dst_rt.live_generation != blocked_dst.generation || !dst_rt.view.valid()) {
                dst_rt.space_waiters.fetch_sub(1u, std::memory_order_acq_rel);
                return Status::PeerClosed;
            }
            auto const cap = dst_rt.view.capacity();
            auto const user_head = dst_rt.view.cq_ctrl().head.load(std::memory_order_acquire);
            auto const used = dst_rt.kernel_cq_tail - user_head;
            auto const total_free = used < cap ? (cap - used) : 0u;
            if (total_free <= dst_rt.reserved_async_slots) {
                dst_rt.space_wake_event.unsignal();
                should_sleep = true;
            }
        }
        Status wait_st = Status::Ok;
        if (should_sleep) {
            wait_st = dst_rt.space_wake_event.wait(wait_deadline);
        }
        dst_rt.space_waiters.fetch_sub(1u, std::memory_order_acq_rel);
        if (wait_st != Status::Ok) {
            *submitted_out = total_delivered;
            *cq_ready_out = 0;
            return wait_st;
        }
    }

    // A caller held back for want of a slot on another ring would wait here for a completion that
    // does not free one, so it is not made to wait.
    bool const wait_cq =
        !!(options & RingEnterOptions::Wait) && (!out_of_reply_slots || blocked_dst == ring_id);
    for (;;) {
        {
            Guard<sync::SpinLock, IrqSave> const cq_guard{rt.cq_lock};
            if (rt.live_generation != ring_id.generation || !rt.view.valid()) {
                return Status::Cancelled;
            }
            auto const cap = rt.view.capacity();
            auto &cq_ctrl = rt.view.cq_ctrl();
            if (cq_ctrl.capacity != cap) {
                return Status::BadState;
            }
            auto const user_head = cq_ctrl.head.load(std::memory_order_acquire);
            auto const shared_tail = cq_ctrl.tail.load(std::memory_order_relaxed);
            auto const ready = rt.kernel_cq_tail - user_head;
            if (shared_tail != rt.kernel_cq_tail || ready > cap) {
                return Status::BadState;
            }
            if (ready > 0u || !wait_cq) {
                *submitted_out = total_delivered;
                *cq_ready_out = ready;
                return Status::Ok;
            }
            if (deadline <= 0) {
                *submitted_out = total_delivered;
                *cq_ready_out = 0;
                return Status::TimeOut;
            }
            ++rt.cq_waiters;
            rt.wake_event.unsignal();
        }

        auto const st = rt.wake_event.wait(wait_deadline);
        {
            Guard<sync::SpinLock, IrqSave> const cq_guard{rt.cq_lock};
            if (rt.cq_waiters > 0u) {
                --rt.cq_waiters;
            }
        }
        if (st != Status::Ok) {
            *submitted_out = total_delivered;
            *cq_ready_out = 0;
            return st;
        }
    }
}

auto EventBroker::post_irq(KoId const domain_koid, ours::Uandle const ring_handle,
                           u64 const irq_vector, u64 const timestamp, u64 *const token_io)
    -> Status {
    if (!is_cap_uandle(ring_handle)) {
        return Status::BadHandle;
    }
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const resolved =
        space->caps.resolve(cap_uandle_to_slot(ring_handle), ecs_cap::Rights::Receive);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::EventRing) {
        return Status::BadType;
    }
    RingId const ring_id{.index = resolved->entity_index,
                         .generation = resolved->entity_generation};
    // No slot was set aside for this one, so it takes none of the slots set aside for others.
    return push_cqe_to_ring(ring_id, make_irq_cqe(irq_vector, timestamp));
}

// =============================================================================
// Cold-Path Domain Management, Payload Delegation, and Cascading Sweeps
// =============================================================================

auto EventBroker::reclaim_domain(KoId const domain_koid, u64 sandbox_token) -> void {
    if (domain_koid == 0 || m_live_domains.load(std::memory_order_acquire) == 0u) {
        return;
    }
    DoomedObjects doomed{};
    {
        Guard guard{m_lock};
        auto const domain_id = find_domain_locked(domain_koid, &sandbox_token);
        if (domain_id.is_none()) {
            return;
        }
        auto const meta = m_domains.column<DomainMeta>(*domain_id);
        if (!meta.has_value()) {
            return;
        }
        auto const root_quota = (*meta)->root_quota;
        if ((*meta)->handle_table) {
            doomed.push_table(ustl::move((*meta)->handle_table));
        }
        if (auto *const space = m_domain_spaces[domain_id->index].load(std::memory_order_relaxed);
            space != nullptr) {
            space->live_generation.store(domain_id->generation + 1u, std::memory_order_release);
            space->koid.store(0u, std::memory_order_relaxed);
            space->packed_root_quota.store(0u, std::memory_order_relaxed);
            auto _ = space->caps.drain_all([](ecs_cap::Capability const &) {});
        }
        auto _ = m_quotas.revoke(root_quota);
        sweep_all_locked(doomed);
    }
}

auto EventBroker::find_domain_locked(KoId const domain_koid, u64 *const token_io) const noexcept
    -> ustl::Option<DomainId> {
    if (domain_koid == 0) {
        return ustl::none();
    }
    if (token_io != nullptr && *token_io != 0) {
        auto const fast_id = unpack_domain_token(*token_io);
        if (auto const meta = m_domains.column<DomainMeta>(fast_id);
            meta.has_value() && (*meta)->koid == domain_koid) {
            return ustl::some(fast_id);
        }
    }

    std::array<DomainId, MAX_DOMAINS> live{};
    usize live_count = 0;
    m_domains.for_each_live([&](DomainId const id) { live[live_count++] = id; });
    for (usize i = 0; i < live_count; ++i) {
        if (auto const meta = m_domains.column<DomainMeta>(live[i]);
            meta.has_value() && (*meta)->koid == domain_koid) {
            if (token_io != nullptr) {
                *token_io = pack_domain_token(live[i]);
            }
            return ustl::some(live[i]);
        }
    }
    return ustl::none();
}

auto EventBroker::ensure_domain_locked(KoId const domain_koid, u64 *const token_io,
                                       ustl::Arc<object::HandleTable> explicit_table) noexcept
    -> std::expected<DomainId, Status> {
    if (!explicit_table) {
        if (auto *const cur = object::ProcessDispatcher::current();
            cur != nullptr && cur->koid() == domain_koid) {
            explicit_table = cur->handle_table_arc();
        }
    }
    if (auto const existing = find_domain_locked(domain_koid, token_io); existing.is_some()) {
        if (explicit_table) {
            if (auto const meta = m_domains.column<DomainMeta>(*existing);
                meta.has_value() && !(*meta)->handle_table) {
                (*meta)->handle_table = ustl::move(explicit_table);
            }
        }
        return *existing;
    }
    auto root_quota = m_quotas.create_root(DOMAIN_QUOTA_LIMIT);
    if (!root_quota.has_value()) {
        auto _ = m_quotas.reclaim_inactive();
        root_quota = m_quotas.create_root(DOMAIN_QUOTA_LIMIT);
        if (!root_quota.has_value()) {
            return std::unexpected(to_status(root_quota.error()));
        }
    }
    auto const allocated = m_domains.allocate(m_quotas, *root_quota,
                                              DomainMeta{
                                                  .koid = domain_koid,
                                                  .root_quota = *root_quota,
                                                  .handle_table = ustl::move(explicit_table),
                                              });
    if (!allocated.has_value()) {
        auto _ = m_quotas.revoke(*root_quota);
        auto _ = m_quotas.reclaim_inactive();
        return std::unexpected(to_status(allocated.error()));
    }

    auto *space = m_domain_spaces[allocated->index].load(std::memory_order_relaxed);
    if (space == nullptr) {
        space = new (mm::ALLOC_KERNEL) DomainCapSpace{};
        if (space == nullptr) {
            auto _ = m_domains.destroy(m_quotas, *allocated);
            auto _ = m_quotas.revoke(*root_quota);
            auto _ = m_quotas.reclaim_inactive();
            return std::unexpected(Status::NoMemory);
        }
        space->slot_index = allocated->index;
        m_domain_spaces[allocated->index].store(space, std::memory_order_release);
    }
    auto _ = space->caps.sweep_revoked(m_quotas);
    space->koid.store(domain_koid, std::memory_order_relaxed);
    space->packed_root_quota.store(pack_quota_id(*root_quota), std::memory_order_relaxed);
    space->live_generation.store(allocated->generation, std::memory_order_release);

    m_live_domains.fetch_add(1u, std::memory_order_release);
    if (token_io != nullptr) {
        *token_io = pack_domain_token(*allocated);
    }
    return *allocated;
}

auto EventBroker::derive_session_quota_locked(ecs_cap::QuotaId const parent) noexcept
    -> std::expected<ecs_cap::QuotaId, Status> {
    auto derived = m_quotas.derive(parent, SESSION_QUOTA_LIMIT);
    if (!derived.has_value() && derived.error() == ecs_cap::Err::PoolFull) {
        auto _ = m_quotas.reclaim_inactive();
        derived = m_quotas.derive(parent, SESSION_QUOTA_LIMIT);
    }
    if (!derived.has_value()) {
        return std::unexpected(to_status(derived.error()));
    }
    return *derived;
}

auto EventBroker::is_live_entity_locked(ecs_cap::Capability const &cap) const noexcept -> bool {
    switch (cap.kind) {
        case ecs_cap::PrimitiveKind::EventRing:
            return m_rings
                .column<RingMeta>(
                    RingId{.index = cap.entity_index, .generation = cap.entity_generation})
                .has_value();
        case ecs_cap::PrimitiveKind::Endpoint:
            return m_endpoints
                .column<EndpointMeta>(
                    EndpointId{.index = cap.entity_index, .generation = cap.entity_generation})
                .has_value();
        case ecs_cap::PrimitiveKind::FrameObject:
            return m_frames
                .column<FrameMeta>(
                    FrameId{.index = cap.entity_index, .generation = cap.entity_generation})
                .has_value();
        case ecs_cap::PrimitiveKind::HwToken:
            return m_hw_tokens
                .column<HwTokenMeta>(
                    HwTokenId{.index = cap.entity_index, .generation = cap.entity_generation})
                .has_value();
        case ecs_cap::PrimitiveKind::TimerToken:
            return m_timers
                .column<TimerMeta>(
                    TimerId{.index = cap.entity_index, .generation = cap.entity_generation})
                .has_value();
        case ecs_cap::PrimitiveKind::SignalToken:
            return m_signals
                .column<SignalMeta>(
                    SignalId{.index = cap.entity_index, .generation = cap.entity_generation})
                .has_value();
        default:
            return false;
    }
}

auto EventBroker::rollback_delegated_payload(DelegatedCapCleanup &cleanup) noexcept -> void {
    if (cleanup.obj_count > 0u && cleanup.dst_table) {
        for (u8 i = 0; i < cleanup.obj_count; ++i) {
            if (cleanup.dst_obj_handles[i] != ours::Uandle::Invalid) {
                // close(), not remove(): a handle revoked in between still goes back.
                auto removed = cleanup.dst_table->close(cleanup.dst_obj_handles[i]);
                if (cleanup.was_move && cleanup.src_table) {
                    if (cleanup.moved_orig_objs[i]) {
                        auto _ = cleanup.src_table->add(ustl::move(cleanup.moved_orig_objs[i]));
                    } else if (removed) {
                        auto _ = cleanup.src_table->add(ustl::move(removed));
                    }
                }
            } else if (cleanup.was_move && cleanup.src_table && cleanup.moved_orig_objs[i]) {
                auto _ = cleanup.src_table->add(ustl::move(cleanup.moved_orig_objs[i]));
            }
        }
        cleanup.obj_count = 0u;
    }

    if (cleanup.cap_count == 0u && !cleanup.minted_quota.alive()) {
        return;
    }

    DoomedObjects doomed{};
    Guard guard{m_lock};
    auto *const dst_space =
        cleanup.dst_domain.index < MAX_DOMAINS
            ? m_domain_spaces[cleanup.dst_domain.index].load(std::memory_order_relaxed)
            : nullptr;
    auto *const src_space =
        cleanup.src_domain.index < MAX_DOMAINS
            ? m_domain_spaces[cleanup.src_domain.index].load(std::memory_order_relaxed)
            : nullptr;

    for (u8 i = 0; i < cleanup.cap_count; ++i) {
        if (cleanup.installed_slots[i].alive() && dst_space != nullptr) {
            auto _ = dst_space->caps.remove(cleanup.installed_slots[i]);
        }
        if (cleanup.has_retained_manage[i]) {
            release_manage_ref_locked(cleanup.retained_manage_caps[i], /*force_destroy=*/false,
                                      doomed);
        }
        if (cleanup.was_move && cleanup.moved_caps[i].kind != ecs_cap::PrimitiveKind::None) {
            if (src_space != nullptr) {
                auto _ = src_space->caps.insert_reclaiming(cleanup.moved_caps[i], m_quotas);
            } else if (ecs_cap::has_all(cleanup.moved_caps[i].rights, ecs_cap::Rights::Manage)) {
                release_manage_ref_locked(cleanup.moved_caps[i], /*force_destroy=*/false, doomed);
            }
        }
    }
    if (cleanup.minted_quota.alive()) {
        auto _ = m_quotas.revoke(cleanup.minted_quota);
        auto _ = m_quotas.reclaim_inactive();
    }
    cleanup.cap_count = 0u;
    cleanup.minted_quota = {};
}

auto EventBroker::prepare_delegated_payload(DomainId const sender_domain,
                                            DomainCapSpace &sender_space, DomainId const dst_domain,
                                            ::event_ring::SubmissionEntry const &sqe,
                                            ::event_ring::CompletionEntry &cqe,
                                            DelegatedCapCleanup &cleanup) noexcept -> bool {
    if (sqe.mode == ::event_ring::PayloadMode::Inline) {
        return true;
    }

    if (sqe.mode == ::event_ring::PayloadMode::FrameSlice) {
        auto const slice = sqe.read_frame_slice();
        if (!slice.has_value() || !is_cap_uandle(slice->frame)) {
            return false;
        }
        Guard guard{m_lock};
        auto *const dst_space = resolve_domain_by_id_fast(dst_domain);
        if (dst_space == nullptr) {
            return false;
        }
        auto const required = (sender_domain == dst_domain)
                                  ? ecs_cap::Rights::Read
                                  : (ecs_cap::Rights::Read | ecs_cap::Rights::Grant);
        auto const src_frame =
            sender_space.caps.resolve(cap_uandle_to_slot(slice->frame), required);
        if (!src_frame.has_value() || src_frame->kind != ecs_cap::PrimitiveKind::FrameObject ||
            !m_quotas.is_active(src_frame->quota)) {
            return false;
        }
        FrameId const frame_id{
            .index = src_frame->entity_index,
            .generation = src_frame->entity_generation,
        };
        auto const frame_meta = m_frames.column<FrameMeta>(frame_id);
        if (!frame_meta.has_value() || slice->length > (*frame_meta)->size_bytes ||
            slice->offset > (*frame_meta)->size_bytes - slice->length) {
            return false;
        }
        auto ro_frame = src_frame->attenuate(ecs_cap::Rights::Read, /*new_badge=*/0);
        if (!ro_frame.has_value()) {
            return false;
        }
        auto const installed = dst_space->caps.insert_reclaiming(*ro_frame, m_quotas);
        if (!installed.has_value()) {
            return false;
        }
        cleanup = DelegatedCapCleanup{
            .src_domain = sender_domain,
            .dst_domain = dst_domain,
            .cap_count = 1,
            .was_move = false,
            .installed_slots = {*installed},
        };
        ::event_ring::FrameSliceDesc delivered = *slice;
        delivered.frame = slot_to_cap_uandle(*installed);
        std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
        return true;
    }

    if (sqe.mode != ::event_ring::PayloadMode::HandleTransfer) {
        return false;
    }

    auto const xfer = sqe.read_handle_transfer();
    constexpr u8 KNOWN_XFER_FLAGS =
        ::event_ring::HANDLE_XFER_MINT_BADGE | ::event_ring::HANDLE_XFER_FRAME_SLICE;
    if (!xfer.has_value() || xfer->count == 0u || xfer->count > ::event_ring::HANDLE_XFER_MAX ||
        (xfer->flags & ~KNOWN_XFER_FLAGS) != 0u ||
        (xfer->op != ::event_ring::HandleTransferOp::Move &&
         xfer->op != ::event_ring::HandleTransferOp::Duplicate)) {
        return false;
    }

    bool const is_move = (xfer->op == ::event_ring::HandleTransferOp::Move);
    bool const mint_badge = (xfer->flags & ::event_ring::HANDLE_XFER_MINT_BADGE) != 0u;
    bool const frame_slice = (xfer->flags & ::event_ring::HANDLE_XFER_FRAME_SLICE) != 0u;
    if (mint_badge && (is_move || frame_slice || xfer->count != 1u || xfer->aux_badge == 0u)) {
        return false;
    }
    if (frame_slice && xfer->count != 1u) {
        return false;
    }

    bool has_any_obj = false;
    bool has_any_cap = false;
    for (u8 i = 0; i < xfer->count; ++i) {
        auto const h = xfer->handles[i];
        if (h == ours::Uandle::Invalid || is_reply_uandle(h)) {
            return false;
        }
        if (is_cap_uandle(h)) {
            has_any_cap = true;
        } else {
            if (mint_badge || frame_slice) {
                return false;
            }
            has_any_obj = true;
        }
    }

    ustl::Arc<object::HandleTable> src_table{};
    ustl::Arc<object::HandleTable> dst_table{};
    if (has_any_obj) {
        {
            Guard guard{m_lock};
            auto const src_meta = m_domains.column<DomainMeta>(sender_domain);
            auto const dst_meta = m_domains.column<DomainMeta>(dst_domain);
            if (!src_meta.has_value() || !dst_meta.has_value()) {
                return false;
            }
            src_table = (*src_meta)->handle_table;
            dst_table = (*dst_meta)->handle_table;
        }
        if (!src_table) {
            if (auto *const cur = object::ProcessDispatcher::current(); cur != nullptr) {
                src_table = cur->handle_table_arc();
            }
        }
        if (!src_table || !dst_table) {
            return false;
        }
    }

    cleanup = DelegatedCapCleanup{
        .src_domain = sender_domain,
        .dst_domain = dst_domain,
        .cap_count = 0,
        .was_move = is_move,
        .src_table = src_table,
        .dst_table = dst_table,
        .obj_count = 0,
    };
    ::event_ring::HandleTransferDesc delivered = *xfer;

    std::array<ustl::Box<object::Handle>, ::event_ring::HANDLE_XFER_MAX> staged_objs{};
    if (has_any_obj) {
        auto const req_rights = xfer->rights_mask;
        for (u8 i = 0; i < xfer->count; ++i) {
            auto const src_h = xfer->handles[i];
            if (is_cap_uandle(src_h)) {
                continue;
            }
            ustl::Arc<object::Dispatcher> disp{};
            Rights held_rights = Rights::None;
            if (src_table->get_untyped(src_h, &disp, &held_rights) != Status::Ok ||
                (disp->type() == ObjectType::Channel || disp->type() == ObjectType::Port ||
                 disp->type() == ObjectType::Interrupt)) {
                rollback_delegated_payload(cleanup);
                return false;
            }
            if (is_move) {
                if (!(held_rights & Rights::Transfer) ||
                    (req_rights != Rights::SameRights &&
                     (std::to_underlying(req_rights) & ~std::to_underlying(held_rights)) != 0u)) {
                    rollback_delegated_payload(cleanup);
                    return false;
                }
                auto removed = src_table->remove(src_h);
                if (!removed) {
                    rollback_delegated_payload(cleanup);
                    return false;
                }
                if (req_rights != Rights::SameRights && req_rights != held_rights) {
                    auto narrowed = object::Handle::clone(removed.as_ptr_mut(), req_rights);
                    if (!narrowed) {
                        auto _ = src_table->add(ustl::move(removed));
                        rollback_delegated_payload(cleanup);
                        return false;
                    }
                    cleanup.moved_orig_objs[i] = ustl::move(removed);
                    staged_objs[i] = ustl::move(narrowed);
                } else {
                    staged_objs[i] = ustl::move(removed);
                }
                cleanup.obj_count = i + 1u;
            } else {
                ustl::Box<object::Handle> dup{};
                if (src_table->duplicate(src_h, req_rights, &dup) != Status::Ok) {
                    rollback_delegated_payload(cleanup);
                    return false;
                }
                staged_objs[i] = ustl::move(dup);
            }
        }
    }

    if (has_any_cap) {
        if (has_unknown_cap_user_rights(xfer->rights_mask)) {
            for (u8 i = 0; i < xfer->count; ++i) {
                if (is_move && staged_objs[i] && !cleanup.moved_orig_objs[i]) {
                    cleanup.moved_orig_objs[i] = ustl::move(staged_objs[i]);
                }
            }
            rollback_delegated_payload(cleanup);
            return false;
        }

        bool caps_ok = true;
        {
            Guard guard{m_lock};
            auto *const dst_space = resolve_domain_by_id_fast(dst_domain);
            if (dst_space == nullptr) {
                caps_ok = false;
            }

            for (u8 i = 0; caps_ok && i < xfer->count; ++i) {
                auto const src_h = xfer->handles[i];
                if (!is_cap_uandle(src_h)) {
                    continue;
                }
                auto const src_slot = cap_uandle_to_slot(src_h);
                auto required =
                    (sender_domain == dst_domain) ? ecs_cap::Rights::None : ecs_cap::Rights::Grant;
                if (!is_move && !mint_badge) {
                    required = required | ecs_cap::Rights::Duplicate;
                }
                auto const src_cap = sender_space.caps.resolve(src_slot, required);
                if (!src_cap.has_value() || !m_quotas.is_active(src_cap->quota) ||
                    !is_live_entity_locked(*src_cap)) {
                    caps_ok = false;
                    break;
                }
                if (frame_slice && (src_cap->kind != ecs_cap::PrimitiveKind::FrameObject ||
                                    !ecs_cap::has_all(src_cap->rights, ecs_cap::Rights::Read))) {
                    caps_ok = false;
                    break;
                }
                if (!mint_badge && xfer->rights_mask != Rights::SameRights) {
                    auto const held = ecs_to_user_rights(src_cap->rights);
                    if ((std::to_underlying(xfer->rights_mask) & ~std::to_underlying(held)) != 0u) {
                        caps_ok = false;
                        break;
                    }
                }
                auto const ecs_mask = user_rights_to_ecs_for_kind(src_cap->kind, xfer->rights_mask);
                auto const new_badge = mint_badge ? xfer->aux_badge : u64{0};
                auto derived = src_cap->attenuate(ecs_mask, new_badge);
                if (!derived.has_value()) {
                    caps_ok = false;
                    break;
                }

                if (is_move) {
                    auto const removed = sender_space.caps.remove(src_slot);
                    if (!removed.has_value()) {
                        caps_ok = false;
                        break;
                    }
                    cleanup.moved_caps[i] = *removed;
                    cleanup.cap_count = i + 1u;
                    if (removed->badge == 0u &&
                        ecs_cap::has_all(removed->rights, ecs_cap::Rights::Manage) &&
                        !ecs_cap::has_all(derived->rights, ecs_cap::Rights::Manage)) {
                        caps_ok = false;
                        break;
                    }
                } else {
                    if (new_badge != 0u) {
                        auto const session_q = derive_session_quota_locked(src_cap->quota);
                        if (!session_q.has_value()) {
                            caps_ok = false;
                            break;
                        }
                        cleanup.minted_quota = *session_q;
                        derived->quota = *session_q;
                    }
                    if (derived->badge == 0u &&
                        ecs_cap::has_all(derived->rights, ecs_cap::Rights::Manage)) {
                        if (!retain_manage_ref_locked(*derived)) {
                            caps_ok = false;
                            break;
                        }
                        cleanup.retained_manage_caps[i] = *derived;
                        cleanup.has_retained_manage[i] = true;
                        cleanup.cap_count = i + 1u;
                    }
                }

                auto const installed = dst_space->caps.insert_reclaiming(*derived, m_quotas);
                if (!installed.has_value()) {
                    caps_ok = false;
                    break;
                }
                cleanup.installed_slots[i] = *installed;
                cleanup.cap_count = i + 1u;
                if (derived->kind == ecs_cap::PrimitiveKind::EventRing &&
                    ecs_cap::has_all(derived->rights, ecs_cap::Rights::Receive)) {
                    m_ring_runtimes[derived->entity_index].packed_consumer_domain.store(
                        pack_domain_token(dst_domain), std::memory_order_release);
                }
                delivered.handles[i] = slot_to_cap_uandle(*installed);
                if (xfer->count == 1u) {
                    delivered.rights_mask = ecs_to_user_rights(derived->rights);
                }
            }
        }

        if (!caps_ok) {
            for (u8 i = 0; i < xfer->count; ++i) {
                if (is_move && staged_objs[i] && !cleanup.moved_orig_objs[i]) {
                    cleanup.moved_orig_objs[i] = ustl::move(staged_objs[i]);
                }
            }
            rollback_delegated_payload(cleanup);
            return false;
        }
    }

    if (has_any_obj) {
        for (u8 i = 0; i < xfer->count; ++i) {
            if (!is_cap_uandle(xfer->handles[i]) && staged_objs[i]) {
                auto const final_rights = staged_objs[i]->rights();
                auto const new_h = dst_table->add(ustl::move(staged_objs[i]));
                cleanup.dst_obj_handles[i] = new_h;
                cleanup.obj_count = i + 1u;
                delivered.handles[i] = new_h;
                if (xfer->count == 1u) {
                    delivered.rights_mask = final_rights;
                }
            }
        }
    }

    std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
    return true;
}

auto EventBroker::detach_ring_from_endpoints_locked(RingId const dead_ring) noexcept -> void {
    auto const dead_packed = pack_ring_id(dead_ring);
    for (u32 e = 0; e < MAX_ENDPOINTS; ++e) {
        auto &ep = m_endpoint_runtimes[e];
        if (ep.live_generation.load(std::memory_order_relaxed) == 0u) {
            continue;
        }
        u32 count = ep.worker_count.load(std::memory_order_relaxed);
        for (u32 i = 0; i < count;) {
            if (ep.packed_workers[i].load(std::memory_order_relaxed) == dead_packed) {
                for (u32 j = i + 1u; j < count; ++j) {
                    ep.packed_workers[j - 1u].store(
                        ep.packed_workers[j].load(std::memory_order_relaxed),
                        std::memory_order_release);
                }
                ep.packed_workers[count - 1u].store(0u, std::memory_order_release);
                --count;
                ep.worker_count.store(count, std::memory_order_release);
            } else {
                ++i;
            }
        }
    }
}

auto EventBroker::unbind_actors_for_ring_locked(RingId const dead_ring) noexcept -> void {
    for (u32 i = 0; i < MAX_HW_TOKENS; ++i) {
        auto &hw = m_hw_runtimes[i];
        VIrqNum mask_virq = VIrqNum::Invalid;
        {
            Guard<sync::SpinLock, IrqSave> const guard{hw.lock};
            if (hw.live_generation != 0 && hw.bound_ring == dead_ring) {
                if (!hw.is_virtual && hw.attached_physical) {
                    mask_virq = hw.virq;
                }
                hw.bound_ring = {};
                hw.vector_badge = 0;
                hw.credit_reserved = false;
                hw.in_flight = false;
                hw.pending_coalesced = false;
            }
        }
        if (mask_virq != VIrqNum::Invalid) {
            auto _ = irq::mask(mask_virq);
        }
    }
    for (u32 i = 0; i < MAX_TIMERS; ++i) {
        auto &tm = m_timer_runtimes[i];
        if (tm.fast_generation.load(std::memory_order_acquire) == 0u) {
            continue;
        }
        Guard op_guard{tm.op_lock};
        bool matched = false;
        {
            Guard<sync::SpinLock, IrqSave> const guard{tm.state_lock};
            matched = (tm.bound_ring == dead_ring);
        }
        if (matched) {
            auto _ = tm.timer.cancel();
            Guard<sync::SpinLock, IrqSave> const guard{tm.state_lock};
            tm.bound_ring = {};
            tm.credit_reserved = false;
        }
    }
    for (u32 i = 0; i < MAX_SIGNALS; ++i) {
        auto &sig = m_signal_runtimes[i];
        if (sig.fast_generation.load(std::memory_order_acquire) == 0u) {
            continue;
        }
        Guard op_guard{sig.op_lock};
        bool matched = false;
        {
            Guard<sync::SpinLock, IrqSave> const guard{sig.state_lock};
            matched = (sig.bound_ring == dead_ring);
        }
        if (matched) {
            if (sig.attached && sig.watched) {
                auto _ = sig.watched->detach_observer(&sig, nullptr);
                sig.attached = false;
            }
            Guard<sync::SpinLock, IrqSave> const guard{sig.state_lock};
            sig.bound_ring = {};
            sig.credit_reserved = false;
        }
    }
}

auto EventBroker::drop_replies_for_ring_locked(RingId const dead_ring) noexcept -> void {
    for (u32 r = 0; r < MAX_RINGS; ++r) {
        auto &rt = m_ring_runtimes[r];
        if (rt.fast_generation.load(std::memory_order_acquire) == 0u) {
            continue;
        }
        Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
        u64 bits = rt.reply_used_mask;
        while (bits != 0u) {
            auto const s = static_cast<u32>(std::countr_zero(bits));
            bits &= (bits - 1u);
            if (rt.reply_entries[s].client_reply_ring == dead_ring) {
                rt.reply_used_mask &= ~(u64{1} << s);
                rt.reply_gens[s] = (rt.reply_gens[s] + 1u) & CAP_GENERATION_MASK;
            }
        }
    }
}

auto EventBroker::sweep_all_locked(DoomedObjects &doomed) noexcept -> void {
    for (u32 d = 0; d < MAX_DOMAINS; ++d) {
        if (auto *const space = m_domain_spaces[d].load(std::memory_order_relaxed);
            space != nullptr) {
            auto _ = space->caps.sweep_revoked(m_quotas);
        }
    }

    fail_revoked_replies_locked();

    auto &scratch = m_sweep_scratch;

    usize nr_hw = 0;
    auto _ = m_hw_tokens.sweep_revoked(m_quotas, [&](u32 const idx) { scratch.hw[nr_hw++] = idx; });
    for (usize i = 0; i < nr_hw; ++i) {
        teardown_hw_token_runtime(scratch.hw[i]);
    }

    usize nr_tm = 0;
    auto _ = m_timers.sweep_revoked(m_quotas, [&](u32 const idx) { scratch.tm[nr_tm++] = idx; });
    for (usize i = 0; i < nr_tm; ++i) {
        teardown_timer_runtime(scratch.tm[i]);
    }

    usize nr_sig = 0;
    auto _ = m_signals.sweep_revoked(m_quotas, [&](u32 const idx) { scratch.sig[nr_sig++] = idx; });
    for (usize i = 0; i < nr_sig; ++i) {
        teardown_signal_runtime(scratch.sig[i], doomed);
    }

    usize nr_ep = 0;
    auto _ = m_endpoints.sweep_revoked(m_quotas, [&](u32 const idx) { scratch.ep[nr_ep++] = idx; });
    for (usize i = 0; i < nr_ep; ++i) {
        teardown_endpoint_runtime(scratch.ep[i]);
    }

    usize nr_rings = 0;
    auto _ =
        m_rings.sweep_revoked(m_quotas, [&](u32 const idx) { scratch.rings[nr_rings++] = idx; });
    for (usize i = 0; i < nr_rings; ++i) {
        auto const idx = scratch.rings[i];
        for (u32 e = 0; e < MAX_ENDPOINTS; ++e) {
            auto &ep = m_endpoint_runtimes[e];
            u32 count = ep.worker_count.load(std::memory_order_relaxed);
            for (u32 w = 0; w < count;) {
                if (unpack_ring_id(ep.packed_workers[w].load(std::memory_order_relaxed)).index ==
                    idx) {
                    for (u32 j = w + 1u; j < count; ++j) {
                        ep.packed_workers[j - 1u].store(
                            ep.packed_workers[j].load(std::memory_order_relaxed),
                            std::memory_order_release);
                    }
                    ep.packed_workers[count - 1u].store(0u, std::memory_order_release);
                    --count;
                    ep.worker_count.store(count, std::memory_order_release);
                } else {
                    ++w;
                }
            }
        }
        teardown_ring_runtime(idx);
        for (u32 h = 0; h < MAX_HW_TOKENS; ++h) {
            auto &hw = m_hw_runtimes[h];
            VIrqNum mask_virq = VIrqNum::Invalid;
            {
                Guard<sync::SpinLock, IrqSave> const hw_guard{hw.lock};
                if (hw.live_generation != 0 && hw.bound_ring.alive() &&
                    hw.bound_ring.index == idx) {
                    if (!hw.is_virtual && hw.attached_physical) {
                        mask_virq = hw.virq;
                    }
                    hw.bound_ring = {};
                    hw.credit_reserved = false;
                    hw.in_flight = false;
                    hw.pending_coalesced = false;
                }
            }
            if (mask_virq != VIrqNum::Invalid) {
                auto _ = irq::mask(mask_virq);
            }
        }
        if (m_ring_vmos[idx]) {
            doomed.push_vmo(std::move(m_ring_vmos[idx]));
        }
    }

    usize nr_frames = 0;
    auto _ =
        m_frames.sweep_revoked(m_quotas, [&](u32 const idx) { scratch.frames[nr_frames++] = idx; });
    for (usize i = 0; i < nr_frames; ++i) {
        auto const idx = scratch.frames[i];
        if (m_frame_vmos[idx]) {
            doomed.push_vmo(std::move(m_frame_vmos[idx]));
        }
    }

    usize nr_live_doms = 0;
    m_domains.for_each_live([&](DomainId const id) { scratch.doms[nr_live_doms++] = id; });
    for (usize i = 0; i < nr_live_doms; ++i) {
        if (auto const meta = m_domains.column<DomainMeta>(scratch.doms[i]);
            meta.has_value() && !m_quotas.is_active((*meta)->root_quota) && (*meta)->handle_table) {
            doomed.push_table(ustl::move((*meta)->handle_table));
        }
    }

    u32 reclaimed_domains = 0;
    auto _ = m_domains.sweep_revoked(m_quotas, [&](u32 const idx) {
        if (auto *const space = m_domain_spaces[idx].load(std::memory_order_relaxed);
            space != nullptr) {
            auto const cur = space->live_generation.load(std::memory_order_relaxed);
            if ((cur & 1u) != 0u) {
                space->live_generation.store(cur + 1u, std::memory_order_release);
            }
            space->koid.store(0u, std::memory_order_relaxed);
            space->packed_root_quota.store(0u, std::memory_order_relaxed);
        }
        ++reclaimed_domains;
    });
    if (reclaimed_domains > 0u) {
        m_live_domains.fetch_sub(reclaimed_domains, std::memory_order_release);
    }
    auto _ = m_quotas.reclaim_inactive();
}

// =============================================================================
// Capability Transfer and HandleTransfer
// =============================================================================

auto EventBroker::extract_cap_for_transfer(KoId const domain_koid, ours::Uandle const handle,
                                           ecs_cap::Capability *const out_cap,
                                           bool *const out_had_grant, u64 *const token_io)
    -> Status {
    if (!is_cap_uandle(handle)) {
        return Status::BadHandle;
    }
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const removed = space->caps.remove(cap_uandle_to_slot(handle));
    if (!removed.has_value()) {
        return to_status(removed.error());
    }
    if (!m_quotas.is_active(removed->quota)) {
        return Status::BadHandle;
    }
    *out_had_grant = ecs_cap::has_all(removed->rights, ecs_cap::Rights::Grant);
    *out_cap = *removed;
    return Status::Ok;
}

auto EventBroker::install_extracted_cap(KoId const dst_domain_koid,
                                        ustl::Arc<object::HandleTable> dst_table,
                                        ecs_cap::Capability const &cap, ours::Uandle *const out,
                                        u64 *const dst_token_io) -> Status {
    auto *dst_space = resolve_domain_fast(dst_domain_koid, dst_token_io);
    if (dst_space == nullptr) {
        Guard guard{m_lock};
        auto const dom = ensure_domain_locked(dst_domain_koid, dst_token_io, ustl::move(dst_table));
        if (!dom.has_value()) {
            return dom.error();
        }
        dst_space = m_domain_spaces[dom->index].load(std::memory_order_relaxed);
    }
    if (dst_space == nullptr) {
        return Status::InternalError;
    }

    auto const slot = dst_space->caps.insert_reclaiming(cap, m_quotas);
    if (!slot.has_value()) {
        return to_status(slot.error());
    }
    *out = slot_to_cap_uandle(*slot);
    return Status::Ok;
}

auto EventBroker::release_extracted_cap(ecs_cap::Capability const &cap) noexcept -> void {
    if (cap.badge != 0u || !ecs_cap::has_all(cap.rights, ecs_cap::Rights::Manage)) {
        return;
    }
    DoomedObjects doomed{};
    Guard guard{m_lock};
    release_manage_ref_locked(cap, /*force_destroy=*/false, doomed);
}

} // namespace ours::event_ring_k
