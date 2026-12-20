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

#include <event_ring_k/engine.hpp>
#include <gktl/init_hook.hpp>
#include <heap/new.hpp>
#include <ustl/lazy_init.hpp>

namespace ours::event_ring_k {
namespace {
    constexpr u32 VALID_CAP_RIGHTS_MASK =
        std::to_underlying(CapRights::Read) | std::to_underlying(CapRights::Write) |
        std::to_underlying(CapRights::Execute) | std::to_underlying(CapRights::Send) |
        std::to_underlying(CapRights::Receive) | std::to_underlying(CapRights::Grant) |
        std::to_underlying(CapRights::Mint) | std::to_underlying(CapRights::Manage);

    constexpr u32 IMPORTED_RING_MAX_RIGHTS =
        std::to_underlying(CapRights::Receive) | std::to_underlying(CapRights::Send) |
        std::to_underlying(CapRights::Mint) | std::to_underlying(CapRights::Grant);

    constexpr u32 HW_TOKEN_MAX_RIGHTS =
        std::to_underlying(CapRights::Receive) | std::to_underlying(CapRights::Send) |
        std::to_underlying(CapRights::Grant) | std::to_underlying(CapRights::Manage);

    constexpr u32 ASYNC_TOKEN_MAX_RIGHTS = std::to_underlying(CapRights::Receive) |
                                           std::to_underlying(CapRights::Grant) |
                                           std::to_underlying(CapRights::Manage);

    constexpr u32 VALID_RING_ENTER_OPTIONS =
        std::to_underlying(RingEnterOptions::Wait) | std::to_underlying(RingEnterOptions::WaitSend);

    [[nodiscard]]
    constexpr auto has_unknown_rights_bits(CapRights const rights) noexcept -> bool {
        return (std::to_underlying(rights) & ~VALID_CAP_RIGHTS_MASK) != 0u;
    }

    [[nodiscard]]
    constexpr auto has_unknown_enter_options(RingEnterOptions const options) noexcept -> bool {
        return (std::to_underlying(options) & ~VALID_RING_ENTER_OPTIONS) != 0u;
    }

    [[nodiscard]]
    constexpr auto to_ecs_rights(CapRights const rights) noexcept -> ecs_cap::Rights {
        return static_cast<ecs_cap::Rights>(
            static_cast<u16>(std::to_underlying(rights) & VALID_CAP_RIGHTS_MASK));
    }

    [[nodiscard]]
    constexpr auto to_public_rights(ecs_cap::Rights const rights) noexcept -> CapRights {
        return static_cast<CapRights>(static_cast<u32>(std::to_underlying(rights)));
    }

    [[nodiscard]]
    constexpr auto to_kernel_deadline(Instant const deadline) noexcept -> time::Deadline {
        if (deadline == INSTANT_INFINITE) {
            return time::Deadline::infinite();
        }
        return time::Deadline::at(TimePoint<>(Nanoseconds(deadline)));
    }

    [[nodiscard]]
    constexpr auto max_frame_rights_for_handle(Rights const handle_rights) noexcept -> u32 {
        u32 mask = std::to_underlying(CapRights::Grant) | std::to_underlying(CapRights::Manage);
        if (!!(handle_rights & Rights::Read)) {
            mask |= std::to_underlying(CapRights::Read);
        }
        if (!!(handle_rights & Rights::Write)) {
            mask |= std::to_underlying(CapRights::Write);
        }
        if (!!(handle_rights & Rights::Execute)) {
            mask |= std::to_underlying(CapRights::Execute);
        }
        return mask;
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
            .reply_token = {},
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
            .reply_token = {},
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
            .reply_token = {},
            .ordinal = 0,
        };
        std::memcpy(cqe.payload.data(), &payload, sizeof(payload));
        return cqe;
    }

    ustl::LazyInit<KernelRingEngine> GLOBAL_ENGINE;

    auto on_process_dead_teardown(KoId const process_koid, u64 const sandbox_token) noexcept
        -> void {
        GLOBAL_ENGINE->reclaim_domain(process_koid, sandbox_token);
    }

    auto init_event_ring_engine() -> void {
        GLOBAL_ENGINE.init();
        object::ProcessDispatcher::set_sandbox_teardown_hook(&on_process_dead_teardown);
    }
} // namespace

GKTL_INIT_HOOK(EVENT_RING_ENGINE, init_event_ring_engine, gktl::InitLevel::Threading);

auto KernelRingEngine::global() noexcept -> KernelRingEngine & {
    return *GLOBAL_ENGINE;
}

// =============================================================================
// Lock-Free Domain Lookup & Async Credit Conservation
// =============================================================================

auto KernelRingEngine::resolve_domain_fast(KoId const domain_koid, u64 *const token_io,
                                           DomainId *const id_out) const noexcept
    -> DomainCapSpace * {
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

auto KernelRingEngine::resolve_domain_by_id_fast(DomainId const id) const noexcept
    -> DomainCapSpace * {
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

auto KernelRingEngine::reserve_async_slot(RingId const ring_id) noexcept -> bool {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return false;
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
    if (rt.live_generation != ring_id.generation || !rt.view.valid()) {
        return false;
    }
    auto const cap = rt.view.capacity();
    auto const user_head = rt.view.cq_ctrl().head.load(std::memory_order_acquire);
    auto const used = rt.kernel_cq_tail - user_head;
    if (used > cap || rt.reserved_async_slots + 1u >= cap ||
        (cap - used) <= rt.reserved_async_slots) {
        return false;
    }
    ++rt.reserved_async_slots;
    return true;
}

auto KernelRingEngine::release_async_slot(RingId const ring_id) noexcept -> void {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return;
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    bool wake_senders = false;
    {
        Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
        if (rt.live_generation == ring_id.generation && rt.reserved_async_slots > 0u) {
            --rt.reserved_async_slots;
            wake_senders = rt.space_waiters.load(std::memory_order_acquire) > 0u;
        }
    }
    if (wake_senders) {
        rt.space_wake_event.signal();
    }
}

auto KernelRingEngine::ring_unreserved_free(RingId const ring_id) const noexcept -> u32 {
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

auto KernelRingEngine::push_cqe_to_ring(RingId const ring_id,
                                        ::event_ring::CompletionEntry const &cqe,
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

auto KernelRingEngine::deliver_hw_irq_locked(HwTokenRuntime &hw, u64 const timestamp) noexcept
    -> void {
    if (!hw.bound_ring.alive() || hw.in_flight) {
        if (!hw.pending_coalesced) {
            hw.pending_coalesced = true;
            hw.pending_timestamp = timestamp;
        }
        return;
    }

    auto const cqe = make_irq_cqe(hw.vector_badge, timestamp);
    if (hw.engine != nullptr &&
        hw.engine->push_cqe_to_ring(hw.bound_ring, cqe, /*use_reserved_async=*/true,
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

auto KernelRingEngine::on_hw_interrupt(VIrqNum const /*id*/, void *const context)
    -> irq::IrqReturn {
    auto &hw = *static_cast<HwTokenRuntime *>(context);
    Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{hw.lock};
    if (hw.live_generation == 0 || hw.line_revoked || !hw.bound_ring.alive()) {
        return irq::IrqReturn::WakeThread;
    }
    auto const now = static_cast<u64>(time::SteadyClock::now().time_since_epoch().count());
    deliver_hw_irq_locked(hw, now);
    return irq::IrqReturn::WakeThread;
}

auto KernelRingEngine::on_hw_line_revoked(VIrqNum const /*id*/, void *const context) -> void {
    auto &hw = *static_cast<HwTokenRuntime *>(context);
    RingId old_ring{};
    bool had_credit = false;
    KernelRingEngine *eng = nullptr;
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{hw.lock};
        old_ring = hw.bound_ring;
        had_credit = hw.credit_reserved;
        eng = hw.engine;
        hw.line_revoked = true;
        hw.bound_ring = {};
        hw.credit_reserved = false;
        hw.in_flight = false;
        hw.pending_coalesced = false;
    }
    if (had_credit && eng != nullptr && old_ring.alive()) {
        eng->release_async_slot(old_ring);
    }
}

auto KernelRingEngine::is_hw_oneshot_ready(void *const context) -> bool {
    auto &hw = *static_cast<HwTokenRuntime *>(context);
    Guard<sync::SpinLock, IrqSave> const guard{hw.lock};
    return hw.live_generation != 0 && !hw.line_revoked && hw.bound_ring.alive() && !hw.in_flight &&
           !hw.pending_coalesced;
}

auto KernelRingEngine::on_timer_expired(TimerRuntime *const rt, time::Timer *const /*timer*/)
    -> time::Timer::HandlerResult {
    if (rt == nullptr || rt->engine == nullptr) {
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
        rt->engine->push_cqe_to_ring(target_ring, make_timer_cqe(badge, now),
                                     /*use_reserved_async=*/true, /*consume_reserved_async=*/true);
    if (st != Status::Ok) {
        rt->engine->release_async_slot(target_ring);
    }
    return time::Timer::HandlerResult::Handled;
}

auto KernelRingEngine::SignalRuntime::on_match(Signals const signals) -> void {
    if (engine != nullptr) {
        engine->deliver_signal_event(*this, signals, /*canceled=*/false);
    }
}

auto KernelRingEngine::SignalRuntime::on_cancel(Signals const signals) -> void {
    if (engine != nullptr) {
        engine->deliver_signal_event(*this, signals, /*canceled=*/true);
    }
}

auto KernelRingEngine::deliver_signal_event(SignalRuntime &sig, Signals const signals,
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
        release_async_slot(target_ring);
    }
}

// =============================================================================
// Runtime Lifecycle Activation & Teardown
// =============================================================================

auto KernelRingEngine::activate_ring_runtime(RingId const ring_id, DomainId const owner,
                                             void *const base, u32 const capacity) noexcept
    -> void {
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
                ++g;
            }
        }
    }
    rt.packed_consumer_domain.store(pack_domain_token(owner), std::memory_order_release);
    rt.space_waiters.store(0u, std::memory_order_release);
    rt.wake_event.unsignal();
    rt.space_wake_event.unsignal();
    rt.fast_generation.store(ring_id.generation, std::memory_order_release);
}

auto KernelRingEngine::teardown_ring_runtime(u32 const ring_index) noexcept -> void {
    if (ring_index >= MAX_RINGS) {
        return;
    }
    auto &rt = m_ring_runtimes[ring_index];
    rt.fast_generation.store(0u, std::memory_order_release);
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{rt.cq_lock};
        rt.live_generation = 0;
        rt.view = ::event_ring::DynamicRingView{};
        rt.kernel_cq_tail = 0;
        rt.reserved_async_slots = 0;
        rt.reply_used_mask = 0;
        for (auto &g: rt.reply_gens) {
            if ((g & 1u) != 0u) {
                ++g;
            }
        }
        rt.wake_event.signal();
    }
    rt.space_wake_event.signal();
}

auto KernelRingEngine::teardown_endpoint_runtime(u32 const ep_index) noexcept -> void {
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

auto KernelRingEngine::teardown_hw_token_runtime(u32 const hw_index) noexcept -> void {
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
        release_async_slot(old_ring);
    }
}

auto KernelRingEngine::teardown_timer_runtime(u32 const timer_index) noexcept -> void {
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
        release_async_slot(old_ring);
    }
}

auto KernelRingEngine::teardown_signal_runtime(u32 const signal_index,
                                               DoomedObjects &doomed) noexcept -> void {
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
        release_async_slot(old_ring);
    }
    if (sig.watched) {
        doomed.push_disp(ustl::move(sig.watched));
    }
}

// =============================================================================
// Primitive Creation & Coexistence Bridge Imports
// =============================================================================

auto KernelRingEngine::create_endpoint(KoId const domain_koid, EndpointCreateOptions const options,
                                       CapToken *const cap_out, u64 *const token_io) -> Status {
    if (options != EndpointCreateOptions::None || domain_koid == 0 || cap_out == nullptr) {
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

    auto const ep_id = m_endpoints.allocate(m_quotas, quota, EndpointMeta{.owner = *domain_id});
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

    constexpr auto ROOT_EP_RIGHTS = ecs_cap::Rights::Receive | ecs_cap::Rights::Send |
                                    ecs_cap::Rights::Mint | ecs_cap::Rights::Grant |
                                    ecs_cap::Rights::Manage;
    auto const cap = ecs_cap::Capability::make(ecs_cap::PrimitiveKind::Endpoint, ROOT_EP_RIGHTS,
                                               ep_id->index, ep_id->generation, quota, /*badge=*/0);
    auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
    if (!slot.has_value()) {
        teardown_endpoint_runtime(ep_id->index);
        auto _ = m_endpoints.destroy(m_quotas, *ep_id);
        return to_status(slot.error());
    }
    *cap_out = ::event_ring::token_from_slot(*slot);
    return Status::Ok;
}

auto KernelRingEngine::create_ring(KoId const domain_koid, RingCreateOptions const options,
                                   CapToken *const cap_out,
                                   object::KernelHandle<object::VmoDispatcher> *const vmo_out,
                                   Rights *const vmo_rights_out, SharedPage **const page_out,
                                   u64 *const token_io) -> Status {
    auto const capacity = ring_capacity_from_options(options);
    if (capacity == 0u || domain_koid == 0 || cap_out == nullptr || vmo_out == nullptr ||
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
                                              });
        if (!ring_id.has_value()) {
            return to_status(ring_id.error());
        }
        m_ring_vmos[ring_id->index] = backing_vmo;
        activate_ring_runtime(*ring_id, *domain_id, shared_base, static_cast<u32>(capacity));

        constexpr auto ROOT_RING_RIGHTS = ecs_cap::Rights::Receive | ecs_cap::Rights::Send |
                                          ecs_cap::Rights::Mint | ecs_cap::Rights::Grant |
                                          ecs_cap::Rights::Manage;
        auto const cap =
            ecs_cap::Capability::make(ecs_cap::PrimitiveKind::EventRing, ROOT_RING_RIGHTS,
                                      ring_id->index, ring_id->generation, quota, /*badge=*/0);
        auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
        if (!slot.has_value()) {
            teardown_ring_runtime(ring_id->index);
            doomed_vmo = std::move(m_ring_vmos[ring_id->index]);
            auto _ = m_rings.destroy(m_quotas, *ring_id);
            return to_status(slot.error());
        }

        *cap_out = ::event_ring::token_from_slot(*slot);
    }

    *vmo_out = ustl::move(vmo_disp);
    *vmo_rights_out = vmo_rights;
    if (page_out != nullptr) {
        *page_out = static_cast<SharedPage *>(shared_base);
    }
    return Status::Ok;
}

auto KernelRingEngine::find_ring_by_vmo_locked(mm::VmObject const *const vmo) const noexcept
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

auto KernelRingEngine::precheck_import_vmo(ustl::Arc<mm::VmObject> const &vmo,
                                           Rights const handle_rights, CapRights const rights_mask)
    -> Status {
    if (!vmo) {
        return Status::BadHandle;
    }
    auto const known_bits = std::to_underlying(rights_mask) & VALID_CAP_RIGHTS_MASK;
    Guard guard{m_lock};
    if (find_ring_by_vmo_locked(vmo.as_ptr()).is_some()) {
        constexpr auto REQUIRED_RING_VMO_RIGHTS = Rights::Read | Rights::Write | Rights::Map;
        if ((handle_rights & REQUIRED_RING_VMO_RIGHTS) != REQUIRED_RING_VMO_RIGHTS) {
            return Status::AccessDenied;
        }
        if ((known_bits & ~IMPORTED_RING_MAX_RIGHTS) != 0u) {
            return Status::AccessDenied;
        }
        return Status::Ok;
    }

    auto const allowed_frame_bits = max_frame_rights_for_handle(handle_rights);
    if (!(handle_rights & Rights::Read) || (known_bits & ~allowed_frame_bits) != 0u) {
        return Status::AccessDenied;
    }
    return Status::Ok;
}

auto KernelRingEngine::import_vmo(KoId const domain_koid, ustl::Arc<mm::VmObject> vmo,
                                  Rights const handle_rights, CapRights const rights_mask,
                                  CapToken *const out_cap, u64 *const token_io) -> Status {
    if (domain_koid == 0 || !vmo || has_unknown_rights_bits(rights_mask) || out_cap == nullptr) {
        return Status::InvArgs;
    }
    auto const requested_bits = std::to_underlying(rights_mask) & VALID_CAP_RIGHTS_MASK;

    ustl::Arc<mm::VmObject> doomed_vmo;
    {
        Guard guard{m_lock};
        if (auto const existing_ring = find_ring_by_vmo_locked(vmo.as_ptr());
            existing_ring.is_some()) {
            constexpr auto REQUIRED_RING_VMO_RIGHTS = Rights::Read | Rights::Write | Rights::Map;
            if ((handle_rights & REQUIRED_RING_VMO_RIGHTS) != REQUIRED_RING_VMO_RIGHTS ||
                (requested_bits & ~IMPORTED_RING_MAX_RIGHTS) != 0u) {
                return Status::AccessDenied;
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
            auto const ecs_rights = to_ecs_rights(rights_mask);
            auto const cap = ecs_cap::Capability::make(
                ecs_cap::PrimitiveKind::EventRing, ecs_rights, existing_ring->index,
                existing_ring->generation, (*domain_meta)->root_quota,
                /*badge=*/0);
            auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
            if (!slot.has_value()) {
                return to_status(slot.error());
            }
            if (ecs_cap::has_all(ecs_rights, ecs_cap::Rights::Receive)) {
                m_ring_runtimes[existing_ring->index].packed_consumer_domain.store(
                    pack_domain_token(*domain_id), std::memory_order_release);
            }
            *out_cap = ::event_ring::token_from_slot(*slot);
            return Status::Ok;
        }

        auto const allowed_frame_bits = max_frame_rights_for_handle(handle_rights);
        if (!(handle_rights & Rights::Read) || (requested_bits & ~allowed_frame_bits) != 0u) {
            return Status::AccessDenied;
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
            m_quotas, quota, FrameMeta{.owner = *domain_id, .size_bytes = size_bytes});
        if (!frame_id.has_value()) {
            return to_status(frame_id.error());
        }
        m_frame_vmos[frame_id->index] = ustl::move(vmo);

        auto const cap = ecs_cap::Capability::make(ecs_cap::PrimitiveKind::FrameObject,
                                                   to_ecs_rights(rights_mask), frame_id->index,
                                                   frame_id->generation, quota, /*badge=*/0);
        auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
        if (!slot.has_value()) {
            doomed_vmo = std::move(m_frame_vmos[frame_id->index]);
            auto _ = m_frames.destroy(m_quotas, *frame_id);
            return to_status(slot.error());
        }
        *out_cap = ::event_ring::token_from_slot(*slot);
    }
    return Status::Ok;
}

auto KernelRingEngine::create_virtual_hw_token(KoId const domain_koid, CapRights const rights,
                                               CapToken *const out_cap, u64 *const token_io)
    -> Status {
    return create_hw_token_impl(domain_koid, /*is_virtual=*/true, VIrqNum::Invalid, rights, out_cap,
                                token_io, 0u);
}

auto KernelRingEngine::create_physical_hw_token(KoId const domain_koid, VIrqNum const virq,
                                                CapRights const rights, CapToken *const out_cap,
                                                u64 *const token_io, u32 const mode_options)
    -> Status {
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
    if (!!(rights & CapRights::Send)) {
        return Status::AccessDenied;
    }
    return create_hw_token_impl(domain_koid, /*is_virtual=*/false, virq, rights, out_cap, token_io,
                                mode_options);
}

auto KernelRingEngine::create_hw_token_impl(KoId const domain_koid, bool const is_virtual,
                                            VIrqNum const virq, CapRights const rights,
                                            CapToken *const out_cap, u64 *const token_io,
                                            u32 const mode_options) -> Status {
    if (domain_koid == 0 || has_unknown_rights_bits(rights) || out_cap == nullptr) {
        return Status::InvArgs;
    }
    if ((std::to_underlying(rights) & ~HW_TOKEN_MAX_RIGHTS) != 0u) {
        return Status::AccessDenied;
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

    auto const hw_id = m_hw_tokens.allocate(m_quotas, quota, HwTokenMeta{.owner = *domain_id});
    if (!hw_id.has_value()) {
        return to_status(hw_id.error());
    }

    auto &hw = m_hw_runtimes[hw_id->index];
    {
        Guard<sync::SpinLock, IrqSave> const hw_guard{hw.lock};
        hw.engine = this;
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

    auto const cap =
        ecs_cap::Capability::make(ecs_cap::PrimitiveKind::HwToken, to_ecs_rights(rights),
                                  hw_id->index, hw_id->generation, quota, /*badge=*/0);
    auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
    if (!slot.has_value()) {
        teardown_hw_token_runtime(hw_id->index);
        auto _ = m_hw_tokens.destroy(m_quotas, *hw_id);
        return to_status(slot.error());
    }

    *out_cap = ::event_ring::token_from_slot(*slot);
    return Status::Ok;
}

auto KernelRingEngine::create_timer_token(KoId const domain_koid, CapRights const rights,
                                          CapToken *const out_cap, u64 *const token_io) -> Status {
    if (domain_koid == 0 || has_unknown_rights_bits(rights) || out_cap == nullptr) {
        return Status::InvArgs;
    }
    if ((std::to_underlying(rights) & ~ASYNC_TOKEN_MAX_RIGHTS) != 0u) {
        return Status::AccessDenied;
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

    auto const tm_id = m_timers.allocate(m_quotas, quota, TimerMeta{.owner = *domain_id});
    if (!tm_id.has_value()) {
        return to_status(tm_id.error());
    }
    {
        auto &tm = m_timer_runtimes[tm_id->index];
        Guard<sync::SpinLock, IrqSave> const st_guard{tm.state_lock};
        tm.engine = this;
        tm.live_generation = tm_id->generation;
        tm.bound_ring = {};
        tm.timer_badge = 0;
        tm.credit_reserved = false;
        tm.fast_generation.store(tm_id->generation, std::memory_order_release);
    }

    auto const cap =
        ecs_cap::Capability::make(ecs_cap::PrimitiveKind::TimerToken, to_ecs_rights(rights),
                                  tm_id->index, tm_id->generation, quota, /*badge=*/0);
    auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
    if (!slot.has_value()) {
        teardown_timer_runtime(tm_id->index);
        auto _ = m_timers.destroy(m_quotas, *tm_id);
        return to_status(slot.error());
    }
    *out_cap = ::event_ring::token_from_slot(*slot);
    return Status::Ok;
}

auto KernelRingEngine::create_signal_token(KoId const domain_koid,
                                           ustl::Arc<object::Dispatcher> watched,
                                           Signals const default_signals, CapRights const rights,
                                           CapToken *const out_cap, u64 *const token_io) -> Status {
    if (domain_koid == 0 || !watched || has_unknown_rights_bits(rights) || out_cap == nullptr) {
        return Status::InvArgs;
    }
    if ((std::to_underlying(rights) & ~ASYNC_TOKEN_MAX_RIGHTS) != 0u) {
        return Status::AccessDenied;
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

        auto const sig_id = m_signals.allocate(m_quotas, quota, SignalMeta{.owner = *domain_id});
        if (!sig_id.has_value()) {
            return to_status(sig_id.error());
        }
        {
            auto &sig = m_signal_runtimes[sig_id->index];
            Guard op_guard{sig.op_lock};
            sig.engine = this;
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

        auto const cap =
            ecs_cap::Capability::make(ecs_cap::PrimitiveKind::SignalToken, to_ecs_rights(rights),
                                      sig_id->index, sig_id->generation, quota, /*badge=*/0);
        auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
        if (!slot.has_value()) {
            teardown_signal_runtime(sig_id->index, doomed);
            auto _ = m_signals.destroy(m_quotas, *sig_id);
            return to_status(slot.error());
        }
        *out_cap = ::event_ring::token_from_slot(*slot);
    }
    return Status::Ok;
}

// =============================================================================
// Capability Attenuation, Grant, Frame VMO, and Revocation
// =============================================================================

auto KernelRingEngine::precheck_attenuate(KoId const domain_koid, CapToken const src_cap,
                                          CapRights const rights_mask, u64 const badge,
                                          u64 *const token_io) -> Status {
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const base =
        space->caps.resolve(::event_ring::slot_from_token(src_cap), ecs_cap::Rights::None);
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
    auto const derived = base->attenuate(to_ecs_rights(rights_mask), badge);
    if (!derived.has_value()) {
        return to_status(derived.error());
    }
    if (has_unknown_rights_bits(rights_mask)) {
        return Status::InvArgs;
    }
    return Status::Ok;
}

auto KernelRingEngine::attenuate_cap(KoId const domain_koid, CapToken const src_cap,
                                     CapRights const rights_mask, u64 const badge,
                                     CapToken *const out_cap, u64 *const token_io) -> Status {
    return grant_cap(domain_koid, src_cap, rights_mask, badge, domain_koid, out_cap, token_io,
                     token_io);
}

auto KernelRingEngine::grant_cap(KoId const src_domain_koid, CapToken const src_cap,
                                 CapRights const rights_mask, u64 const badge,
                                 KoId const dst_domain_koid, CapToken *const out_dst_cap,
                                 u64 *const src_token_io, u64 *const dst_token_io) -> Status {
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
    auto const base = src_space->caps.resolve(::event_ring::slot_from_token(src_cap), required);
    if (!base.has_value()) {
        return to_status(base.error());
    }
    if (!m_quotas.is_active(base->quota) || !is_live_entity_locked(*base)) {
        return Status::BadHandle;
    }
    auto derived = base->attenuate(to_ecs_rights(rights_mask), badge);
    if (!derived.has_value()) {
        return to_status(derived.error());
    }
    if (has_unknown_rights_bits(rights_mask) || dst_domain_koid == 0 || out_dst_cap == nullptr) {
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

    auto const installed = dst_space->caps.insert_reclaiming(*derived, m_quotas);
    if (!installed.has_value()) {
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

    *out_dst_cap = ::event_ring::token_from_slot(*installed);
    return Status::Ok;
}

auto KernelRingEngine::register_frame_vmo(KoId const domain_koid, ustl::Arc<mm::VmObject> vmo,
                                          CapRights const rights, CapToken *const out_cap,
                                          u64 *const token_io) -> Status {
    if (domain_koid == 0 || !vmo || has_unknown_rights_bits(rights) || out_cap == nullptr) {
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
            m_quotas, quota, FrameMeta{.owner = *domain_id, .size_bytes = size_bytes});
        if (!frame_id.has_value()) {
            return to_status(frame_id.error());
        }
        m_frame_vmos[frame_id->index] = ustl::move(vmo);

        auto const cap =
            ecs_cap::Capability::make(ecs_cap::PrimitiveKind::FrameObject, to_ecs_rights(rights),
                                      frame_id->index, frame_id->generation, quota, /*badge=*/0);
        auto const slot = space->caps.insert_reclaiming(cap, m_quotas);
        if (!slot.has_value()) {
            doomed_vmo = std::move(m_frame_vmos[frame_id->index]);
            auto _ = m_frames.destroy(m_quotas, *frame_id);
            return to_status(slot.error());
        }
        *out_cap = ::event_ring::token_from_slot(*slot);
    }
    return Status::Ok;
}

auto KernelRingEngine::resolve_frame_vmo(KoId const domain_koid, CapToken const frame_cap,
                                         CapRights const required,
                                         ustl::Arc<mm::VmObject> *const vmo_out,
                                         CapRights *const rights_out, u64 *const token_io)
    -> Status {
    if (has_unknown_rights_bits(required) || vmo_out == nullptr) {
        return Status::InvArgs;
    }

    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const resolved =
        space->caps.resolve(::event_ring::slot_from_token(frame_cap), ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::FrameObject) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(resolved->rights, to_ecs_rights(required))) {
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
        *rights_out = to_public_rights(resolved->rights);
    }
    return Status::Ok;
}

auto KernelRingEngine::revoke_cap(KoId const domain_koid, CapToken const target_cap,
                                  CapToken const notify_ring_cap, u64 *const token_io) -> Status {
    // Fast lock-free path for releasing a temporary unmanaged borrowed capability or closing an
    // unbadged Session half without touching the global engine mutex!
    if (notify_ring_cap == CapToken::Invalid) {
        if (auto *const fast_space = resolve_domain_fast(domain_koid, token_io);
            fast_space != nullptr) {
            auto const slot = ::event_ring::slot_from_token(target_cap);
            auto const peeked = fast_space->caps.resolve(slot, ecs_cap::Rights::None);
            if (peeked.has_value() && peeked->badge == 0u) {
                if (peeked->kind == ecs_cap::PrimitiveKind::Session) {
                    auto const removed = fast_space->caps.remove(slot);
                    if (!removed.has_value()) {
                        return to_status(removed.error());
                    }
                    if (ecs_cap::has_all(removed->rights, ecs_cap::Rights::Manage)) {
                        close_session_half(removed->entity_index, removed->entity_generation);
                    }
                    return Status::Ok;
                }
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
        auto const target_slot = ::event_ring::slot_from_token(target_cap);
        auto const target = caps.resolve(target_slot, ecs_cap::Rights::None);
        if (!target.has_value()) {
            return to_status(target.error());
        }

        RingId notify_ring{};
        if (notify_ring_cap != CapToken::Invalid) {
            auto const notify =
                caps.resolve(::event_ring::slot_from_token(notify_ring_cap), ecs_cap::Rights::None);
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
            notify_ring = RingId{
                .index = notify->entity_index,
                .generation = notify->entity_generation,
            };
            if (!m_rings.column<RingMeta>(notify_ring).has_value()) {
                return Status::BadHandle;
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
            } else {
                sweep_all_locked(doomed);
            }

            if (notify_ring.alive() && m_rings.column<RingMeta>(notify_ring).has_value()) {
                ::event_ring::CompletionEntry const notice{
                    .kind = ::event_ring::CompletionKind::BadgeRevoked,
                    .mode = ::event_ring::PayloadMode::Inline,
                    .inline_size = 0,
                    .status = 0,
                    .correlation_id = 0,
                    .sender_badge = revoked_badge,
                    .reply_token = {},
                    .ordinal = 0,
                };
                if (auto const st = push_cqe_to_ring(notify_ring, notice); st != Status::Ok) {
                    return st;
                }
            }
            return Status::Ok;
        }

        auto const removed = caps.remove(target_slot);
        if (!removed.has_value()) {
            return to_status(removed.error());
        }

        if (ecs_cap::has_all(removed->rights, ecs_cap::Rights::Manage)) {
            switch (removed->kind) {
                case ecs_cap::PrimitiveKind::EventRing: {
                    RingId const ring_id{
                        .index = removed->entity_index,
                        .generation = removed->entity_generation,
                    };
                    if (m_rings.destroy(m_quotas, ring_id).has_value()) {
                        detach_ring_from_endpoints_locked(ring_id);
                        teardown_ring_runtime(ring_id.index);
                        unbind_actors_for_ring_locked(ring_id);
                        drop_replies_for_ring_locked(ring_id);
                        if (m_ring_vmos[ring_id.index]) {
                            doomed.push_vmo(std::move(m_ring_vmos[ring_id.index]));
                        }
                    }
                    break;
                }
                case ecs_cap::PrimitiveKind::Endpoint: {
                    EndpointId const ep_id{
                        .index = removed->entity_index,
                        .generation = removed->entity_generation,
                    };
                    if (m_endpoints.destroy(m_quotas, ep_id).has_value()) {
                        teardown_endpoint_runtime(ep_id.index);
                    }
                    break;
                }
                case ecs_cap::PrimitiveKind::FrameObject: {
                    FrameId const frame_id{
                        .index = removed->entity_index,
                        .generation = removed->entity_generation,
                    };
                    if (m_frames.destroy(m_quotas, frame_id).has_value() &&
                        m_frame_vmos[frame_id.index]) {
                        doomed.push_vmo(std::move(m_frame_vmos[frame_id.index]));
                    }
                    break;
                }
                case ecs_cap::PrimitiveKind::HwToken: {
                    HwTokenId const hw_id{
                        .index = removed->entity_index,
                        .generation = removed->entity_generation,
                    };
                    if (m_hw_tokens.destroy(m_quotas, hw_id).has_value()) {
                        teardown_hw_token_runtime(hw_id.index);
                    }
                    break;
                }
                case ecs_cap::PrimitiveKind::TimerToken: {
                    TimerId const tm_id{
                        .index = removed->entity_index,
                        .generation = removed->entity_generation,
                    };
                    if (m_timers.destroy(m_quotas, tm_id).has_value()) {
                        teardown_timer_runtime(tm_id.index);
                    }
                    break;
                }
                case ecs_cap::PrimitiveKind::SignalToken: {
                    SignalId const sig_id{
                        .index = removed->entity_index,
                        .generation = removed->entity_generation,
                    };
                    if (m_signals.destroy(m_quotas, sig_id).has_value()) {
                        teardown_signal_runtime(sig_id.index, doomed);
                    }
                    break;
                }
                case ecs_cap::PrimitiveKind::Session: {
                    close_session_half(removed->entity_index, removed->entity_generation);
                    break;
                }
                default:
                    break;
            }
        }
    }
    return Status::Ok;
}

// =============================================================================
// Lock-Free Hot Path: validate_enter_cap, Endpoint Selection, Coalesced Routing
// =============================================================================

auto KernelRingEngine::validate_enter_cap(KoId const domain_koid, CapToken const ring_cap,
                                          u64 *const token_io) -> Status {
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const resolved =
        space->caps.resolve(::event_ring::slot_from_token(ring_cap), ecs_cap::Rights::None);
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

auto KernelRingEngine::select_endpoint_worker_fast(EndpointId const ep_id, u64 const badge,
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

auto KernelRingEngine::commit_fast_inline_run(
    DomainCapSpace &sender_space, ecs_cap::QuotaId const sender_quota, RingId const source_ring,
    std::span<::event_ring::SubmissionEntry const> const sqes, u32 *const committed_out,
    RingId *const blocked_ring_out) noexcept -> RouteOutcome {
    *committed_out = 0u;
    if (sqes.empty()) {
        return RouteOutcome::Delivered;
    }
    auto const &first = sqes[0];

    // Fast Sub-Path A: Coalesced run of Inline `Reply` descriptors from `source_ring`.
    if (first.op == ::event_ring::SubmissionOp::Reply) {
        struct PendingReply {
            u32 local_slot = 0;
            u32 expected_gen = 0;
            RingId dst_ring{};
            ::event_ring::CompletionEntry cqe{};
        };
        static constexpr usize MAX_REPLY_RUN = 16;
        alignas(PendingReply) std::byte raw_run[MAX_REPLY_RUN * sizeof(PendingReply)];
        auto *const run = reinterpret_cast<PendingReply *>(raw_run);
        usize run_len = 0;
        RingId common_dst{};
        auto &src_rt = m_ring_runtimes[source_ring.index];

        {
            Guard<sync::SpinLock, IrqSave> const src_guard{src_rt.cq_lock};
            if (src_rt.live_generation != source_ring.generation) {
                return RouteOutcome::Rejected;
            }
            u64 claimed_in_run = 0;
            auto const max_scan = sqes.size() < MAX_REPLY_RUN ? sqes.size() : MAX_REPLY_RUN;
            for (usize i = 0; i < max_scan; ++i) {
                auto const &sqe = sqes[i];
                if ((sqe.flags & ::event_ring::SQE_FLAG_CHAIN) != 0u ||
                    sqe.op != ::event_ring::SubmissionOp::Reply ||
                    sqe.mode != ::event_ring::PayloadMode::Inline) {
                    break;
                }
                auto const ring_idx = sqe.target_slot.index >> 8u;
                auto const slot_idx = sqe.target_slot.index & 0xFFu;
                if (ring_idx != source_ring.index || slot_idx >= LOCAL_REPLIES_PER_RING) {
                    if (run_len == 0u) {
                        return RouteOutcome::Rejected;
                    }
                    break;
                }
                auto const bit = u64{1} << slot_idx;
                if ((src_rt.reply_used_mask & bit) == 0u || (claimed_in_run & bit) != 0u ||
                    src_rt.reply_gens[slot_idx] != sqe.target_slot.generation) {
                    if (run_len == 0u) {
                        return RouteOutcome::Rejected;
                    }
                    break;
                }
                auto const entry = src_rt.reply_entries[slot_idx];
                if (!m_quotas.is_active(entry.quota)) {
                    src_rt.reply_used_mask &= ~bit;
                    ++src_rt.reply_gens[slot_idx];
                    if (run_len == 0u) {
                        return RouteOutcome::Rejected;
                    }
                    break;
                }
                if (!entry.client_reply_ring.alive() ||
                    entry.client_reply_ring.index >= MAX_RINGS ||
                    m_ring_runtimes[entry.client_reply_ring.index].fast_generation.load(
                        std::memory_order_acquire) != entry.client_reply_ring.generation) {
                    src_rt.reply_used_mask &= ~bit;
                    ++src_rt.reply_gens[slot_idx];
                    if (run_len == 0u) {
                        return RouteOutcome::Rejected;
                    }
                    break;
                }
                if (run_len == 0u) {
                    common_dst = entry.client_reply_ring;
                } else if (entry.client_reply_ring != common_dst) {
                    break;
                }
                claimed_in_run |= bit;
                run[run_len++] = PendingReply{
                    .local_slot = slot_idx,
                    .expected_gen = sqe.target_slot.generation,
                    .dst_ring = common_dst,
                    .cqe =
                        ::event_ring::CompletionEntry{
                            .kind = ::event_ring::CompletionKind::RpcResponse,
                            .mode = ::event_ring::PayloadMode::Inline,
                            .inline_size = sqe.inline_size,
                            .status = 0,
                            .correlation_id = entry.correlation_id,
                            .sender_badge = 0,
                            .reply_token = {},
                            .ordinal = sqe.ordinal,
                            .payload = sqe.payload,
                        },
                };
            }
        }

        usize pushed = 0;
        {
            auto &dst_rt = m_ring_runtimes[common_dst.index];
            Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const dst_guard{dst_rt.cq_lock};
            if (dst_rt.live_generation != common_dst.generation || !dst_rt.view.valid()) {
                pushed = 0;
            } else {
                auto const cap = dst_rt.view.capacity();
                auto &cq_ctrl = dst_rt.view.cq_ctrl();
                auto const user_head = cq_ctrl.head.load(std::memory_order_acquire);
                auto const tail = dst_rt.kernel_cq_tail;
                auto const used = tail - user_head;
                if (cq_ctrl.capacity != cap ||
                    cq_ctrl.tail.load(std::memory_order_relaxed) != tail || used > cap) {
                    return RouteOutcome::Rejected;
                }
                auto const total_free = cap - used;
                auto const avail = total_free > dst_rt.reserved_async_slots
                                       ? (total_free - dst_rt.reserved_async_slots)
                                       : 0u;
                if (avail == 0u) {
                    if (blocked_ring_out != nullptr) {
                        *blocked_ring_out = common_dst;
                    }
                    return RouteOutcome::Backpressured;
                }
                pushed = run_len < avail ? run_len : static_cast<usize>(avail);
                auto const entries = dst_rt.view.cq_entries();
                for (usize i = 0; i < pushed; ++i) {
                    entries[(tail + static_cast<u32>(i)) & (cap - 1u)] = run[i].cqe;
                }
                dst_rt.kernel_cq_tail = tail + static_cast<u32>(pushed);
                cq_ctrl.tail.store(tail + static_cast<u32>(pushed), std::memory_order_release);
                if (dst_rt.cq_waiters > 0u) {
                    dst_rt.wake_event.signal();
                }
            }
        }

        if (pushed == 0u) {
            return RouteOutcome::Rejected;
        }
        {
            Guard<sync::SpinLock, IrqSave> const src_guard{src_rt.cq_lock};
            if (src_rt.live_generation == source_ring.generation) {
                for (usize i = 0; i < pushed; ++i) {
                    auto const s = run[i].local_slot;
                    if (src_rt.reply_gens[s] == run[i].expected_gen) {
                        src_rt.reply_used_mask &= ~(u64{1} << s);
                        ++src_rt.reply_gens[s];
                    }
                }
            }
        }
        *committed_out = static_cast<u32>(pushed);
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

    // Cache last resolved reply ring across the batch (clients reuse their own reply ring on all
    // 16 entries in a pipelined batch, avoiding 15 redundant CapTable lookups!).
    ecs_cap::CapSlotId cached_reply_slot{};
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
        auto const target_any = sender_space.caps.resolve(sqe.target_slot, ecs_cap::Rights::None);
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
        if (target_any->kind == ecs_cap::PrimitiveKind::Session) {
            if (send_len > 0u) {
                break;
            }
            *committed_out = 1u;
            return route_session_op(sender_space, *target_any, sqe) ? RouteOutcome::Delivered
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
            if (cached_reply_slot.alive() && sqe.aux_slot == cached_reply_slot) {
                reply_ring = cached_reply_ring;
            } else {
                auto const reply_cap =
                    sender_space.caps.resolve(sqe.aux_slot, ecs_cap::Rights::Receive);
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
                cached_reply_slot = sqe.aux_slot;
                cached_reply_ring = reply_ring;
            }
            reply_quota = (target_any->badge != 0u) ? target_any->quota : sender_quota;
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
                    .reply_token = {},
                    .ordinal = sqe.ordinal,
                    .payload = sqe.payload,
                },
        };
    }

    if (send_len == 0u) {
        return RouteOutcome::Rejected;
    }

    // Single coalesced lock hold on `common_dst`: mints all local ReplyTokens + commits all CQEs!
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
    auto const avail_cq =
        total_free > dst_rt.reserved_async_slots ? (total_free - dst_rt.reserved_async_slots) : 0u;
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
            auto const odd_gen = dst_rt.reply_gens[r_slot] + 1u;
            dst_rt.reply_gens[r_slot] = odd_gen;
            dst_rt.reply_entries[r_slot] = LocalReplyEntry{
                .client_reply_ring = item.reply_ring,
                .quota = item.reply_quota,
                .correlation_id = item.cqe.correlation_id,
            };
            item.cqe.reply_token = ::event_ring::ReplyToken{
                .index = pack_reply_index(common_dst.index, r_slot),
                .generation = odd_gen,
            };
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
}

// =============================================================================
// Actor Operations (EndpointOp, HwTokenOp, TimerOp, SignalOp)
// =============================================================================

auto KernelRingEngine::route_endpoint_op(DomainCapSpace &sender_space,
                                         ecs_cap::Capability const &ep_cap,
                                         ::event_ring::SubmissionEntry const &sqe) noexcept
    -> bool {
    if (sqe.op != ::event_ring::SubmissionOp::OneWay ||
        !ecs_cap::has_all(ep_cap.rights, ecs_cap::Rights::Manage | ecs_cap::Rights::Receive) ||
        !m_quotas.is_active(ep_cap.quota)) {
        return false;
    }
    auto const ring_cap = sender_space.caps.resolve(sqe.aux_slot, ecs_cap::Rights::Receive);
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

auto KernelRingEngine::route_hw_token_op(DomainCapSpace &sender_space,
                                         ecs_cap::Capability const &hw_cap,
                                         ::event_ring::SubmissionEntry const &sqe) noexcept
    -> bool {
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
                sender_space.caps.resolve(sqe.aux_slot, ecs_cap::Rights::Receive);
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
                release_async_slot(target_ring);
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
                        release_async_slot(target_ring);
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
                    release_async_slot(target_ring);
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
                release_async_slot(old_ring);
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

auto KernelRingEngine::route_timer_op(DomainCapSpace &sender_space,
                                      ecs_cap::Capability const &timer_cap,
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
            release_async_slot(old_ring);
        }
        return true;
    }

    if (op == ::event_ring::TimerOp::ArmAbsolute) {
        auto const arm_req = sqe.read_inline<::event_ring::TimerArmPayload>();
        if (!arm_req.has_value()) {
            return false;
        }
        auto const target_ring_cap =
            sender_space.caps.resolve(sqe.aux_slot, ecs_cap::Rights::Receive);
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
            release_async_slot(old_ring);
        }

        if (!reserve_async_slot(target_ring)) {
            return false;
        }
        {
            Guard<sync::SpinLock, IrqSave> const guard{tm.state_lock};
            if (tm.live_generation != timer_cap.entity_generation) {
                release_async_slot(target_ring);
                return false;
            }
            tm.bound_ring = target_ring;
            tm.timer_badge = arm_req->timer_badge;
            tm.credit_reserved = true;
        }
        tm.timer.activate(to_kernel_deadline(arm_req->deadline),
                          &KernelRingEngine::on_timer_expired, &tm);
        return true;
    }
    return false;
}

auto KernelRingEngine::route_signal_op(DomainCapSpace &sender_space,
                                       ecs_cap::Capability const &sig_cap,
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
            release_async_slot(old_ring);
        }
        return true;
    }

    if (op == ::event_ring::SignalOp::Bind) {
        auto const bind_req = sqe.read_inline<::event_ring::SignalBindPayload>();
        if (!bind_req.has_value() || bind_req->reserved != 0u) {
            return false;
        }
        auto const target_ring_cap =
            sender_space.caps.resolve(sqe.aux_slot, ecs_cap::Rights::Receive);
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
            release_async_slot(old_ring);
        }

        if (!reserve_async_slot(target_ring)) {
            return false;
        }
        {
            Guard<sync::SpinLock, IrqSave> const guard{sig.state_lock};
            if (sig.live_generation != sig_cap.entity_generation) {
                release_async_slot(target_ring);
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
                release_async_slot(target_ring);
            }
            return false;
        }
        sig.attached = true;
        return true;
    }
    return false;
}

// =============================================================================
// Chained & Delegated-Capability Transactions (`FrameSlice`, `CapTransfer`, `SQE_FLAG_CHAIN`)
// =============================================================================

auto KernelRingEngine::commit_chain_transaction(
    DomainId const sender_domain, DomainCapSpace &sender_space, ecs_cap::QuotaId const sender_quota,
    RingId const source_ring, std::span<::event_ring::SubmissionEntry const> const chain,
    RingId *const blocked_ring_out) noexcept -> RouteOutcome {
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
        ::event_ring::CompletionEntry cqe{};
        DelegatedCapCleanup cleanup{};
    };
    std::array<PreparedStep, ::event_ring::MAX_CHAIN_LENGTH> steps{};
    usize prepared = 0;

    auto rollback_steps = [&](usize const count, bool const lock_held) noexcept {
        for (usize rev = count; rev > 0; --rev) {
            auto const &st = steps[rev - 1u];
            if (st.has_minted_reply && st.dst_ring.alive() && st.dst_ring.index < MAX_RINGS) {
                auto &rt = m_ring_runtimes[st.dst_ring.index];
                Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
                if (rt.live_generation == st.dst_ring.generation &&
                    rt.reply_gens[st.minted_local_slot] == st.minted_gen) {
                    rt.reply_used_mask &= ~(u64{1} << st.minted_local_slot);
                    ++rt.reply_gens[st.minted_local_slot];
                }
            }
            if (st.cleanup.handle_count > 0u && !lock_held) {
                rollback_handle_transfer(st.cleanup);
            }
            if (st.cleanup.installed_slot.alive() || st.cleanup.minted_quota.alive()) {
                if (lock_held) {
                    // Caller holds m_lock.
                } else {
                    Guard guard{m_lock};
                    rollback_delegated_cap_locked(st.cleanup);
                }
            }
        }
    };

    for (usize i = 0; i < chain.size(); ++i) {
        auto const &sqe = chain[i];
        PreparedStep step{};

        if (sqe.op == ::event_ring::SubmissionOp::Reply) {
            auto const ring_idx = sqe.target_slot.index >> 8u;
            auto const slot_idx = sqe.target_slot.index & 0xFFu;
            if (ring_idx != source_ring.index || slot_idx >= LOCAL_REPLIES_PER_RING) {
                rollback_steps(prepared, false);
                return RouteOutcome::Rejected;
            }
            for (usize p = 0; p < prepared; ++p) {
                if (steps[p].is_reply && steps[p].consumed_local_slot == slot_idx) {
                    rollback_steps(prepared, false);
                    return RouteOutcome::Rejected;
                }
            }
            LocalReplyEntry entry{};
            {
                auto &src_rt = m_ring_runtimes[source_ring.index];
                Guard<sync::SpinLock, IrqSave> const guard{src_rt.cq_lock};
                if (src_rt.live_generation != source_ring.generation ||
                    (src_rt.reply_used_mask & (u64{1} << slot_idx)) == 0u ||
                    src_rt.reply_gens[slot_idx] != sqe.target_slot.generation) {
                    rollback_steps(prepared, false);
                    return RouteOutcome::Rejected;
                }
                entry = src_rt.reply_entries[slot_idx];
            }
            if (!m_quotas.is_active(entry.quota) || !entry.client_reply_ring.alive() ||
                entry.client_reply_ring.index >= MAX_RINGS ||
                m_ring_runtimes[entry.client_reply_ring.index].fast_generation.load(
                    std::memory_order_acquire) != entry.client_reply_ring.generation) {
                rollback_steps(prepared, false);
                return RouteOutcome::Rejected;
            }
            step.is_reply = true;
            step.dst_ring = entry.client_reply_ring;
            step.consumed_local_slot = slot_idx;
            step.consumed_gen = sqe.target_slot.generation;
            step.cqe = ::event_ring::CompletionEntry{
                .kind = ::event_ring::CompletionKind::RpcResponse,
                .mode = sqe.mode,
                .inline_size = sqe.inline_size,
                .status = 0,
                .correlation_id = entry.correlation_id,
                .sender_badge = 0,
                .reply_token = {},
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
                sender_space.caps.resolve(sqe.target_slot, ecs_cap::Rights::Send);
            if (!target_cap.has_value() || !m_quotas.is_active(target_cap->quota)) {
                rollback_steps(prepared, false);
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
                    rollback_steps(prepared, false);
                    if (blocked_ring_out != nullptr) {
                        *blocked_ring_out = wait_ring;
                    }
                    return chosen.error();
                }
                step.dst_ring = *chosen;
            } else {
                rollback_steps(prepared, false);
                return RouteOutcome::Rejected;
            }
            if (step.dst_ring.index >= MAX_RINGS ||
                m_ring_runtimes[step.dst_ring.index].fast_generation.load(
                    std::memory_order_acquire) != step.dst_ring.generation) {
                rollback_steps(prepared, false);
                return RouteOutcome::Rejected;
            }

            if (sqe.op == ::event_ring::SubmissionOp::Send) {
                auto const reply_cap =
                    sender_space.caps.resolve(sqe.aux_slot, ecs_cap::Rights::Receive);
                if (!reply_cap.has_value() ||
                    reply_cap->kind != ecs_cap::PrimitiveKind::EventRing ||
                    !m_quotas.is_active(reply_cap->quota)) {
                    rollback_steps(prepared, false);
                    return RouteOutcome::Rejected;
                }
                step.reply_ring = RingId{
                    .index = reply_cap->entity_index,
                    .generation = reply_cap->entity_generation,
                };
                if (step.reply_ring.index >= MAX_RINGS ||
                    m_ring_runtimes[step.reply_ring.index].fast_generation.load(
                        std::memory_order_acquire) != step.reply_ring.generation) {
                    rollback_steps(prepared, false);
                    return RouteOutcome::Rejected;
                }
                step.is_send = true;
                step.reply_quota = (target_cap->badge != 0u) ? target_cap->quota : sender_quota;
            }

            step.cqe = ::event_ring::CompletionEntry{
                .kind = step.is_send ? ::event_ring::CompletionKind::RpcRequest
                                     : ::event_ring::CompletionKind::OneWayMessage,
                .mode = sqe.mode,
                .inline_size = sqe.inline_size,
                .status = 0,
                .correlation_id = sqe.correlation_id,
                .sender_badge = target_cap->badge,
                .reply_token = {},
                .ordinal = sqe.ordinal,
                .payload = sqe.payload,
            };
        } else {
            rollback_steps(prepared, false);
            return RouteOutcome::Rejected;
        }

        // Check destination CQ capacity across all steps targeting `step.dst_ring` in this chain.
        u32 prior_to_dst = 0;
        for (usize p = 0; p < prepared; ++p) {
            if (steps[p].dst_ring == step.dst_ring) {
                ++prior_to_dst;
            }
        }
        if (ring_unreserved_free(step.dst_ring) <= prior_to_dst) {
            rollback_steps(prepared, false);
            if (blocked_ring_out != nullptr) {
                *blocked_ring_out = step.dst_ring;
            }
            return RouteOutcome::Backpressured;
        }

        // Mint local ReplyToken on `step.dst_ring` if needed.
        if (step.is_send) {
            auto &dst_rt = m_ring_runtimes[step.dst_ring.index];
            Guard<sync::SpinLock, IrqSave> const guard{dst_rt.cq_lock};
            if (dst_rt.live_generation != step.dst_ring.generation) {
                rollback_steps(prepared, false);
                return RouteOutcome::Rejected;
            }
            u64 const free_replies = ~dst_rt.reply_used_mask;
            if (free_replies == 0u) {
                rollback_steps(prepared, false);
                if (blocked_ring_out != nullptr) {
                    *blocked_ring_out = step.dst_ring;
                }
                return RouteOutcome::Backpressured;
            }
            auto const r_slot = static_cast<u32>(std::countr_zero(free_replies));
            dst_rt.reply_used_mask |= (u64{1} << r_slot);
            auto const odd_gen = dst_rt.reply_gens[r_slot] + 1u;
            dst_rt.reply_gens[r_slot] = odd_gen;
            dst_rt.reply_entries[r_slot] = LocalReplyEntry{
                .client_reply_ring = step.reply_ring,
                .quota = step.reply_quota,
                .correlation_id = step.cqe.correlation_id,
            };
            step.has_minted_reply = true;
            step.minted_local_slot = r_slot;
            step.minted_gen = odd_gen;
            step.cqe.reply_token = ::event_ring::ReplyToken{
                .index = pack_reply_index(step.dst_ring.index, r_slot),
                .generation = odd_gen,
            };
        }

        // Prepare delegated payload (`FrameSlice`, `CapTransfer`, or `HandleTransfer`) if non-inline.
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
                if (domain_ok && sqe.mode != ::event_ring::PayloadMode::HandleTransfer) {
                    domain_ok = prepare_delegated_payload_locked(
                        sender_domain, sender_space, dst_domain, sqe, step.cqe, step.cleanup);
                }
            }
            if (domain_ok && sqe.mode == ::event_ring::PayloadMode::HandleTransfer) {
                domain_ok =
                    prepare_handle_transfer(sender_domain, dst_domain, sqe, step.cqe, step.cleanup);
            }
            if (!domain_ok) {
                if (step.has_minted_reply) {
                    auto &rt = m_ring_runtimes[step.dst_ring.index];
                    Guard<sync::SpinLock, IrqSave> const rq_guard{rt.cq_lock};
                    rt.reply_used_mask &= ~(u64{1} << step.minted_local_slot);
                    ++rt.reply_gens[step.minted_local_slot];
                }
                rollback_steps(prepared, false);
                return RouteOutcome::Rejected;
            }
        }

        steps[prepared++] = step;
    }

    // Commit phase: push every prepared CQE; if a concurrent sender filled a destination CQ in the
    // narrow window since the check above, roll back any uncommitted steps cleanly if i == 0.
    for (usize i = 0; i < prepared; ++i) {
        auto const st = push_cqe_to_ring(steps[i].dst_ring, steps[i].cqe);
        if (st != Status::Ok) {
            if (i == 0u) {
                rollback_steps(prepared, false);
                if (blocked_ring_out != nullptr) {
                    *blocked_ring_out = steps[0].dst_ring;
                }
                return st == Status::ShouldWait ? RouteOutcome::Backpressured
                                                : RouteOutcome::Rejected;
            }
            // For steps >= 1 under contention, retire unused reply/delegated cap on failure.
            if (steps[i].has_minted_reply) {
                auto &rt = m_ring_runtimes[steps[i].dst_ring.index];
                Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
                if (rt.reply_gens[steps[i].minted_local_slot] == steps[i].minted_gen) {
                    rt.reply_used_mask &= ~(u64{1} << steps[i].minted_local_slot);
                    ++rt.reply_gens[steps[i].minted_local_slot];
                }
            }
            if (steps[i].cleanup.handle_count > 0u) {
                rollback_handle_transfer(steps[i].cleanup);
            }
            if (steps[i].cleanup.installed_slot.alive() || steps[i].cleanup.minted_quota.alive()) {
                Guard guard{m_lock};
                rollback_delegated_cap_locked(steps[i].cleanup);
            }
            continue;
        }
        if (steps[i].is_reply) {
            auto &src_rt = m_ring_runtimes[source_ring.index];
            Guard<sync::SpinLock, IrqSave> const guard{src_rt.cq_lock};
            if (src_rt.live_generation == source_ring.generation &&
                src_rt.reply_gens[steps[i].consumed_local_slot] == steps[i].consumed_gen) {
                src_rt.reply_used_mask &= ~(u64{1} << steps[i].consumed_local_slot);
                ++src_rt.reply_gens[steps[i].consumed_local_slot];
            }
        }
    }
    return RouteOutcome::Delivered;
}

// =============================================================================
// Main `enter_ring` Entry Point (Lock-Free Hot Path + In-Place Backpressure + Deadlines)
// =============================================================================

auto KernelRingEngine::enter_ring(KoId const domain_koid, CapToken const ring_cap,
                                  u32 const max_submit, RingEnterOptions const options,
                                  Instant const deadline, u32 *const submitted_out,
                                  u32 *const cq_ready_out, u64 *const token_io) -> Status {
    DomainId domain_id{};
    auto *const sender_space = resolve_domain_fast(domain_koid, token_io, &domain_id);
    if (sender_space == nullptr) {
        return Status::BadHandle;
    }
    auto const resolved =
        sender_space->caps.resolve(::event_ring::slot_from_token(ring_cap), ecs_cap::Rights::None);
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

    for (;;) {
        RingId blocked_dst{};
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
                        if (outcome == RouteOutcome::Rejected) {
                            cursor += (committed > 0u ? committed : 1u);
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
                        while (cursor < peek_count) {
                            auto const &skipped = snapshot[cursor++];
                            if ((skipped.flags & ::event_ring::SQE_FLAG_CHAIN) == 0u) {
                                break;
                            }
                        }
                        continue;
                    }
                    if (cursor + static_cast<u32>(chain_len) > limit && cursor > 0u) {
                        break;
                    }

                    auto const outcome =
                        commit_chain_transaction(domain_id, *sender_space, sender_quota, ring_id,
                                                 std::span<::event_ring::SubmissionEntry const>{
                                                     snapshot + cursor, chain_len},
                                                 &blocked_dst);
                    if (outcome == RouteOutcome::Backpressured) {
                        hit_backpressure = true;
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
                if (hit_backpressure || cursor == 0u) {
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
            if (ready > 0u || !(options & RingEnterOptions::Wait)) {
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

auto KernelRingEngine::post_irq(KoId const domain_koid, CapToken const ring_cap,
                                u64 const irq_vector, u64 const timestamp, u64 *const token_io)
    -> Status {
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const resolved =
        space->caps.resolve(::event_ring::slot_from_token(ring_cap), ecs_cap::Rights::Receive);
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
    return push_cqe_to_ring(ring_id, make_irq_cqe(irq_vector, timestamp),
                            /*use_reserved_async=*/true, /*consume_reserved_async=*/false);
}

// =============================================================================
// Cold-Path Domain Management, Payload Delegation, and Cascading Sweeps
// =============================================================================

auto KernelRingEngine::reclaim_domain(KoId const domain_koid, u64 sandbox_token) -> void {
    if (domain_koid == 0 || m_live_domains.load(std::memory_order_acquire) == 0u) {
        return;
    }
    SessionEnvelope *doomed_envelopes = nullptr;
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
            auto _ = space->caps.drain_all([&](ecs_cap::Capability const &cap) {
                if (cap.kind == ecs_cap::PrimitiveKind::Session &&
                    ecs_cap::has_all(cap.rights, ecs_cap::Rights::Manage)) {
                    close_session_half_collect(cap.entity_index, cap.entity_generation,
                                               &doomed_envelopes);
                }
            });
        }
        auto _ = m_quotas.revoke(root_quota);
        sweep_all_locked(doomed);
    }
    if (doomed_envelopes != nullptr) {
        dispose_session_envelopes(doomed_envelopes);
    }
}

auto KernelRingEngine::find_domain_locked(KoId const domain_koid,
                                          u64 *const token_io) const noexcept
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

auto KernelRingEngine::ensure_domain_locked(KoId const domain_koid, u64 *const token_io,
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

auto KernelRingEngine::derive_session_quota_locked(ecs_cap::QuotaId const parent) noexcept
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

auto KernelRingEngine::is_live_entity_locked(ecs_cap::Capability const &cap) const noexcept
    -> bool {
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
        case ecs_cap::PrimitiveKind::Session: {
            auto const pair_idx = session_pair_index(cap.entity_index);
            auto const side = session_side_index(cap.entity_index);
            if (pair_idx >= MAX_SESSIONS) {
                return false;
            }
            auto &pair = m_sessions[pair_idx];
            Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
            return pair.live_generation == cap.entity_generation && pair.halves[side].open;
        }
        default:
            return false;
    }
}

auto KernelRingEngine::rollback_delegated_cap_locked(DelegatedCapCleanup const &cleanup) noexcept
    -> void {
    if (cleanup.installed_slot.alive() && cleanup.dst_domain.index < MAX_DOMAINS) {
        if (auto *const dst_space =
                m_domain_spaces[cleanup.dst_domain.index].load(std::memory_order_relaxed);
            dst_space != nullptr) {
            auto _ = dst_space->caps.remove(cleanup.installed_slot);
        }
    }
    if (cleanup.minted_quota.alive()) {
        auto _ = m_quotas.revoke(cleanup.minted_quota);
        auto _ = m_quotas.reclaim_inactive();
    }
}

auto KernelRingEngine::prepare_delegated_payload_locked(
    DomainId const sender_domain, DomainCapSpace &sender_space, DomainId const dst_domain,
    ::event_ring::SubmissionEntry const &sqe, ::event_ring::CompletionEntry &cqe,
    DelegatedCapCleanup &cleanup) noexcept -> bool {
    if (sqe.mode == ::event_ring::PayloadMode::Inline) {
        return true;
    }
    auto *const dst_space = resolve_domain_by_id_fast(dst_domain);
    if (dst_space == nullptr) {
        return false;
    }

    if (sqe.mode == ::event_ring::PayloadMode::FrameSlice) {
        auto const slice = sqe.read_frame_slice();
        if (!slice.has_value()) {
            return false;
        }
        auto const required = (sender_domain == dst_domain)
                                  ? ecs_cap::Rights::Read
                                  : (ecs_cap::Rights::Read | ecs_cap::Rights::Grant);
        auto const src_frame = sender_space.caps.resolve(slice->frame_slot, required);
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
            .dst_domain = dst_domain,
            .installed_slot = *installed,
            .minted_quota = {},
        };
        ::event_ring::FrameSliceDesc delivered = *slice;
        delivered.frame_slot = *installed;
        std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
        return true;
    }

    if (sqe.mode == ::event_ring::PayloadMode::CapTransfer) {
        auto const xfer = sqe.read_cap_transfer();
        if (!xfer.has_value() || (xfer->flags & ~::event_ring::CAP_XFER_FRAME_SLICE) != 0u) {
            return false;
        }
        auto const required =
            (sender_domain == dst_domain) ? ecs_cap::Rights::None : ecs_cap::Rights::Grant;
        auto const src_cap = sender_space.caps.resolve(xfer->cap_slot, required);
        if (!src_cap.has_value() || !m_quotas.is_active(src_cap->quota) ||
            !is_live_entity_locked(*src_cap)) {
            return false;
        }
        if (xfer->expected_kind != ecs_cap::PrimitiveKind::None &&
            src_cap->kind != xfer->expected_kind) {
            return false;
        }

        auto const frame_slice = (xfer->flags & ::event_ring::CAP_XFER_FRAME_SLICE) != 0u;
        if (frame_slice) {
            if (src_cap->kind != ecs_cap::PrimitiveKind::FrameObject ||
                !ecs_cap::has_all(src_cap->rights, ecs_cap::Rights::Read)) {
                return false;
            }
            FrameId const frame_id{
                .index = src_cap->entity_index,
                .generation = src_cap->entity_generation,
            };
            auto const frame_meta = m_frames.column<FrameMeta>(frame_id);
            if (!frame_meta.has_value() || xfer->aux_length > (*frame_meta)->size_bytes ||
                xfer->badge_or_offset > (*frame_meta)->size_bytes - xfer->aux_length) {
                return false;
            }
        } else if (xfer->aux_length != 0u) {
            return false;
        }

        auto const new_badge = frame_slice ? u64{0} : xfer->badge_or_offset;
        auto derived = src_cap->attenuate(xfer->rights_mask, new_badge);
        if (!derived.has_value()) {
            return false;
        }

        ecs_cap::QuotaId minted_quota{};
        if (new_badge != 0) {
            auto const session_q = derive_session_quota_locked(src_cap->quota);
            if (!session_q.has_value()) {
                return false;
            }
            minted_quota = *session_q;
            derived->quota = minted_quota;
        }

        auto const installed = dst_space->caps.insert_reclaiming(*derived, m_quotas);
        if (!installed.has_value()) {
            if (minted_quota.alive()) {
                auto _ = m_quotas.revoke(minted_quota);
                auto _ = m_quotas.reclaim_inactive();
            }
            return false;
        }

        cleanup = DelegatedCapCleanup{
            .dst_domain = dst_domain,
            .installed_slot = *installed,
            .minted_quota = minted_quota,
        };
        ::event_ring::CapTransferDesc delivered = *xfer;
        delivered.cap_slot = *installed;
        delivered.rights_mask = derived->rights;
        delivered.expected_kind = derived->kind;
        std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
        return true;
    }

    return false;
}

auto KernelRingEngine::detach_ring_from_endpoints_locked(RingId const dead_ring) noexcept -> void {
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

auto KernelRingEngine::unbind_actors_for_ring_locked(RingId const dead_ring) noexcept -> void {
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
    for (u32 s = 0; s < MAX_SESSIONS; ++s) {
        auto &pair = m_sessions[s];
        Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
        if ((pair.live_generation & 1u) == 0u) {
            continue;
        }
        for (auto &half: pair.halves) {
            if (half.open && half.bound_ring == dead_ring) {
                half.bound_ring = {};
                half.credit_reserved = false;
                half.armed = false;
            }
        }
    }
}

auto KernelRingEngine::drop_replies_for_ring_locked(RingId const dead_ring) noexcept -> void {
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
                ++rt.reply_gens[s];
            }
        }
    }
}

auto KernelRingEngine::sweep_all_locked(DoomedObjects &doomed) noexcept -> void {
    for (u32 d = 0; d < MAX_DOMAINS; ++d) {
        if (auto *const space = m_domain_spaces[d].load(std::memory_order_relaxed);
            space != nullptr) {
            auto _ = space->caps.sweep_revoked(m_quotas);
        }
    }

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
            if (!m_quotas.is_active(rt.reply_entries[s].quota)) {
                rt.reply_used_mask &= ~(u64{1} << s);
                ++rt.reply_gens[s];
            }
        }
    }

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
        for (u32 s = 0; s < MAX_SESSIONS; ++s) {
            auto &pair = m_sessions[s];
            Guard<sync::SpinLock, IrqSave> const s_guard{pair.lock};
            if ((pair.live_generation & 1u) == 0u) {
                continue;
            }
            for (auto &half: pair.halves) {
                if (half.open && half.bound_ring.alive() && half.bound_ring.index == idx) {
                    half.bound_ring = {};
                    half.credit_reserved = false;
                    half.armed = false;
                }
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
// Entangled Bidirectional Session Streams, Capability Transfer, and HandleTransfer
// =============================================================================

namespace {
    [[nodiscard]]
    constexpr auto is_legacy_ipc_object_type(ObjectType const type) noexcept -> bool {
        return type == ObjectType::Channel || type == ObjectType::Port ||
               type == ObjectType::Interrupt;
    }

    [[nodiscard]]
    constexpr auto compute_session_signals(u32 const queued_count, bool const peer_open) noexcept
        -> Signals {
        Signals sigs = Signals::None;
        if (queued_count > 0u) {
            sigs |= Signals::Readable;
        }
        if (peer_open) {
            sigs |= Signals::Writable;
        } else {
            sigs |= Signals::PeerClosed;
        }
        return sigs;
    }

    [[nodiscard]]
    auto make_session_cqe(u64 const badge, Signals const signals, u32 const queued) noexcept
        -> ::event_ring::CompletionEntry {
        ::event_ring::SessionReadyPayload const payload{
            .asserted_signals = std::to_underlying(signals),
            .queued_messages = queued,
            .reserved = 0,
        };
        ::event_ring::CompletionEntry cqe{
            .kind = ::event_ring::CompletionKind::SessionReady,
            .mode = ::event_ring::PayloadMode::Inline,
            .inline_size = sizeof(payload),
            .status = 0,
            .correlation_id = 0,
            .sender_badge = badge,
            .reply_token = {},
            .ordinal = 0,
        };
        std::memcpy(cqe.payload.data(), &payload, sizeof(payload));
        return cqe;
    }
} // namespace

KernelRingEngine::SessionEnvelope::~SessionEnvelope() {
    delete[] heap_bytes;
    delete[] items;
}

auto KernelRingEngine::allocate_session_pair(u32 *const pair_index_out, u32 *const gen_out) noexcept
    -> bool {
    u32 idx = 0;
    {
        Guard<sync::SpinLock, IrqSave> const pool_guard{m_session_pool_lock};
        if (m_session_free_top > 0u) {
            idx = m_session_free_stack[--m_session_free_top];
        } else if (m_session_bump < MAX_SESSIONS) {
            idx = m_session_bump++;
        } else {
            return false;
        }
    }
    auto &pair = m_sessions[idx];
    Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
    auto const next_odd = (pair.live_generation + 1u) | 1u;
    pair.live_generation = next_odd;
    for (auto &half: pair.halves) {
        half.open = true;
        half.credit_reserved = false;
        half.armed = false;
        half.queued_count = 0;
        half.sync_waiters = 0;
        half.head = nullptr;
        half.tail = nullptr;
        half.bound_ring = {};
        half.session_badge = 0;
        half.watched_signals = Signals::None;
        half.read_wake_event.unsignal();
    }
    *pair_index_out = idx;
    *gen_out = next_odd;
    return true;
}

auto KernelRingEngine::free_session_pair(u32 const pair_index) noexcept -> void {
    if (pair_index >= MAX_SESSIONS) {
        return;
    }
    Guard<sync::SpinLock, IrqSave> const pool_guard{m_session_pool_lock};
    if (m_session_free_top < MAX_SESSIONS) {
        m_session_free_stack[m_session_free_top++] = pair_index;
    }
}

auto KernelRingEngine::dispose_session_envelopes(SessionEnvelope *head) noexcept -> void {
    // Iterative worklist prevents kernel stack overflow when unread session envelopes contain
    // nested Session capabilities that themselves hold unread envelopes.
    while (head != nullptr) {
        auto *env = head;
        head = head->next;
        env->next = nullptr;

        for (u32 i = 0; i < env->num_items; ++i) {
            auto &item = env->items[i];
            if (item.is_cap) {
                release_extracted_cap(item.cap());
            } else {
                item.handle.reset();
            }
        }
        delete env;
    }
}

auto KernelRingEngine::close_session_half_collect(u32 const entity_index,
                                                  u32 const entity_generation,
                                                  SessionEnvelope **const doomed_list_io) noexcept
    -> void {
    auto const pair_idx = session_pair_index(entity_index);
    auto const side = session_side_index(entity_index);
    if (pair_idx >= MAX_SESSIONS) {
        return;
    }

    auto &pair = m_sessions[pair_idx];
    SessionEnvelope *doomed_inbox = nullptr;
    SessionEnvelope *doomed_tail = nullptr;
    RingId release_ring{};
    bool had_credit = false;
    RingId notify_peer_ring{};
    ::event_ring::CompletionEntry peer_cqe{};
    bool post_peer_cqe = false;
    bool recycle_pair = false;

    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{pair.lock};
        if (pair.live_generation != entity_generation) {
            return;
        }
        auto &self = pair.halves[side];
        auto &peer = pair.halves[side ^ 1u];
        if (!self.open) {
            return;
        }

        self.open = false;
        doomed_inbox = self.head;
        doomed_tail = self.tail;
        self.head = nullptr;
        self.tail = nullptr;
        self.queued_count = 0;
        release_ring = self.bound_ring;
        had_credit = self.credit_reserved;
        self.bound_ring = {};
        self.credit_reserved = false;
        self.armed = false;
        if (self.sync_waiters > 0u) {
            self.read_wake_event.signal();
        }

        if (peer.open) {
            if (peer.sync_waiters > 0u) {
                peer.read_wake_event.signal();
            }
            if (peer.armed && peer.credit_reserved && peer.bound_ring.alive()) {
                auto const now = compute_session_signals(peer.queued_count, /*peer_open=*/false);
                if ((now & peer.watched_signals) != Signals::None) {
                    peer.armed = false;
                    notify_peer_ring = peer.bound_ring;
                    peer_cqe = make_session_cqe(peer.session_badge, now, peer.queued_count);
                    post_peer_cqe = true;
                }
            }
        } else {
            pair.live_generation = (pair.live_generation + 1u) & ~1u;
            recycle_pair = true;
        }
    }

    if (post_peer_cqe && notify_peer_ring.alive()) {
        auto _ = push_cqe_to_ring(notify_peer_ring, peer_cqe, /*use_reserved_async=*/true,
                                  /*consume_reserved_async=*/false);
    }
    if (had_credit && release_ring.alive()) {
        release_async_slot(release_ring);
    }
    if (recycle_pair) {
        free_session_pair(pair_idx);
    }
    if (doomed_inbox != nullptr) {
        if (doomed_list_io != nullptr) {
            doomed_tail->next = *doomed_list_io;
            *doomed_list_io = doomed_inbox;
        } else {
            dispose_session_envelopes(doomed_inbox);
        }
    }
}

auto KernelRingEngine::close_session_half(u32 const entity_index,
                                          u32 const entity_generation) noexcept -> void {
    close_session_half_collect(entity_index, entity_generation, nullptr);
}

auto KernelRingEngine::create_session(KoId const domain_koid, SessionCreateOptions const options,
                                      ours::Uandle *const out0, ours::Uandle *const out1,
                                      u64 *const token_io) -> Status {
    if (domain_koid == 0 || options != SessionCreateOptions::None || out0 == nullptr ||
        out1 == nullptr) {
        return Status::InvArgs;
    }

    auto *space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        Guard guard{m_lock};
        auto const dom = ensure_domain_locked(domain_koid, token_io);
        if (!dom.has_value()) {
            return dom.error();
        }
        space = m_domain_spaces[dom->index].load(std::memory_order_relaxed);
    }
    if (space == nullptr) {
        return Status::InternalError;
    }
    auto const quota = unpack_quota_id(space->packed_root_quota.load(std::memory_order_acquire));

    u32 pair_idx = 0;
    u32 gen = 0;
    if (!allocate_session_pair(&pair_idx, &gen)) {
        return Status::NoResource;
    }

    auto const rights = to_ecs_rights(SESSION_DEFAULT_RIGHTS);
    auto const cap0 = ecs_cap::Capability::make(ecs_cap::PrimitiveKind::Session, rights,
                                                pack_session_entity(pair_idx, 0u), gen, quota, 0);
    auto const cap1 = ecs_cap::Capability::make(ecs_cap::PrimitiveKind::Session, rights,
                                                pack_session_entity(pair_idx, 1u), gen, quota, 0);

    auto const slot0 = space->caps.insert_reclaiming(cap0, m_quotas);
    if (!slot0.has_value()) {
        close_session_half(pack_session_entity(pair_idx, 0u), gen);
        close_session_half(pack_session_entity(pair_idx, 1u), gen);
        return to_status(slot0.error());
    }
    auto const slot1 = space->caps.insert_reclaiming(cap1, m_quotas);
    if (!slot1.has_value()) {
        auto _ = space->caps.remove(*slot0);
        close_session_half(pack_session_entity(pair_idx, 0u), gen);
        close_session_half(pack_session_entity(pair_idx, 1u), gen);
        return to_status(slot1.error());
    }

    *out0 = ours::cap_to_uandle(::event_ring::token_from_slot(*slot0));
    *out1 = ours::cap_to_uandle(::event_ring::token_from_slot(*slot1));
    return Status::Ok;
}

auto KernelRingEngine::enqueue_session_envelope(u32 const sender_entity_index,
                                                u32 const entity_generation,
                                                SessionEnvelope *const env) noexcept -> Status {
    auto const pair_idx = session_pair_index(sender_entity_index);
    auto const side = session_side_index(sender_entity_index);
    if (pair_idx >= MAX_SESSIONS) {
        dispose_session_envelopes(env);
        return Status::BadHandle;
    }

    auto &pair = m_sessions[pair_idx];
    RingId notify_ring{};
    ::event_ring::CompletionEntry cqe{};
    bool post_cqe = false;

    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{pair.lock};
        if (pair.live_generation != entity_generation || !pair.halves[side].open) {
            // Release lock before disposing envelope.
        } else {
            auto &peer = pair.halves[side ^ 1u];
            if (!peer.open) {
                // Drop lock and dispose envelope below.
                goto peer_closed;
            }
            if (peer.queued_count >= MAX_SESSION_MESSAGES) {
                goto queue_full;
            }
            env->next = nullptr;
            if (peer.tail != nullptr) {
                peer.tail->next = env;
            } else {
                peer.head = env;
            }
            peer.tail = env;
            ++peer.queued_count;

            if (peer.sync_waiters > 0u) {
                peer.read_wake_event.signal();
            }
            if (peer.armed && peer.credit_reserved && peer.bound_ring.alive()) {
                auto const now = compute_session_signals(peer.queued_count, /*peer_open=*/true);
                if ((now & peer.watched_signals) != Signals::None) {
                    peer.armed = false;
                    notify_ring = peer.bound_ring;
                    cqe = make_session_cqe(peer.session_badge, now, peer.queued_count);
                    post_cqe = true;
                }
            }
            goto delivered;
        }
    }
    dispose_session_envelopes(env);
    return Status::BadHandle;

peer_closed:
    dispose_session_envelopes(env);
    return Status::PeerClosed;

queue_full:
    dispose_session_envelopes(env);
    return Status::ShouldWait;

delivered:
    if (post_cqe && notify_ring.alive()) {
        auto _ = push_cqe_to_ring(notify_ring, cqe, /*use_reserved_async=*/true,
                                  /*consume_reserved_async=*/false);
    }
    return Status::Ok;
}

auto KernelRingEngine::create_kernel_bootstrap_session(
    KoId const target_koid, ustl::Arc<object::HandleTable> target_table, void const *const bytes,
    u32 const num_bytes, ustl::Box<object::Handle> *const handles, u32 const num_handles,
    ours::Uandle *const target_session_out) -> Status {
    if (target_koid == 0 || target_session_out == nullptr) {
        return Status::InvArgs;
    }
    if (num_bytes > SESSION_MAX_MSG_BYTES || num_handles > SESSION_MAX_MSG_HANDLES) {
        return Status::OutOfRange;
    }

    auto *env = new (mm::ALLOC_KERNEL) SessionEnvelope{};
    if (env == nullptr) {
        return Status::NoMemory;
    }
    if (num_bytes > SessionEnvelope::INLINE_BYTES) {
        env->heap_bytes = new (mm::ALLOC_KERNEL) u8[num_bytes];
        if (env->heap_bytes == nullptr) {
            delete env;
            return Status::NoMemory;
        }
    }
    if (num_handles > 0u) {
        env->items = new (mm::ALLOC_KERNEL) SessionItem[num_handles];
        if (env->items == nullptr) {
            delete env;
            return Status::NoMemory;
        }
    }

    env->num_bytes = num_bytes;
    if (num_bytes > 0u && bytes != nullptr) {
        std::memcpy(env->data(), bytes, num_bytes);
    }
    env->num_items = num_handles;
    for (u32 i = 0; i < num_handles; ++i) {
        env->items[i].is_cap = false;
        env->items[i].handle = ustl::move(handles[i]);
    }

    DomainCapSpace *dst_space = nullptr;
    ecs_cap::QuotaId dst_quota{};
    {
        Guard guard{m_lock};
        auto const dom = ensure_domain_locked(target_koid, nullptr, ustl::move(target_table));
        if (!dom.has_value()) {
            dispose_session_envelopes(env);
            return dom.error();
        }
        dst_space = m_domain_spaces[dom->index].load(std::memory_order_relaxed);
        dst_quota = unpack_quota_id(dst_space->packed_root_quota.load(std::memory_order_relaxed));
    }

    u32 pair_idx = 0;
    u32 gen = 0;
    if (!allocate_session_pair(&pair_idx, &gen)) {
        dispose_session_envelopes(env);
        return Status::NoResource;
    }

    auto const writer_entity = pack_session_entity(pair_idx, 0u);
    auto const reader_entity = pack_session_entity(pair_idx, 1u);
    if (auto const st = enqueue_session_envelope(writer_entity, gen, env); st != Status::Ok) {
        close_session_half(writer_entity, gen);
        close_session_half(reader_entity, gen);
        return st;
    }
    // Close the kernel writer half so the process sees its single bootstrap message followed by
    // PeerClosed.
    close_session_half(writer_entity, gen);

    auto const reader_cap = ecs_cap::Capability::make(ecs_cap::PrimitiveKind::Session,
                                                      to_ecs_rights(SESSION_DEFAULT_RIGHTS),
                                                      reader_entity, gen, dst_quota, 0);
    auto const slot = dst_space->caps.insert_reclaiming(reader_cap, m_quotas);
    if (!slot.has_value()) {
        close_session_half(reader_entity, gen);
        return to_status(slot.error());
    }
    *target_session_out = ours::cap_to_uandle(::event_ring::token_from_slot(*slot));
    return Status::Ok;
}

auto KernelRingEngine::validate_session_cap(KoId const domain_koid, ours::Uandle const session,
                                            CapRights const required, u64 *const token_io)
    -> Status {
    if (!ours::is_cap_uandle(session)) {
        return Status::BadHandle;
    }
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const slot = ::event_ring::slot_from_token(ours::uandle_to_cap(session));
    auto const resolved = space->caps.resolve(slot, ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::Session) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(resolved->rights, to_ecs_rights(required))) {
        return Status::AccessDenied;
    }
    auto const pair_idx = session_pair_index(resolved->entity_index);
    auto const side = session_side_index(resolved->entity_index);
    if (pair_idx >= MAX_SESSIONS) {
        return Status::BadHandle;
    }
    auto &pair = m_sessions[pair_idx];
    Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
    if (pair.live_generation != resolved->entity_generation || !pair.halves[side].open) {
        return Status::BadHandle;
    }
    return Status::Ok;
}

auto KernelRingEngine::extract_cap_for_transfer(KoId const domain_koid, CapToken const cap_tok,
                                                ecs_cap::Capability *const out_cap,
                                                bool *const out_had_grant, u64 *const token_io)
    -> Status {
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const removed = space->caps.remove(::event_ring::slot_from_token(cap_tok));
    if (!removed.has_value()) {
        return to_status(removed.error());
    }
    if (!m_quotas.is_active(removed->quota)) {
        if (removed->kind == ecs_cap::PrimitiveKind::Session &&
            ecs_cap::has_all(removed->rights, ecs_cap::Rights::Manage)) {
            close_session_half(removed->entity_index, removed->entity_generation);
        }
        return Status::BadHandle;
    }
    *out_had_grant = ecs_cap::has_all(removed->rights, ecs_cap::Rights::Grant);
    *out_cap = *removed;
    return Status::Ok;
}

auto KernelRingEngine::install_extracted_cap(KoId const dst_domain_koid,
                                             ustl::Arc<object::HandleTable> dst_table,
                                             ecs_cap::Capability const &cap,
                                             CapToken *const out_cap, u64 *const dst_token_io)
    -> Status {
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

    ecs_cap::Capability to_install = cap;
    if (to_install.kind == ecs_cap::PrimitiveKind::Session) {
        to_install.quota =
            unpack_quota_id(dst_space->packed_root_quota.load(std::memory_order_acquire));
    }
    auto const slot = dst_space->caps.insert_reclaiming(to_install, m_quotas);
    if (!slot.has_value()) {
        return to_status(slot.error());
    }
    *out_cap = ::event_ring::token_from_slot(*slot);
    return Status::Ok;
}

auto KernelRingEngine::release_extracted_cap(ecs_cap::Capability const &cap) noexcept -> void {
    if (!ecs_cap::has_all(cap.rights, ecs_cap::Rights::Manage)) {
        return;
    }
    if (cap.kind == ecs_cap::PrimitiveKind::Session) {
        close_session_half(cap.entity_index, cap.entity_generation);
        return;
    }
    DoomedObjects doomed{};
    Guard guard{m_lock};
    switch (cap.kind) {
        case ecs_cap::PrimitiveKind::EventRing: {
            RingId const ring_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (m_rings.destroy(m_quotas, ring_id).has_value()) {
                detach_ring_from_endpoints_locked(ring_id);
                teardown_ring_runtime(ring_id.index);
                unbind_actors_for_ring_locked(ring_id);
                drop_replies_for_ring_locked(ring_id);
                if (m_ring_vmos[ring_id.index]) {
                    doomed.push_vmo(std::move(m_ring_vmos[ring_id.index]));
                }
            }
            break;
        }
        case ecs_cap::PrimitiveKind::Endpoint: {
            EndpointId const ep_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (m_endpoints.destroy(m_quotas, ep_id).has_value()) {
                teardown_endpoint_runtime(ep_id.index);
            }
            break;
        }
        case ecs_cap::PrimitiveKind::FrameObject: {
            FrameId const frame_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (m_frames.destroy(m_quotas, frame_id).has_value() && m_frame_vmos[frame_id.index]) {
                doomed.push_vmo(std::move(m_frame_vmos[frame_id.index]));
            }
            break;
        }
        case ecs_cap::PrimitiveKind::HwToken: {
            HwTokenId const hw_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (m_hw_tokens.destroy(m_quotas, hw_id).has_value()) {
                teardown_hw_token_runtime(hw_id.index);
            }
            break;
        }
        case ecs_cap::PrimitiveKind::TimerToken: {
            TimerId const tm_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (m_timers.destroy(m_quotas, tm_id).has_value()) {
                teardown_timer_runtime(tm_id.index);
            }
            break;
        }
        case ecs_cap::PrimitiveKind::SignalToken: {
            SignalId const sig_id{.index = cap.entity_index, .generation = cap.entity_generation};
            if (m_signals.destroy(m_quotas, sig_id).has_value()) {
                teardown_signal_runtime(sig_id.index, doomed);
            }
            break;
        }
        default:
            break;
    }
}

auto KernelRingEngine::write_session_user(object::ProcessDispatcher &caller,
                                          ours::Uandle const session,
                                          SessionWriteOptions const options,
                                          user_copy::UserInPtr<u8 const> const bytes,
                                          u32 const num_bytes,
                                          user_copy::UserInPtr<ours::Uandle const> const handles,
                                          u32 const num_handles) -> Status {
    if (num_handles > SESSION_MAX_MSG_HANDLES) {
        return Status::OutOfRange;
    }
    ours::Uandle values[SESSION_MAX_MSG_HANDLES]{};
    if (num_handles > 0u) {
        if (auto const st = handles.copy_array_from_user(values, num_handles); st != Status::Ok) {
            return st;
        }
    }

    auto const domain_koid = caller.koid();
    auto const before_tok = caller.sandbox_token();
    auto cached_tok = before_tok;
    auto *const space = resolve_domain_fast(domain_koid, &cached_tok);
    if (cached_tok != 0 && cached_tok != before_tok) {
        caller.set_sandbox_token(cached_tok);
    }

    // Resolve the target session capability BEFORE extracting handles so transferring `session`
    // over itself is caught (`Status::NotSupported`) while still consuming all passed handles!
    Status session_status = Status::BadHandle;
    ecs_cap::Capability sess_cap{};
    if (ours::is_cap_uandle(session) && space != nullptr) {
        auto const res = space->caps.resolve(
            ::event_ring::slot_from_token(ours::uandle_to_cap(session)), ecs_cap::Rights::None);
        if (!res.has_value()) {
            session_status = to_status(res.error());
        } else if (!m_quotas.is_active(res->quota)) {
            session_status = Status::BadHandle;
        } else if (res->kind != ecs_cap::PrimitiveKind::Session) {
            session_status = Status::BadType;
        } else if (!ecs_cap::has_all(res->rights, ecs_cap::Rights::Send)) {
            session_status = Status::AccessDenied;
        } else {
            sess_cap = *res;
            session_status = Status::Ok;
        }
    } else if (!ours::is_cap_uandle(session) && session != ours::Uandle::Invalid) {
        // Distinguish a valid non-Session kernel HandleTable object (`BadType`) from `BadHandle`.
        ustl::Arc<object::Dispatcher> disp;
        Rights h_rights = Rights::None;
        if (caller.handle_table().get_untyped(session, &disp, &h_rights) == Status::Ok) {
            session_status = Status::BadType;
        }
    }

    auto *env = new (mm::ALLOC_KERNEL) SessionEnvelope{};
    if (env == nullptr) {
        return Status::NoMemory;
    }
    if (num_handles > 0u) {
        env->items = new (mm::ALLOC_KERNEL) SessionItem[num_handles];
        if (env->items == nullptr) {
            delete env;
            return Status::NoMemory;
        }
        env->num_items = num_handles;
    }

    // Consume every passed handle from the caller's tables unconditionally after copying `values`,
    // writing directly into `env->items` so zero large SessionItem arrays sit on the kernel stack.
    Status extract_status = Status::Ok;
    auto &htable = caller.handle_table();
    for (u32 i = 0; i < num_handles; ++i) {
        auto const h = values[i];
        if (h == ours::Uandle::Invalid) {
            if (extract_status == Status::Ok) {
                extract_status = Status::BadHandle;
            }
            continue;
        }
        if (ours::is_cap_uandle(h)) {
            bool const is_self = (session_status == Status::Ok && h == session);
            ecs_cap::Capability extracted{};
            bool had_grant = false;
            auto const st = extract_cap_for_transfer(domain_koid, ours::uandle_to_cap(h),
                                                     &extracted, &had_grant, &cached_tok);
            if (st != Status::Ok) {
                if (extract_status == Status::Ok) {
                    extract_status = st;
                }
                continue;
            }
            env->items[i].is_cap = true;
            env->items[i].set_cap(extracted);
            if (is_self) {
                if (extract_status == Status::Ok) {
                    extract_status = Status::NotSupported;
                }
            } else if (!had_grant && extract_status == Status::Ok) {
                extract_status = Status::AccessDenied;
            }
        } else {
            auto removed = htable.remove(h);
            if (!removed) {
                if (extract_status == Status::Ok) {
                    extract_status = Status::BadHandle;
                }
                continue;
            }
            bool const bad_legacy = is_legacy_ipc_object_type(removed->dispatcher()->type());
            bool const has_xfer = removed->has_rights(Rights::Transfer);
            env->items[i].is_cap = false;
            env->items[i].handle = ustl::move(removed);
            if (bad_legacy) {
                if (extract_status == Status::Ok) {
                    extract_status = Status::NotSupported;
                }
            } else if (!has_xfer && extract_status == Status::Ok) {
                extract_status = Status::AccessDenied;
            }
        }
    }

    if (session_status != Status::Ok) {
        dispose_session_envelopes(env);
        return session_status;
    }
    if (options != SessionWriteOptions::None) {
        dispose_session_envelopes(env);
        return Status::InvArgs;
    }
    if (extract_status != Status::Ok) {
        dispose_session_envelopes(env);
        return extract_status;
    }
    if (num_bytes > SESSION_MAX_MSG_BYTES) {
        dispose_session_envelopes(env);
        return Status::OutOfRange;
    }

    if (num_bytes > SessionEnvelope::INLINE_BYTES) {
        env->heap_bytes = new (mm::ALLOC_KERNEL) u8[num_bytes];
        if (env->heap_bytes == nullptr) {
            dispose_session_envelopes(env);
            return Status::NoMemory;
        }
    }
    if (num_bytes > 0u) {
        if (auto const copy_st = bytes.copy_array_from_user(env->data(), num_bytes);
            copy_st != Status::Ok) {
            dispose_session_envelopes(env);
            return copy_st;
        }
    }
    env->num_bytes = num_bytes;

    return enqueue_session_envelope(sess_cap.entity_index, sess_cap.entity_generation, env);
}

auto KernelRingEngine::read_session_user(
    object::ProcessDispatcher &caller, ours::Uandle const session, SessionReadOptions const options,
    Instant const deadline, user_copy::UserOutPtr<u8> const bytes,
    user_copy::UserOutPtr<ours::Uandle> const handles, u32 const max_bytes, u32 const max_handles,
    u32 *const actual_bytes, u32 *const actual_handles) -> Status {
    auto const domain_koid = caller.koid();
    auto const before_tok = caller.sandbox_token();
    auto cached_tok = before_tok;
    auto *const space = resolve_domain_fast(domain_koid, &cached_tok);
    if (cached_tok != 0 && cached_tok != before_tok) {
        caller.set_sandbox_token(cached_tok);
    }

    if (!ours::is_cap_uandle(session)) {
        ustl::Arc<object::Dispatcher> disp;
        Rights h_rights = Rights::None;
        if (session != ours::Uandle::Invalid &&
            caller.handle_table().get_untyped(session, &disp, &h_rights) == Status::Ok) {
            return Status::BadType;
        }
        return Status::BadHandle;
    }
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const slot = ::event_ring::slot_from_token(ours::uandle_to_cap(session));
    auto const resolved = space->caps.resolve(slot, ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::Session) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(resolved->rights, ecs_cap::Rights::Receive)) {
        return Status::AccessDenied;
    }

    auto const pair_idx = session_pair_index(resolved->entity_index);
    auto const side = session_side_index(resolved->entity_index);
    if (pair_idx >= MAX_SESSIONS) {
        return Status::BadHandle;
    }
    auto &pair = m_sessions[pair_idx];
    bool const should_wait = !!(options & SessionReadOptions::Wait);
    bool const discard = !!(options & SessionReadOptions::Discard);
    auto const wait_deadline = to_kernel_deadline(deadline);

    SessionEnvelope *dequeued = nullptr;
    Status wait_result = Status::Ok;

    for (;;) {
        {
            Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
            if (pair.live_generation != resolved->entity_generation || !pair.halves[side].open) {
                return Status::BadHandle;
            }
            auto &self = pair.halves[side];
            auto const &peer = pair.halves[side ^ 1u];

            if (self.head != nullptr) {
                auto *front = self.head;
                *actual_bytes = front->num_bytes;
                *actual_handles = front->num_items;
                if (front->num_bytes > max_bytes || front->num_items > max_handles) {
                    if (discard) {
                        self.head = front->next;
                        if (self.head == nullptr) {
                            self.tail = nullptr;
                        }
                        --self.queued_count;
                        front->next = nullptr;
                        dequeued = front;
                    }
                    wait_result = Status::BufferTooSmall;
                    break;
                }
                self.head = front->next;
                if (self.head == nullptr) {
                    self.tail = nullptr;
                }
                --self.queued_count;
                front->next = nullptr;
                dequeued = front;
                wait_result = Status::Ok;
                break;
            }

            if (!peer.open) {
                return Status::PeerClosed;
            }
            if (!should_wait) {
                return Status::ShouldWait;
            }
            if (deadline <= 0) {
                return Status::TimeOut;
            }
            ++self.sync_waiters;
            self.read_wake_event.unsignal();
        }

        auto const st = pair.halves[side].read_wake_event.wait(wait_deadline);
        {
            Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
            if (pair.halves[side].sync_waiters > 0u) {
                --pair.halves[side].sync_waiters;
            }
        }
        if (st != Status::Ok) {
            return st;
        }
    }

    if (wait_result == Status::BufferTooSmall) {
        if (dequeued != nullptr) {
            dispose_session_envelopes(dequeued);
        }
        return Status::BufferTooSmall;
    }

    // Copy message bytes out outside all locks.
    if (dequeued->num_bytes > 0u) {
        if (auto const copy_st = bytes.copy_array_to_user(dequeued->data(), dequeued->num_bytes);
            copy_st != Status::Ok) {
            dispose_session_envelopes(dequeued);
            return copy_st;
        }
    }

    auto const count = dequeued->num_items;
    if (count == 0u) {
        delete dequeued;
        return Status::Ok;
    }

    // Install capabilities first (recording slots for rollback if user handle-array copy faults),
    // compute HandleTable values without installing handles yet, copy array to user, and only then
    // commit HandleTable additions.
    ours::Uandle out_values[SESSION_MAX_MSG_HANDLES]{};
    ecs_cap::CapSlotId installed_caps[SESSION_MAX_MSG_HANDLES]{};
    auto &htable = caller.handle_table();
    auto const dst_quota =
        unpack_quota_id(space->packed_root_quota.load(std::memory_order_acquire));

    for (u32 i = 0; i < count; ++i) {
        auto &item = dequeued->items[i];
        if (item.is_cap) {
            ecs_cap::Capability to_install = item.cap();
            if (to_install.kind == ecs_cap::PrimitiveKind::Session) {
                to_install.quota = dst_quota;
            }
            auto const ins = space->caps.insert_reclaiming(to_install, m_quotas);
            if (!ins.has_value()) {
                for (u32 r = 0; r < i; ++r) {
                    if (installed_caps[r].alive()) {
                        if (auto const rem = space->caps.remove(installed_caps[r]);
                            rem.has_value()) {
                            release_extracted_cap(*rem);
                        }
                    }
                }
                for (u32 r = i; r < count; ++r) {
                    if (dequeued->items[r].is_cap) {
                        release_extracted_cap(dequeued->items[r].cap());
                        dequeued->items[r].is_cap = false;
                    }
                }
                dispose_session_envelopes(dequeued);
                return to_status(ins.error());
            }
            installed_caps[i] = *ins;
            item.is_cap = false;
            out_values[i] = ours::cap_to_uandle(::event_ring::token_from_slot(*ins));
        } else {
            out_values[i] = htable.value_of(*item.handle);
        }
    }

    if (auto const copy_st = handles.copy_array_to_user(out_values, count); copy_st != Status::Ok) {
        for (u32 r = 0; r < count; ++r) {
            if (installed_caps[r].alive()) {
                if (auto const rem = space->caps.remove(installed_caps[r]); rem.has_value()) {
                    release_extracted_cap(*rem);
                }
            }
        }
        dispose_session_envelopes(dequeued);
        return copy_st;
    }

    for (u32 i = 0; i < count; ++i) {
        if (dequeued->items[i].handle) {
            auto _ = htable.add(ustl::move(dequeued->items[i].handle));
        }
    }
    delete dequeued;
    return Status::Ok;
}

auto KernelRingEngine::call_session_user(object::ProcessDispatcher &caller,
                                         ours::Uandle const session,
                                         SessionCallOptions const options, Instant const deadline,
                                         SessionCallArgs const &args, u32 *const actual_bytes,
                                         u32 *const actual_handles) -> Status {
    if (options != SessionCallOptions::None) {
        auto cached_tok = caller.sandbox_token();
        if (auto const st = validate_session_cap(caller.koid(), session,
                                                 CapRights::Send | CapRights::Receive, &cached_tok);
            st != Status::Ok) {
            return st;
        }
        return Status::InvArgs;
    }
    // Verify Receive permission up front before consuming outgoing handles.
    {
        auto const before_tok = caller.sandbox_token();
        auto cached_tok = before_tok;
        if (auto const st = validate_session_cap(caller.koid(), session,
                                                 CapRights::Send | CapRights::Receive, &cached_tok);
            st != Status::Ok) {
            if (!ours::is_cap_uandle(session) && session != ours::Uandle::Invalid) {
                ustl::Arc<object::Dispatcher> disp;
                Rights h_rights = Rights::None;
                if (caller.handle_table().get_untyped(session, &disp, &h_rights) == Status::Ok) {
                    return Status::BadType;
                }
            }
            return st;
        }
        if (cached_tok != 0 && cached_tok != before_tok) {
            caller.set_sandbox_token(cached_tok);
        }
    }

    user_copy::UserInPtr<u8 const> const wr_bytes{
        ours::VirtAddr{reinterpret_cast<usize>(args.wr_bytes)}};
    user_copy::UserInPtr<ours::Uandle const> const wr_handles{
        ours::VirtAddr{reinterpret_cast<usize>(args.wr_handles)}};
    auto const written = write_session_user(caller, session, SessionWriteOptions::None, wr_bytes,
                                            args.wr_num_bytes, wr_handles, args.wr_num_handles);
    // If the peer closed after queuing an epitaph (e.g. init rejecting a route with AccessDenied /
    // NotFound), `write_session_user` answers `PeerClosed`: still proceed to `read_session_user` so
    // the caller reads the queued epitaph or receives `PeerClosed` if empty.
    if (written != Status::Ok && written != Status::PeerClosed) {
        return written;
    }

    user_copy::UserOutPtr<u8> const rd_bytes{
        ours::VirtAddr{reinterpret_cast<usize>(args.rd_bytes)}};
    user_copy::UserOutPtr<ours::Uandle> const rd_handles{
        ours::VirtAddr{reinterpret_cast<usize>(args.rd_handles)}};
    return read_session_user(caller, session, SessionReadOptions::Wait, deadline, rd_bytes,
                             rd_handles, args.rd_num_bytes, args.rd_num_handles, actual_bytes,
                             actual_handles);
}

auto KernelRingEngine::wait_session_one(KoId const domain_koid, CapToken const session_cap,
                                        Signals const signals, Instant const deadline,
                                        Signals *const observed_out, u64 *const token_io)
    -> Status {
    auto *const space = resolve_domain_fast(domain_koid, token_io);
    if (space == nullptr) {
        return Status::BadHandle;
    }
    auto const resolved =
        space->caps.resolve(::event_ring::slot_from_token(session_cap), ecs_cap::Rights::None);
    if (!resolved.has_value()) {
        return to_status(resolved.error());
    }
    if (!m_quotas.is_active(resolved->quota)) {
        return Status::BadHandle;
    }
    if (resolved->kind != ecs_cap::PrimitiveKind::Session) {
        return Status::BadType;
    }
    if (!ecs_cap::has_all(resolved->rights, ecs_cap::Rights::Receive)) {
        return Status::AccessDenied;
    }

    auto const pair_idx = session_pair_index(resolved->entity_index);
    auto const side = session_side_index(resolved->entity_index);
    if (pair_idx >= MAX_SESSIONS) {
        return Status::BadHandle;
    }
    auto &pair = m_sessions[pair_idx];
    auto const wait_deadline = to_kernel_deadline(deadline);

    for (;;) {
        {
            Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
            if (pair.live_generation != resolved->entity_generation || !pair.halves[side].open) {
                if (observed_out != nullptr) {
                    *observed_out = Signals::HandleClosed;
                }
                return Status::Cancelled;
            }
            auto &self = pair.halves[side];
            auto const &peer = pair.halves[side ^ 1u];
            auto const now = compute_session_signals(self.queued_count, peer.open);
            if (observed_out != nullptr) {
                *observed_out = now;
            }
            if ((now & signals) != Signals::None) {
                return Status::Ok;
            }
            if (deadline <= 0) {
                return Status::TimeOut;
            }
            ++self.sync_waiters;
            self.read_wake_event.unsignal();
        }

        auto const st = pair.halves[side].read_wake_event.wait(wait_deadline);
        {
            Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
            if (pair.halves[side].sync_waiters > 0u) {
                --pair.halves[side].sync_waiters;
            }
            if (observed_out != nullptr && pair.live_generation == resolved->entity_generation &&
                pair.halves[side].open) {
                *observed_out = compute_session_signals(pair.halves[side].queued_count,
                                                        pair.halves[side ^ 1u].open);
            }
        }
        if (st != Status::Ok) {
            return st;
        }
    }
}

auto KernelRingEngine::route_session_op(DomainCapSpace &sender_space,
                                        ecs_cap::Capability const &sess_cap,
                                        ::event_ring::SubmissionEntry const &sqe) noexcept -> bool {
    if (sqe.op != ::event_ring::SubmissionOp::OneWay ||
        !ecs_cap::has_all(sess_cap.rights, ecs_cap::Rights::Receive) ||
        !m_quotas.is_active(sess_cap.quota)) {
        return false;
    }
    auto const pair_idx = session_pair_index(sess_cap.entity_index);
    auto const side = session_side_index(sess_cap.entity_index);
    if (pair_idx >= MAX_SESSIONS) {
        return false;
    }
    auto &pair = m_sessions[pair_idx];
    auto const op = static_cast<::event_ring::SessionOp>(sqe.ordinal);

    if (op == ::event_ring::SessionOp::Unbind) {
        RingId old_ring{};
        bool had_credit = false;
        {
            Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
            if (pair.live_generation != sess_cap.entity_generation || !pair.halves[side].open) {
                return false;
            }
            auto &self = pair.halves[side];
            old_ring = self.bound_ring;
            had_credit = self.credit_reserved;
            self.bound_ring = {};
            self.session_badge = 0;
            self.watched_signals = Signals::None;
            self.credit_reserved = false;
            self.armed = false;
        }
        if (had_credit && old_ring.alive()) {
            release_async_slot(old_ring);
        }
        return true;
    }

    if (op == ::event_ring::SessionOp::Bind || op == ::event_ring::SessionOp::Rearm) {
        auto const bind_req = sqe.read_inline<::event_ring::SessionBindPayload>();
        if (!bind_req.has_value() || bind_req->reserved != 0u || bind_req->trigger_signals == 0u) {
            return false;
        }
        auto const target_ring_cap =
            sender_space.caps.resolve(sqe.aux_slot, ecs_cap::Rights::Receive);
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
        auto const watched = static_cast<Signals>(bind_req->trigger_signals);

        if (op == ::event_ring::SessionOp::Rearm) {
            ::event_ring::CompletionEntry cqe{};
            bool post_now = false;
            {
                Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{pair.lock};
                if (pair.live_generation != sess_cap.entity_generation || !pair.halves[side].open) {
                    return false;
                }
                auto &self = pair.halves[side];
                auto const &peer = pair.halves[side ^ 1u];
                if (!self.credit_reserved || self.bound_ring != target_ring) {
                    return false;
                }
                self.session_badge = bind_req->session_badge;
                self.watched_signals = watched;
                auto const now = compute_session_signals(self.queued_count, peer.open);
                if ((now & watched) != Signals::None) {
                    self.armed = false;
                    cqe = make_session_cqe(self.session_badge, now, self.queued_count);
                    post_now = true;
                } else {
                    self.armed = true;
                }
            }
            if (post_now) {
                return push_cqe_to_ring(target_ring, cqe, /*use_reserved_async=*/true,
                                        /*consume_reserved_async=*/false) == Status::Ok;
            }
            return true;
        }

        // SessionOp::Bind: release any prior binding credit first, then reserve a fresh credit on
        // `target_ring`.
        RingId old_ring{};
        bool had_old_credit = false;
        {
            Guard<sync::SpinLock, IrqSave> const guard{pair.lock};
            if (pair.live_generation != sess_cap.entity_generation || !pair.halves[side].open) {
                return false;
            }
            auto &self = pair.halves[side];
            old_ring = self.bound_ring;
            had_old_credit = self.credit_reserved;
            self.bound_ring = {};
            self.credit_reserved = false;
            self.armed = false;
        }
        if (had_old_credit && old_ring.alive()) {
            release_async_slot(old_ring);
        }
        if (!reserve_async_slot(target_ring)) {
            return false;
        }

        ::event_ring::CompletionEntry cqe{};
        bool post_now = false;
        bool release_new = false;
        {
            Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{pair.lock};
            if (pair.live_generation != sess_cap.entity_generation || !pair.halves[side].open) {
                release_new = true;
            } else {
                auto &self = pair.halves[side];
                auto const &peer = pair.halves[side ^ 1u];
                self.bound_ring = target_ring;
                self.session_badge = bind_req->session_badge;
                self.watched_signals = watched;
                self.credit_reserved = true;
                auto const now = compute_session_signals(self.queued_count, peer.open);
                if ((now & watched) != Signals::None) {
                    self.armed = false;
                    cqe = make_session_cqe(self.session_badge, now, self.queued_count);
                    post_now = true;
                } else {
                    self.armed = true;
                }
            }
        }
        if (release_new) {
            release_async_slot(target_ring);
            return false;
        }
        if (post_now) {
            return push_cqe_to_ring(target_ring, cqe, /*use_reserved_async=*/true,
                                    /*consume_reserved_async=*/false) == Status::Ok;
        }
        return true;
    }
    return false;
}

auto KernelRingEngine::prepare_handle_transfer(DomainId const sender_domain,
                                               DomainId const dst_domain,
                                               ::event_ring::SubmissionEntry const &sqe,
                                               ::event_ring::CompletionEntry &cqe,
                                               DelegatedCapCleanup &cleanup) noexcept -> bool {
    auto const xfer = sqe.read_handle_transfer();
    if (!xfer.has_value() || xfer->reserved != 0u || xfer->count == 0u ||
        xfer->count > ::event_ring::HANDLE_XFER_MAX) {
        return false;
    }
    if (xfer->op != ::event_ring::HandleTransferOp::Move &&
        xfer->op != ::event_ring::HandleTransferOp::Duplicate) {
        return false;
    }

    ustl::Arc<object::HandleTable> src_table{};
    ustl::Arc<object::HandleTable> dst_table{};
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

    bool const is_move = (xfer->op == ::event_ring::HandleTransferOp::Move);
    auto const req_rights = static_cast<Rights>(xfer->rights_mask);
    std::array<ustl::Box<object::Handle>, ::event_ring::HANDLE_XFER_MAX> staged{};

    for (u8 i = 0; i < xfer->count; ++i) {
        auto const src_h = static_cast<ours::Uandle>(xfer->handles[i]);
        if (src_h == ours::Uandle::Invalid || ours::is_cap_uandle(src_h)) {
            for (u8 r = 0; r < i; ++r) {
                if (is_move && staged[r]) {
                    auto _ = src_table->add(ustl::move(staged[r]));
                }
            }
            return false;
        }

        ustl::Arc<object::Dispatcher> disp{};
        Rights held_rights = Rights::None;
        if (src_table->get_untyped(src_h, &disp, &held_rights) != Status::Ok ||
            is_legacy_ipc_object_type(disp->type())) {
            for (u8 r = 0; r < i; ++r) {
                if (is_move && staged[r]) {
                    auto _ = src_table->add(ustl::move(staged[r]));
                }
            }
            return false;
        }

        if (is_move) {
            if (!(held_rights & Rights::Transfer) ||
                (req_rights != Rights::SameRights &&
                 (std::to_underlying(req_rights) & ~std::to_underlying(held_rights)) != 0u)) {
                for (u8 r = 0; r < i; ++r) {
                    if (staged[r]) {
                        auto _ = src_table->add(ustl::move(staged[r]));
                    }
                }
                return false;
            }
            auto removed = src_table->remove(src_h);
            if (!removed) {
                for (u8 r = 0; r < i; ++r) {
                    if (staged[r]) {
                        auto _ = src_table->add(ustl::move(staged[r]));
                    }
                }
                return false;
            }
            staged[i] = ustl::move(removed);
        } else {
            ustl::Box<object::Handle> dup{};
            if (src_table->duplicate(src_h, req_rights, &dup) != Status::Ok) {
                return false;
            }
            staged[i] = ustl::move(dup);
        }
    }

    ::event_ring::HandleTransferDesc delivered = *xfer;
    cleanup.src_table = src_table;
    cleanup.dst_table = dst_table;
    cleanup.handle_count = xfer->count;
    cleanup.was_move = is_move;
    for (u8 i = 0; i < xfer->count; ++i) {
        auto const new_h = dst_table->add(ustl::move(staged[i]));
        cleanup.dst_handles[i] = new_h;
        delivered.handles[i] = std::to_underlying(new_h);
    }
    std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
    return true;
}

auto KernelRingEngine::rollback_handle_transfer(DelegatedCapCleanup const &cleanup) noexcept
    -> void {
    if (cleanup.handle_count == 0u || !cleanup.dst_table) {
        return;
    }
    auto dst_table = cleanup.dst_table;
    auto src_table = cleanup.src_table;
    for (u8 i = 0; i < cleanup.handle_count; ++i) {
        auto removed = dst_table->remove(cleanup.dst_handles[i]);
        if (cleanup.was_move && removed && src_table) {
            auto _ = src_table->add(ustl::move(removed));
        }
    }
}
} // namespace ours::event_ring_k
