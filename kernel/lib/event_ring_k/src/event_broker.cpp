/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/syscall.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/types.hpp>

#include <bit>
#include <utility>

#include <cstring>

#include <event_ring_k/event_broker.hpp>
#include <gktl/init_hook.hpp>
#include <ustl/lazy_init.hpp>

namespace ours::event_ring_k {
namespace {
    constexpr u32 VALID_RING_ENTER_OPTIONS = std::to_underlying(EventRingEnterOptions::Wait) |
                                             std::to_underlying(EventRingEnterOptions::WaitSend);

    [[nodiscard]]
    constexpr auto has_unknown_enter_options(EventRingEnterOptions const options) noexcept -> bool {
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
    auto make_irq_cqe(u64 const vector_badge, u64 const timestamp) noexcept -> CompletionEntry {
        CompletionEntry cqe{
            .kind = CompletionKind::IrqFired,
            .mode = PayloadMode::Inline,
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
    auto make_timer_cqe(u64 const timer_badge, u64 const timestamp) noexcept -> CompletionEntry {
        CompletionEntry cqe{
            .kind = CompletionKind::TimerExpired,
            .mode = PayloadMode::Inline,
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

    ustl::LazyInit<EventBroker> GLOBAL_BROKER;

    auto init_event_broker() -> void {
        GLOBAL_BROKER.init();
    }
} // namespace

GKTL_INIT_HOOK(EVENT_BROKER, init_event_broker, gktl::InitLevel::Threading);

auto EventBroker::global() noexcept -> EventBroker & {
    return *GLOBAL_BROKER;
}

// =============================================================================
// Async Credit Conservation & Pending-Call Failure
// =============================================================================

auto EventBroker::reserve_async_slot(RingId const ring_id) noexcept -> bool {
    return reserve_async_slots(ring_id, 1u) == 1u;
}

auto EventBroker::reserve_async_slots(RingId const ring_id, u32 const want) noexcept -> u32 {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS || want == 0u) {
        return 0u;
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
    if (rt.live_generation != ring_id.generation || !rt.view.valid()) {
        return 0u;
    }
    // A slot whose completion is unread is as taken as one set aside. Summed in 64 bits: the owner
    // may publish any head at all, and the sum must not wrap to a small one.
    auto const unread = rt.kernel_cq_tail - rt.view.cq_ctrl().head.load(std::memory_order_acquire);
    auto const taken = u64{unread} + rt.reserved_async_slots + 1u;
    auto const cap = rt.view.capacity();
    if (taken >= cap) {
        return 0u;
    }
    auto const room = cap - static_cast<u32>(taken);
    auto const granted = want < room ? want : room;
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
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{rt.cq_lock};
        if (rt.live_generation == ring_id.generation) {
            if (rt.reserved_async_slots > count) {
                rt.reserved_async_slots -= count;
            } else {
                rt.reserved_async_slots = 0u;
            }
            wake_senders = (rt.space_waiters.load(std::memory_order_acquire) > 0u);
        }
    }
    if (wake_senders) {
        rt.space_wake_event.signal();
    }
}

auto EventBroker::fail_call(LocalReplyEntry const &call, Status const why) noexcept -> void {
    CompletionEntry const failure{
        .kind = CompletionKind::RpcResponse,
        .mode = PayloadMode::Inline,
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
    if (!server.alive() || server.index >= MAX_RINGS || slot >= LOCAL_REPLIES_PER_RING) {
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
    rt.reply_gens[slot] = (gen + 1u) & REPLY_GENERATION_MASK;
    if (call_out != nullptr) {
        *call_out = rt.reply_entries[slot];
    }
    return true;
}

auto EventBroker::fail_revoked_replies_locked(u64 const revoked_badge) noexcept -> void {
    if (revoked_badge == 0u) {
        return;
    }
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
                    if (rt.reply_entries[s].badge_serial == revoked_badge) {
                        call = rt.reply_entries[s];
                        rt.reply_used_mask &= ~(u64{1} << s);
                        rt.reply_gens[s] = (rt.reply_gens[s] + 1u) & REPLY_GENERATION_MASK;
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

auto EventBroker::refusal_of(object::HandleTable &caller_table,
                             ours::Uandle const source_ring_handle, SubmissionEntry const &sqe,
                             bool const chained) const noexcept -> Status {
    if (!is_object_uandle(sqe.target)) {
        return Status::BadHandle;
    }
    EndpointTarget target;
    if (auto const status = resolve_endpoint(caller_table, sqe.target, &target);
        status != Status::Ok) {
        return status;
    }
    if (!target.has(Rights::Write)) {
        return Status::AccessDenied;
    }
    if (!endpoint_has_live_worker(*target.endpoint)) {
        return Status::PeerClosed;
    }
    if (sqe.aux != source_ring_handle) {
        RingId reply{};
        if (resolve_ring(caller_table, sqe.aux, &reply) != Status::Ok) {
            return Status::BadHandle;
        }
    }
    // Nothing wrong with this one: another entry of its chain refused it.
    if (chained) {
        return Status::Cancelled;
    }
    return Status::InvArgs;
}

auto EventBroker::fail_refused_sends(object::HandleTable &caller_table, RingId const source_ring,
                                     ours::Uandle const source_ring_handle,
                                     std::span<SubmissionEntry const> const refused,
                                     u32 const answered, RingId *const blocked_ring_out) noexcept
    -> bool {
    std::array<LocalReplyEntry, MAX_CHAIN_LENGTH> calls{};
    std::array<Status, MAX_CHAIN_LENGTH> why{};
    usize count = 0;
    bool const chained = refused.size() > 1u;
    // A malformed chain can be longer than any chain; only as many calls as one may hold are
    // answered, so that the slots asked for always fit on a ring.
    for (usize i = 0; i < refused.size() && i < MAX_CHAIN_LENGTH; ++i) {
        auto const &sqe = refused[i];
        if (sqe.op != SubmissionOp::Send || (answered & (1u << i)) != 0u) {
            continue;
        }
        // The ring the call asked to be answered on, if its sender may name it; else the one it
        // was submitted on, so that the caller still learns.
        RingId reply_ring = source_ring;
        if (sqe.aux != source_ring_handle) {
            RingId resolved{};
            if (resolve_ring(caller_table, sqe.aux, &resolved) == Status::Ok) {
                reply_ring = resolved;
            }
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
        why[count] = refusal_of(caller_table, source_ring_handle, sqe, chained);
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

auto EventBroker::push_cqe_to_ring(RingId const ring_id, CompletionEntry const &cqe,
                                   bool const use_reserved_async,
                                   bool const consume_reserved_async) noexcept -> Status {
    auto const placed = place_cqe(ring_id, cqe, use_reserved_async, consume_reserved_async);
    return placed.has_value() ? Status::Ok : placed.error();
}

auto EventBroker::cqe_unread(RingId const ring_id, u32 const position) const noexcept -> bool {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return false;
    }
    auto const &rt = m_ring_runtimes[ring_id.index];
    Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
    if (rt.live_generation != ring_id.generation || !rt.view.valid()) {
        return false;
    }
    // Both counters wrap, so the test is whether |position| lies in [head, tail).
    auto const user_head = rt.view.cq_ctrl().head.load(std::memory_order_acquire);
    return position - user_head < rt.kernel_cq_tail - user_head;
}

auto EventBroker::place_cqe(RingId const ring_id, CompletionEntry const &cqe,
                            bool const use_reserved_async,
                            bool const consume_reserved_async) noexcept
    -> std::expected<u32, Status> {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return std::unexpected(Status::BadHandle);
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{rt.cq_lock};
    if (rt.live_generation != ring_id.generation || !rt.view.valid()) {
        return std::unexpected(Status::PeerClosed);
    }
    auto const cap = rt.view.capacity();
    auto &cq_ctrl = rt.view.cq_ctrl();
    if (cq_ctrl.capacity != cap) {
        return std::unexpected(Status::BadState);
    }
    auto const user_head = cq_ctrl.head.load(std::memory_order_acquire);
    auto const tail = rt.kernel_cq_tail;
    auto const used = tail - user_head;
    if (cq_ctrl.tail.load(std::memory_order_relaxed) != tail || used > cap) {
        return std::unexpected(Status::BadState);
    }
    auto const total_free = cap - used;
    if (use_reserved_async) {
        if (total_free == 0u) {
            return std::unexpected(Status::ShouldWait);
        }
    } else if (total_free <= rt.reserved_async_slots) {
        return std::unexpected(Status::ShouldWait);
    }

    auto const entries = rt.view.cq_entries();
    entries[tail & (cap - 1u)] = cqe;
    rt.kernel_cq_tail = tail + 1u;
    cq_ctrl.tail.store(tail + 1u, std::memory_order_release);
    if (consume_reserved_async && rt.reserved_async_slots > 0u) {
        --rt.reserved_async_slots;
    }
    if (rt.cq_waiters > 0u) {
        rt.wake_event.signal();
    }
    return tail;
}

// =============================================================================
// Asynchronous Actor Callbacks (InterruptDispatcher, TimerDispatcher)
// =============================================================================

auto EventBroker::deliver_ring_irq(void *const context, u64 const ring_id, u64 const key,
                                   Instant const timestamp) -> ustl::Option<u32> {
    if (context == nullptr) {
        return ustl::NONE;
    }
    auto *const broker = static_cast<EventBroker *>(context);
    auto const cqe = make_irq_cqe(key, static_cast<u64>(timestamp));
    // The slot stays set aside for the next interrupt, which goes out only once this completion
    // has been read, so the two never need a slot each.
    auto const placed = broker->place_cqe(unpack_ring_id(ring_id), cqe, /*use_reserved_async=*/true,
                                          /*consume_reserved_async=*/false);
    if (!placed.has_value()) {
        return ustl::NONE;
    }
    return *placed;
}

auto EventBroker::ring_irq_unread(void *const context, u64 const ring_id, u32 const position)
    -> bool {
    return context != nullptr &&
           static_cast<EventBroker *>(context)->cqe_unread(unpack_ring_id(ring_id), position);
}

auto EventBroker::release_ring_irq_credit(void *const context, u64 const ring_id) -> void {
    if (context == nullptr) {
        return;
    }
    static_cast<EventBroker *>(context)->release_async_slots(unpack_ring_id(ring_id));
}

auto EventBroker::deliver_ring_timer(void *const context, u64 const ring_id, u64 const key,
                                     Instant const now) -> void {
    if (context == nullptr) {
        return;
    }
    auto *const broker = static_cast<EventBroker *>(context);
    auto const target_ring = unpack_ring_id(ring_id);
    auto const st =
        broker->push_cqe_to_ring(target_ring, make_timer_cqe(key, static_cast<u64>(now)),
                                 /*use_reserved_async=*/true, /*consume_reserved_async=*/true);
    if (st != Status::Ok) {
        broker->release_async_slots(target_ring);
    }
}

auto EventBroker::release_ring_timer_credit(void *const context, u64 const ring_id) -> void {
    if (context == nullptr) {
        return;
    }
    static_cast<EventBroker *>(context)->release_async_slots(unpack_ring_id(ring_id));
}

// =============================================================================
// Ring Lifecycle Activation & Teardown
// =============================================================================

auto EventBroker::on_ring_zero_handles(void *const context, u64 const ring_id) -> void {
    if (context != nullptr) {
        static_cast<EventBroker *>(context)->destroy_ring(ring_id);
    }
}

auto EventBroker::allocate_ring_slot_locked() noexcept -> ustl::Option<RingId> {
    for (u32 i = 0; i < MAX_RINGS; ++i) {
        auto &slot = m_ring_slots[i];
        if (!slot.occupied) {
            slot.occupied = true;
            slot.generation = (slot.generation & REPLY_GENERATION_MASK) | 1u;
            return ustl::some(RingId{.index = i, .generation = slot.generation});
        }
    }
    return ustl::none();
}

auto EventBroker::ring_slot_live_locked(RingId const ring_id) const noexcept -> bool {
    return ring_id.alive() && ring_id.index < MAX_RINGS && m_ring_slots[ring_id.index].occupied &&
           m_ring_slots[ring_id.index].generation == ring_id.generation;
}

auto EventBroker::set_ring_receiver_table(RingId const ring_id,
                                          ustl::Arc<object::HandleTable> table) noexcept -> void {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS || !table) {
        return;
    }
    ustl::Arc<object::HandleTable> old_table{};
    {
        Guard guard{m_lock};
        if (!ring_slot_live_locked(ring_id)) {
            return;
        }
        auto &rt = m_ring_runtimes[ring_id.index];
        auto const koid = table->koid();
        old_table = ustl::move(rt.receiver_table);
        rt.receiver_table = ustl::move(table);
        rt.receiver_table_koid.store(koid, std::memory_order_release);
    }
}

auto EventBroker::ring_receiver_table(RingId const ring_id) noexcept
    -> ustl::Arc<object::HandleTable> {
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return {};
    }
    Guard guard{m_lock};
    if (!ring_slot_live_locked(ring_id)) {
        return {};
    }
    return m_ring_runtimes[ring_id.index].receiver_table;
}

auto EventBroker::destroy_ring(u64 const packed_ring_id) noexcept -> void {
    auto const ring_id = unpack_ring_id(packed_ring_id);
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return;
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    // Fence off new `enter_ring` callers and drain any in-flight `sq_lock` holder before taking
    // `m_lock`, preserving strict `sq_lock -> m_lock -> cq_lock` order.
    rt.fast_generation.store(0u, std::memory_order_release);
    {
        Guard sq_guard{rt.sq_lock};
        rt.sq_base = nullptr;
        rt.sq_capacity = 0;
    }
    ustl::Arc<object::HandleTable> dropped_table{};
    {
        Guard guard{m_lock};
        if (!ring_slot_live_locked(ring_id)) {
            return;
        }
        dropped_table = ustl::move(rt.receiver_table);
        rt.receiver_table_koid.store(0u, std::memory_order_release);
        teardown_ring_runtime(ring_id.index);
        drop_replies_for_ring_locked(ring_id);
        auto &slot = m_ring_slots[ring_id.index];
        slot.occupied = false;
        slot.generation = ((slot.generation + 2u) & REPLY_GENERATION_MASK) | 1u;
    }
}

auto EventBroker::activate_ring_runtime(RingId const ring_id, void *const base,
                                        u32 const capacity) noexcept -> void {
    auto &rt = m_ring_runtimes[ring_id.index];
    {
        Guard sq_guard{rt.sq_lock};
        rt.sq_base = base;
        rt.sq_capacity = capacity;
    }
    {
        Guard<sync::SpinLock, IrqSave> const guard{rt.cq_lock};
        rt.live_generation = ring_id.generation;
        rt.view = DynamicRingView{base, capacity};
        rt.kernel_cq_tail = 0;
        rt.reserved_async_slots = 0;
        rt.cq_waiters = 0;
        rt.reply_used_mask = 0;
        for (auto &g: rt.reply_gens) {
            if ((g & 1u) != 0u) {
                g = (g + 1u) & REPLY_GENERATION_MASK;
            }
        }
    }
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
        rt.view = DynamicRingView{};
        rt.kernel_cq_tail = 0;
        rt.reserved_async_slots = 0;
        orphaned = rt.reply_used_mask;
        rt.reply_used_mask = 0;
        for (auto &g: rt.reply_gens) {
            if ((g & 1u) != 0u) {
                g = (g + 1u) & REPLY_GENERATION_MASK;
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

// =============================================================================
// Ring Creation, Handle Resolution, Reply Cancellation, and Badge Revocation
// =============================================================================

auto EventBroker::revoke_badge(object::RevocationTarget &target) -> Status {
    auto const serial = target.badge->serial();
    if (auto const status = target.revoke(); status != Status::Ok) {
        return status;
    }
    Guard guard{m_lock};
    fail_revoked_replies_locked(serial);
    return Status::Ok;
}

auto EventBroker::resolve_endpoint(object::HandleTable &table, ours::Uandle const handle,
                                   EndpointTarget *const out) const noexcept -> Status {
    ustl::Arc<object::Dispatcher> named;
    Rights rights = Rights::None;
    ustl::Arc<object::Badge> badge;
    if (auto const status = table.get_untyped(handle, &named, &rights, &badge);
        status != Status::Ok) {
        return status;
    }
    auto endpoint = object::Dispatcher::downcast<object::EndpointDispatcher>(ustl::move(named));
    if (!endpoint) {
        return Status::BadType;
    }
    *out = EndpointTarget{
        .handle = handle,
        .endpoint = ustl::move(endpoint),
        .badge = ustl::move(badge),
        .rights = rights,
    };
    return Status::Ok;
}

auto EventBroker::resolve_ring(object::HandleTable &table, ours::Uandle const handle,
                               RingId *const out) const noexcept -> Status {
    ustl::Arc<object::EventRingDispatcher> ring_disp;
    if (auto const st = table.get_dispatcher(handle, Rights::Read, &ring_disp); st != Status::Ok) {
        return st;
    }
    auto const id = unpack_ring_id(ring_disp->ring_id());
    if (!ring_is_live(id)) {
        return Status::BadHandle;
    }
    *out = id;
    return Status::Ok;
}

auto EventBroker::endpoint_has_live_worker(
    object::EndpointDispatcher const &endpoint) const noexcept -> bool {
    auto const count = endpoint.worker_count();
    if (count == 0u || count > object::EndpointDispatcher::MAX_WORKERS) {
        return false;
    }
    for (u32 i = 0; i < count; ++i) {
        if (ring_is_live(unpack_ring_id(endpoint.worker(i)))) {
            return true;
        }
    }
    return false;
}

auto EventBroker::ring_is_live(RingId const ring_id) const noexcept -> bool {
    return ring_id.alive() && ring_id.index < MAX_RINGS &&
           m_ring_runtimes[ring_id.index].fast_generation.load(std::memory_order_acquire) ==
               ring_id.generation;
}

auto EventBroker::create_ring(ustl::Arc<object::HandleTable> owner_table,
                              EventRingCreateOptions const options,
                              object::KernelHandle<object::EventRingDispatcher> *const ring_out,
                              Rights *const ring_rights_out,
                              object::KernelHandle<object::VmoDispatcher> *const vmo_out,
                              Rights *const vmo_rights_out, SharedPage **const page_out) -> Status {
    auto const capacity = event_ring_capacity_from_options(options);
    if (!owner_table || capacity == 0u || ring_out == nullptr || ring_rights_out == nullptr ||
        vmo_out == nullptr || vmo_rights_out == nullptr) {
        return Status::InvArgs;
    }
    auto const vmo_bytes = event_ring_vmo_bytes_for_capacity(capacity);

    object::KernelHandle<object::VmoDispatcher> vmo_disp;
    Rights vmo_rights = Rights::None;
    auto const alloc_st =
        vmo_bytes == PAGE_SIZE
            ? object::VmoDispatcher::create_resident(vmo_bytes, vmo_disp, vmo_rights)
            : object::VmoDispatcher::create_contiguous(vmo_bytes, /*alignment_log2=*/0, vmo_disp,
                                                       vmo_rights);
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
    DynamicRingView{shared_base, static_cast<u32>(capacity)}.reset();

    object::KernelHandle<object::EndpointDispatcher> endpoint_kh;
    Rights endpoint_rights = Rights::None;
    if (auto const st = object::EndpointDispatcher::create(&endpoint_kh, &endpoint_rights);
        st != Status::Ok) {
        return st;
    }
    auto endpoint = endpoint_kh.release();

    RingId ring_id{};
    {
        Guard guard{m_lock};
        auto const allocated = allocate_ring_slot_locked();
        if (allocated.is_none()) {
            return Status::NoResource;
        }
        ring_id = *allocated;
        auto &rt = m_ring_runtimes[ring_id.index];
        auto const koid = owner_table->koid();
        rt.receiver_table = ustl::move(owner_table);
        rt.receiver_table_koid.store(koid, std::memory_order_release);
    }

    // Activate outside m_lock to preserve `sq_lock -> m_lock -> cq_lock`.
    activate_ring_runtime(ring_id, shared_base, static_cast<u32>(capacity));
    auto const packed_ring = pack_ring_id(ring_id);
    if (!endpoint->attach(packed_ring, [this](u64 const raw) noexcept -> bool {
            return ring_is_live(unpack_ring_id(raw));
        })) {
        destroy_ring(packed_ring);
        return Status::InternalError;
    }

    object::KernelHandle<object::EventRingDispatcher> ring_disp;
    Rights ring_rights = Rights::None;
    if (auto const st = object::EventRingDispatcher::create(
            packed_ring, ustl::move(endpoint), ustl::move(backing_vmo),
            &EventBroker::on_ring_zero_handles, this, &ring_disp, &ring_rights);
        st != Status::Ok) {
        destroy_ring(packed_ring);
        return st;
    }

    *ring_out = ustl::move(ring_disp);
    *ring_rights_out = ring_rights;
    *vmo_out = ustl::move(vmo_disp);
    *vmo_rights_out = vmo_rights;
    if (page_out != nullptr) {
        *page_out = static_cast<SharedPage *>(shared_base);
    }
    return Status::Ok;
}

auto EventBroker::cancel_reply_handle(object::HandleTable const &caller_table,
                                      ours::Uandle const reply_handle) -> Status {
    u32 ring_idx = 0;
    u32 slot_idx = 0;
    u32 expected_gen = 0;
    if (!unpack_reply_uandle(reply_handle, &ring_idx, &slot_idx, &expected_gen) ||
        ring_idx >= MAX_RINGS || slot_idx >= LOCAL_REPLIES_PER_RING) {
        return Status::BadHandle;
    }
    auto &rt = m_ring_runtimes[ring_idx];
    if (rt.receiver_table_koid.load(std::memory_order_acquire) != caller_table.koid()) {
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
        rt.reply_gens[slot_idx] = (expected_gen + 1u) & REPLY_GENERATION_MASK;
    }
    fail_call(call, Status::Cancelled);
    return Status::Ok;
}

auto EventBroker::push_badge_revoked(RingId const ring_id, u64 const badge) -> Status {
    CompletionEntry const notice{
        .kind = CompletionKind::BadgeRevoked,
        .mode = PayloadMode::Inline,
        .inline_size = 0,
        .status = 0,
        .correlation_id = 0,
        .sender_badge = badge,
        .reply = ours::Uandle::Invalid,
        .ordinal = 0,
    };
    return push_cqe_to_ring(ring_id, notice);
}

auto EventBroker::post_badge_revoked(object::EventRingDispatcher const &notify_ring,
                                     u64 const badge) -> Status {
    auto const ring_id = unpack_ring_id(notify_ring.ring_id());
    if (!ring_is_live(ring_id)) {
        return Status::BadHandle;
    }
    return push_badge_revoked(ring_id, badge);
}

// =============================================================================
// Hot-Path Endpoint Selection & Coalesced Inline Run Commits
// =============================================================================

auto EventBroker::select_endpoint_worker_fast(object::EndpointDispatcher &endpoint, u64 const badge,
                                              RingId *const wait_ring_out) noexcept
    -> std::expected<RingId, RouteOutcome> {
    auto const no_worker = [&]() noexcept -> std::expected<RingId, RouteOutcome> {
        if (wait_ring_out != nullptr) {
            *wait_ring_out = {};
        }
        return std::unexpected(RouteOutcome::Rejected);
    };
    auto const count = endpoint.worker_count();
    if (count == 0u || count > object::EndpointDispatcher::MAX_WORKERS) {
        return no_worker();
    }
    if (count == 1u) {
        auto const worker = unpack_ring_id(endpoint.worker(0));
        if (!ring_is_live(worker)) {
            return no_worker();
        }
        return worker;
    }

    u32 const start = badge != 0u ? static_cast<u32>((badge ^ (badge >> 32u)) % count)
                                  : (endpoint.take_turn() % count);
    RingId first_live{};
    for (u32 off = 0; off < count; ++off) {
        auto const candidate = unpack_ring_id(endpoint.worker((start + off) % count));
        if (!ring_is_live(candidate)) {
            continue;
        }
        if (!first_live.alive()) {
            first_live = candidate;
        }
        if (ring_unreserved_free(candidate) > 0u) {
            return candidate;
        }
    }
    if (!first_live.alive()) {
        return no_worker();
    }
    if (wait_ring_out != nullptr) {
        *wait_ring_out = first_live;
    }
    return std::unexpected(RouteOutcome::Backpressured);
}

auto EventBroker::commit_fast_inline_run(object::HandleTable &caller_table,
                                         RingId const source_ring,
                                         ours::Uandle const source_ring_handle,
                                         std::span<SubmissionEntry const> const sqes,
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
    if (first.op == SubmissionOp::Reply) {
        static constexpr usize MAX_REPLY_RUN = 16;
        alignas(CompletionEntry) std::byte raw_run[MAX_REPLY_RUN * sizeof(CompletionEntry)];
        auto *const run = reinterpret_cast<CompletionEntry *>(raw_run);
        usize run_len = 0;
        RingId common_dst{};
        auto &src_rt = m_ring_runtimes[source_ring.index];

        {
            Guard<sync::SpinLock, IrqSave> const src_guard{src_rt.cq_lock};
            if (src_rt.live_generation != source_ring.generation) {
                return RouteOutcome::Rejected;
            }
            auto const max_scan = sqes.size() < MAX_REPLY_RUN ? sqes.size() : MAX_REPLY_RUN;
            for (usize i = 0; i < max_scan; ++i) {
                auto const &sqe = sqes[i];
                if ((sqe.flags & SQE_FLAG_CHAIN) != 0u || sqe.op != SubmissionOp::Reply ||
                    sqe.mode != PayloadMode::Inline) {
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
                if (run_len != 0u && entry.client_reply_ring != common_dst) {
                    break;
                }
                src_rt.reply_used_mask &= ~bit;
                src_rt.reply_gens[slot_idx] =
                    (src_rt.reply_gens[slot_idx] + 1u) & REPLY_GENERATION_MASK;
                common_dst = entry.client_reply_ring;
                run[run_len++] = CompletionEntry{
                    .kind = CompletionKind::RpcResponse,
                    .mode = PayloadMode::Inline,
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
    // `RingRuntime` via an `EndpointDispatcher` handle, or a local actor command on an
    // `InterruptDispatcher` or `TimerDispatcher` handle.
    struct PendingSend {
        bool needs_reply = false;
        RingId reply_ring{};
        u64 badge_serial = 0;
        /// The badge of the handle it was sent through, kept alive by the run's EndpointTarget.
        object::Badge const *badge = nullptr;
        CompletionEntry cqe{};
    };
    static constexpr usize MAX_SEND_RUN = 16;
    alignas(PendingSend) std::byte raw_sends[MAX_SEND_RUN * sizeof(PendingSend)];
    auto *const sends = reinterpret_cast<PendingSend *>(raw_sends);
    usize send_len = 0;
    RingId common_dst{};
    // The calls of a run are answered on one ring, so their slots are set aside in one go.
    u32 calls = 0;
    RingId common_reply{};

    // Pre-seed the reply cache with the entered ring so self-reply batches pay zero table lookups.
    ours::Uandle cached_reply_handle = source_ring_handle;
    RingId cached_reply_ring = source_ring;

    // The endpoint a handle names, looked up once: the entries of a run that go through a handle
    // all go through this one.
    EndpointTarget endpoint{};

    auto const max_scan = sqes.size() < MAX_SEND_RUN ? sqes.size() : MAX_SEND_RUN;
    for (usize i = 0; i < max_scan; ++i) {
        auto const &sqe = sqes[i];
        if ((sqe.flags & SQE_FLAG_CHAIN) != 0u || sqe.mode != PayloadMode::Inline ||
            (sqe.op != SubmissionOp::Send && sqe.op != SubmissionOp::OneWay)) {
            break;
        }
        if (!is_object_uandle(sqe.target)) {
            if (send_len == 0u) {
                return RouteOutcome::Rejected;
            }
            break;
        }

        if (sqe.target != endpoint.handle) {
            // Entries already collected point at the badge |endpoint| holds, so it is never
            // replaced under them: a second handle starts the next run.
            if (send_len > 0u) {
                break;
            }
            ustl::Arc<object::Dispatcher> named;
            Rights held_rights = Rights::None;
            ustl::Arc<object::Badge> named_badge;
            if (caller_table.get_untyped(sqe.target, &named, &held_rights, &named_badge) !=
                Status::Ok) {
                return RouteOutcome::Rejected;
            }
            switch (named->type()) {
                case ObjectType::Endpoint:
                    endpoint = EndpointTarget{
                        .handle = sqe.target,
                        .endpoint = object::Dispatcher::downcast<object::EndpointDispatcher>(
                            ustl::move(named)),
                        .badge = ustl::move(named_badge),
                        .rights = held_rights,
                    };
                    break;
                case ObjectType::Interrupt:
                    if (sqe.op != SubmissionOp::OneWay) {
                        return RouteOutcome::Rejected;
                    }
                    *committed_out = 1u;
                    return route_interrupt_op(caller_table,
                                              *named->as_mut<object::InterruptDispatcher>(),
                                              held_rights, sqe, blocked_ring_out);
                case ObjectType::Timer:
                    if (sqe.op != SubmissionOp::OneWay) {
                        return RouteOutcome::Rejected;
                    }
                    *committed_out = 1u;
                    return route_timer_op(caller_table, *named->as_mut<object::TimerDispatcher>(),
                                          held_rights, sqe, blocked_ring_out);
                default:
                    return RouteOutcome::Rejected;
            }
        }
        if (sqe.op == SubmissionOp::OneWay &&
            (sqe.ordinal == static_cast<u64>(EndpointOp::AttachRing) ||
             sqe.ordinal == static_cast<u64>(EndpointOp::DetachRing)) &&
            endpoint.has(Rights::Read | Rights::Destroy)) {
            if (send_len > 0u) {
                break;
            }
            *committed_out = 1u;
            return route_endpoint_op(caller_table, *endpoint.endpoint, sqe)
                       ? RouteOutcome::Delivered
                       : RouteOutcome::Rejected;
        }
        if (!endpoint.has(Rights::Write)) {
            if (send_len == 0u) {
                return RouteOutcome::Rejected;
            }
            break;
        }

        u64 const sender_badge = endpoint.badge_value();
        object::Badge const *const badge = endpoint.badge.as_ptr();
        u64 const badge_serial = endpoint.badge_serial();
        RingId wait_ring{};
        auto const chosen =
            select_endpoint_worker_fast(*endpoint.endpoint, sender_badge, &wait_ring);
        if (!chosen.has_value()) {
            if (send_len > 0u) {
                break;
            }
            if (blocked_ring_out != nullptr) {
                *blocked_ring_out = wait_ring;
            }
            return chosen.error();
        }
        RingId const dst_ring = *chosen;

        if (send_len == 0u) {
            common_dst = dst_ring;
        } else if (dst_ring != common_dst) {
            break;
        }

        RingId reply_ring{};
        bool const is_send = (sqe.op == SubmissionOp::Send);
        if (is_send) {
            if (cached_reply_handle != ours::Uandle::Invalid && sqe.aux == cached_reply_handle) {
                reply_ring = cached_reply_ring;
            } else {
                if (resolve_ring(caller_table, sqe.aux, &reply_ring) != Status::Ok) {
                    if (send_len == 0u) {
                        return RouteOutcome::Rejected;
                    }
                    break;
                }
                cached_reply_handle = sqe.aux;
                cached_reply_ring = reply_ring;
            }
            if (calls != 0u && reply_ring != common_reply) {
                break;
            }
            common_reply = reply_ring;
            ++calls;
        }

        sends[send_len++] = PendingSend{
            .needs_reply = is_send,
            .reply_ring = reply_ring,
            .badge_serial = badge_serial,
            .badge = badge,
            .cqe =
                CompletionEntry{
                    .kind = is_send ? CompletionKind::RpcRequest : CompletionKind::OneWayMessage,
                    .mode = PayloadMode::Inline,
                    .inline_size = sqe.inline_size,
                    .status = 0,
                    .correlation_id = sqe.correlation_id,
                    .sender_badge = sender_badge,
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
            return RouteOutcome::NoCompletionSlot;
        }
    }

    // Calls whose request reached the server, each now holding one of those slots.
    u32 placed = 0;
    auto const outcome = [&]() noexcept -> RouteOutcome {
        // Single coalesced lock hold on `common_dst`: mints all local reply handles + commits CQEs.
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
            // Checked under this lock, so that a revocation either sees what is recorded here or
            // is seen here.
            if (item.badge != nullptr && item.badge->is_revoked()) {
                if (committed == 0u) {
                    return RouteOutcome::Rejected;
                }
                break;
            }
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
                auto const odd_gen = (dst_rt.reply_gens[r_slot] + 1u) & REPLY_GENERATION_MASK;
                dst_rt.reply_gens[r_slot] = odd_gen;
                dst_rt.reply_entries[r_slot] = LocalReplyEntry{
                    .client_reply_ring = item.reply_ring,
                    .correlation_id = item.cqe.correlation_id,
                    .badge_serial = item.badge_serial,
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
        return RouteOutcome::NoCompletionSlot;
    }
    return outcome;
}

// =============================================================================
// Actor Operations (EndpointOp, InterruptOp, TimerOp)
// =============================================================================

auto EventBroker::route_endpoint_op(object::HandleTable &caller_table,
                                    object::EndpointDispatcher &endpoint,
                                    SubmissionEntry const &sqe) noexcept -> bool {
    RingId worker_id{};
    if (resolve_ring(caller_table, sqe.aux, &worker_id) != Status::Ok) {
        return false;
    }
    auto const packed = pack_ring_id(worker_id);
    if (sqe.ordinal == static_cast<u64>(EndpointOp::AttachRing)) {
        return endpoint.attach(packed, [this](u64 const raw) noexcept -> bool {
            return ring_is_live(unpack_ring_id(raw));
        });
    }
    return endpoint.detach(packed);
}

auto EventBroker::route_interrupt_op(object::HandleTable &caller_table,
                                     object::InterruptDispatcher &irq_disp,
                                     Rights const held_rights, SubmissionEntry const &sqe,
                                     RingId *const blocked_ring_out) noexcept -> RouteOutcome {
    if (sqe.op != SubmissionOp::OneWay) {
        return RouteOutcome::Rejected;
    }
    auto const op = static_cast<InterruptOp>(sqe.ordinal);
    switch (op) {
        case InterruptOp::Bind: {
            if (!(held_rights & Rights::Read)) {
                return RouteOutcome::Rejected;
            }
            auto const bind_req = sqe.read_inline<InterruptBindPayload>();
            if (!bind_req.has_value() || bind_req->reserved != 0u || bind_req->line_options != 0u) {
                return RouteOutcome::Rejected;
            }
            RingId target_ring{};
            if (resolve_ring(caller_table, sqe.aux, &target_ring) != Status::Ok) {
                return RouteOutcome::Rejected;
            }
            if (!reserve_async_slot(target_ring)) {
                *blocked_ring_out = target_ring;
                return RouteOutcome::NoCompletionSlot;
            }
            object::InterruptDispatcher::RingSink const sink{
                .deliver = &EventBroker::deliver_ring_irq,
                .unread = &EventBroker::ring_irq_unread,
                .release = &EventBroker::release_ring_irq_credit,
                .context = this,
                .ring_id = pack_ring_id(target_ring),
                .key = bind_req->vector_badge,
            };
            if (irq_disp.bind_ring(sink) != Status::Ok) {
                release_async_slots(target_ring);
                return RouteOutcome::Rejected;
            }
            return RouteOutcome::Delivered;
        }
        case InterruptOp::Ack: {
            if (!(held_rights & Rights::Write)) {
                return RouteOutcome::Rejected;
            }
            // An ack held back names no blocked ring, so the caller does not wait: the completion
            // it has to read is there already.
            auto const status = irq_disp.ack();
            return status == Status::ShouldWait ? RouteOutcome::NoCompletionSlot
                                                : outcome_of(status);
        }
        case InterruptOp::Unbind: {
            if (!(held_rights & Rights::Read)) {
                return RouteOutcome::Rejected;
            }
            return outcome_of(irq_disp.unbind_ring());
        }
        case InterruptOp::Trigger: {
            if (!(held_rights & Rights::Signal)) {
                return RouteOutcome::Rejected;
            }
            auto const ts = sqe.read_inline<u64>();
            if (!ts.has_value()) {
                return RouteOutcome::Rejected;
            }
            return outcome_of(irq_disp.trigger(static_cast<Instant>(*ts)));
        }
    }
    return RouteOutcome::Rejected;
}

auto EventBroker::route_timer_op(object::HandleTable &caller_table,
                                 object::TimerDispatcher &timer_disp, Rights const held_rights,
                                 SubmissionEntry const &sqe,
                                 RingId *const blocked_ring_out) noexcept -> RouteOutcome {
    if (sqe.op != SubmissionOp::OneWay || !(held_rights & Rights::Read)) {
        return RouteOutcome::Rejected;
    }
    auto const op = static_cast<TimerOp>(sqe.ordinal);

    if (op == TimerOp::Cancel) {
        timer_disp.cancel();
        return RouteOutcome::Delivered;
    }

    if (op == TimerOp::ArmAbsolute) {
        auto const arm_req = sqe.read_inline<TimerArmPayload>();
        if (!arm_req.has_value()) {
            return RouteOutcome::Rejected;
        }
        RingId target_ring{};
        if (resolve_ring(caller_table, sqe.aux, &target_ring) != Status::Ok) {
            return RouteOutcome::Rejected;
        }

        // Cancel any previous arming first so re-arming on a full ring releases its old slot
        // before reserving the new credit.
        timer_disp.cancel();
        if (!reserve_async_slot(target_ring)) {
            *blocked_ring_out = target_ring;
            return RouteOutcome::NoCompletionSlot;
        }
        object::TimerDispatcher::RingSink const sink{
            .deliver = &EventBroker::deliver_ring_timer,
            .release = &EventBroker::release_ring_timer_credit,
            .context = this,
            .ring_id = pack_ring_id(target_ring),
            .key = arm_req->timer_badge,
        };
        if (timer_disp.arm_ring(to_kernel_deadline(arm_req->deadline), sink) != Status::Ok) {
            release_async_slots(target_ring);
            return RouteOutcome::Rejected;
        }
        return RouteOutcome::Delivered;
    }
    return RouteOutcome::Rejected;
}

// =============================================================================
// Chained & Delegated-Handle Transactions (`FrameSlice`, `HandleTransfer`, `SQE_FLAG_CHAIN`)
// =============================================================================

auto EventBroker::commit_chain_transaction(ustl::Arc<object::HandleTable> caller_table,
                                           RingId const source_ring,
                                           ours::Uandle const source_ring_handle,
                                           std::span<SubmissionEntry const> const chain,
                                           RingId *const blocked_ring_out,
                                           u32 *const answered_out) noexcept -> RouteOutcome {
    *answered_out = 0u;
    struct PreparedStep {
        bool is_send = false;
        bool is_reply = false;
        RingId dst_ring{};
        RingId reply_ring{};
        u32 consumed_local_slot = 0;
        u32 consumed_gen = 0;
        u32 minted_local_slot = 0;
        u32 minted_gen = 0;
        bool has_minted_reply = false;
        bool has_credit = false;
        CompletionEntry cqe{};
        DelegatedPayloadCleanup cleanup{};
    };
    std::array<PreparedStep, MAX_CHAIN_LENGTH> steps{};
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
            return RouteOutcome::NoCompletionSlot;
        }
        return RouteOutcome::Backpressured;
    };

    for (usize i = 0; i < chain.size(); ++i) {
        auto const &sqe = chain[i];
        PreparedStep step{};
        EndpointTarget endpoint{};
        u64 sender_badge = 0;

        if (sqe.op == SubmissionOp::Reply) {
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
            step.cqe = CompletionEntry{
                .kind = CompletionKind::RpcResponse,
                .mode = sqe.mode,
                .inline_size = sqe.inline_size,
                .status = 0,
                .correlation_id = entry.correlation_id,
                .sender_badge = 0,
                .reply = ours::Uandle::Invalid,
                .ordinal = sqe.ordinal,
                .payload = sqe.payload,
            };
        } else if (sqe.op == SubmissionOp::Send || sqe.op == SubmissionOp::OneWay) {
            if (chain.size() == 1u && sqe.mode == PayloadMode::Inline) {
                u32 one = 0;
                return commit_fast_inline_run(*caller_table, source_ring, source_ring_handle, chain,
                                              &one, blocked_ring_out);
            }
            if (!is_object_uandle(sqe.target) ||
                resolve_endpoint(*caller_table, sqe.target, &endpoint) != Status::Ok ||
                !endpoint.has(Rights::Write)) {
                rollback_steps(prepared);
                return RouteOutcome::Rejected;
            }
            sender_badge = endpoint.badge_value();
            RingId wait_ring{};
            auto const chosen =
                select_endpoint_worker_fast(*endpoint.endpoint, sender_badge, &wait_ring);
            if (!chosen.has_value()) {
                rollback_steps(prepared);
                if (blocked_ring_out != nullptr) {
                    *blocked_ring_out = wait_ring;
                }
                return chosen.error();
            }
            step.dst_ring = *chosen;
            if (!ring_is_live(step.dst_ring)) {
                rollback_steps(prepared);
                return RouteOutcome::Rejected;
            }

            if (sqe.op == SubmissionOp::Send) {
                if (sqe.aux == source_ring_handle) {
                    step.reply_ring = source_ring;
                } else if (resolve_ring(*caller_table, sqe.aux, &step.reply_ring) != Status::Ok) {
                    rollback_steps(prepared);
                    return RouteOutcome::Rejected;
                }
                step.is_send = true;
                if (!reserve_async_slot(step.reply_ring)) {
                    rollback_steps(prepared);
                    if (blocked_ring_out != nullptr) {
                        *blocked_ring_out = step.reply_ring;
                    }
                    return RouteOutcome::NoCompletionSlot;
                }
                step.has_credit = true;
            }

            step.cqe = CompletionEntry{
                .kind = step.is_send ? CompletionKind::RpcRequest : CompletionKind::OneWayMessage,
                .mode = sqe.mode,
                .inline_size = sqe.inline_size,
                .status = 0,
                .correlation_id = sqe.correlation_id,
                .sender_badge = sender_badge,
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
                if (dst_rt.live_generation != step.dst_ring.generation ||
                    (endpoint.badge && endpoint.badge->is_revoked())) {
                    refused = RouteOutcome::Rejected;
                } else if (free_replies == 0u) {
                    refused = RouteOutcome::Backpressured;
                } else {
                    auto const r_slot = static_cast<u32>(std::countr_zero(free_replies));
                    dst_rt.reply_used_mask |= (u64{1} << r_slot);
                    auto const odd_gen = (dst_rt.reply_gens[r_slot] + 1u) & REPLY_GENERATION_MASK;
                    dst_rt.reply_gens[r_slot] = odd_gen;
                    dst_rt.reply_entries[r_slot] = LocalReplyEntry{
                        .client_reply_ring = step.reply_ring,
                        .correlation_id = step.cqe.correlation_id,
                        .badge_serial = endpoint.badge_serial(),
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
        if (sqe.mode != PayloadMode::Inline) {
            auto dst_table = ring_receiver_table(step.dst_ring);
            if (!dst_table ||
                !prepare_delegated_payload(caller_table, dst_table, sqe, step.cqe, step.cleanup)) {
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
// Main `enter_ring` Entry Point & Synthetic IRQ Posting
// =============================================================================

auto EventBroker::enter_ring(ustl::Arc<object::HandleTable> caller_table,
                             ours::Uandle const ring_handle, u32 const max_submit,
                             EventRingEnterOptions const options, Instant const deadline,
                             u32 *const submitted_out, u32 *const cq_ready_out) -> Status {
    if (!caller_table) {
        return Status::InvArgs;
    }
    ustl::Arc<object::EventRingDispatcher> ring_disp;
    if (auto const st = caller_table->get_dispatcher(ring_handle, Rights::Read, &ring_disp);
        st != Status::Ok) {
        return st;
    }
    return enter_ring(ustl::move(caller_table), *ring_disp, ring_handle, max_submit, options,
                      deadline, submitted_out, cq_ready_out);
}

auto EventBroker::enter_ring(ustl::Arc<object::HandleTable> caller_table,
                             object::EventRingDispatcher const &ring,
                             ours::Uandle const ring_handle, u32 const max_submit,
                             EventRingEnterOptions const options, Instant const deadline,
                             u32 *const submitted_out, u32 *const cq_ready_out) -> Status {
    if (!caller_table || has_unknown_enter_options(options) || submitted_out == nullptr ||
        cq_ready_out == nullptr) {
        return Status::InvArgs;
    }

    RingId const ring_id = unpack_ring_id(ring.ring_id());
    if (!ring_id.alive() || ring_id.index >= MAX_RINGS) {
        return Status::BadHandle;
    }
    auto &rt = m_ring_runtimes[ring_id.index];
    if (rt.fast_generation.load(std::memory_order_acquire) != ring_id.generation) {
        return Status::BadHandle;
    }

    if (rt.receiver_table_koid.load(std::memory_order_acquire) != caller_table->koid()) {
        set_ring_receiver_table(ring_id, caller_table);
    }
    // If any sender was parked in WaitSend waiting for us to drain CQ entries in user space, wake
    // them immediately now that user space has re-entered the kernel.
    if (rt.space_waiters.load(std::memory_order_acquire) > 0u) {
        rt.space_wake_event.signal();
    }

    auto const wait_deadline = to_kernel_deadline(deadline);
    bool const wait_send = !!(options & EventRingEnterOptions::WaitSend);

    u32 total_delivered = 0;
    u32 remaining_budget = max_submit;
    bool out_of_slots = false;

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
            DynamicRingView const sq_dyn{rt.sq_base, rt.sq_capacity};
            auto sq = sq_dyn.sq_view();
            static constexpr u32 SQ_WINDOW = 16;
            alignas(SubmissionEntry)
                std::byte raw_window[(SQ_WINDOW + MAX_CHAIN_LENGTH) * sizeof(SubmissionEntry)];
            auto *const snapshot = reinterpret_cast<SubmissionEntry *>(raw_window);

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
                auto const peek_cap = chunk_budget + static_cast<u32>(MAX_CHAIN_LENGTH);
                auto const peek_count = *avail_res < peek_cap ? *avail_res : peek_cap;
                for (u32 i = 0; i < peek_count; ++i) {
                    snapshot[i] = sq.peek_at(i);
                }

                u32 cursor = 0;
                while (cursor < limit) {
                    auto const &head_sqe = snapshot[cursor];
                    bool const is_fast_inline = (head_sqe.flags & SQE_FLAG_CHAIN) == 0u &&
                                                head_sqe.mode == PayloadMode::Inline;

                    if (is_fast_inline) {
                        u32 committed = 0;
                        auto const outcome = commit_fast_inline_run(
                            *caller_table, ring_id, ring_handle,
                            std::span<SubmissionEntry const>{snapshot + cursor, limit - cursor},
                            &committed, &blocked_dst);
                        if (outcome == RouteOutcome::Backpressured) {
                            hit_backpressure = true;
                            break;
                        }
                        if (outcome == RouteOutcome::NoCompletionSlot) {
                            out_of_slots = true;
                            break;
                        }
                        if (outcome == RouteOutcome::Rejected) {
                            auto const skipped = committed > 0u ? committed : 1u;
                            if (!fail_refused_sends(*caller_table, ring_id, ring_handle,
                                                    {snapshot + cursor, skipped}, 0u,
                                                    &blocked_dst)) {
                                out_of_slots = true;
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
                        if (chain_len >= MAX_CHAIN_LENGTH) {
                            malformed = true;
                            break;
                        }
                        auto const &e = snapshot[cursor + chain_len];
                        ++chain_len;
                        if ((e.flags & SQE_FLAG_CHAIN) == 0u) {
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
                            if ((skipped.flags & SQE_FLAG_CHAIN) == 0u) {
                                break;
                            }
                        }
                        if (!fail_refused_sends(*caller_table, ring_id, ring_handle,
                                                {snapshot + cursor, end - cursor}, 0u,
                                                &blocked_dst)) {
                            out_of_slots = true;
                            break;
                        }
                        cursor = end;
                        continue;
                    }
                    if (cursor + static_cast<u32>(chain_len) > limit && cursor > 0u) {
                        break;
                    }

                    u32 answered = 0;
                    auto const outcome = commit_chain_transaction(
                        caller_table, ring_id, ring_handle,
                        std::span<SubmissionEntry const>{snapshot + cursor, chain_len},
                        &blocked_dst, &answered);
                    if (outcome == RouteOutcome::Backpressured) {
                        hit_backpressure = true;
                        break;
                    }
                    if (outcome == RouteOutcome::NoCompletionSlot ||
                        (outcome == RouteOutcome::Rejected &&
                         !fail_refused_sends(*caller_table, ring_id, ring_handle,
                                             {snapshot + cursor, chain_len}, answered,
                                             &blocked_dst))) {
                        out_of_slots = true;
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
                if (hit_backpressure || out_of_slots || cursor == 0u) {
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
        !!(options & EventRingEnterOptions::Wait) && (!out_of_slots || blocked_dst == ring_id);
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

auto EventBroker::post_irq(object::HandleTable &caller_table, ours::Uandle const ring_handle,
                           u64 const irq_vector, u64 const timestamp) -> Status {
    RingId ring_id{};
    if (auto const st = resolve_ring(caller_table, ring_handle, &ring_id); st != Status::Ok) {
        return st;
    }
    // No slot was set aside for this one, so it takes none of the slots set aside for others.
    return push_cqe_to_ring(ring_id, make_irq_cqe(irq_vector, timestamp));
}

// =============================================================================
// Delegated Payload Transfer (`FrameSlice`, `HandleTransfer`) & Reply Cleanup
// =============================================================================

auto EventBroker::rollback_delegated_payload(DelegatedPayloadCleanup &cleanup) noexcept -> void {
    if (cleanup.obj_count == 0u || !cleanup.dst_table) {
        return;
    }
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

auto EventBroker::prepare_delegated_payload(ustl::Arc<object::HandleTable> src_table,
                                            ustl::Arc<object::HandleTable> dst_table,
                                            SubmissionEntry const &sqe, CompletionEntry &cqe,
                                            DelegatedPayloadCleanup &cleanup) noexcept -> bool {
    if (sqe.mode == PayloadMode::Inline) {
        return true;
    }
    if (!src_table || !dst_table) {
        return false;
    }
    bool const same_table = (src_table.as_ptr() == dst_table.as_ptr());

    if (sqe.mode == PayloadMode::FrameSlice) {
        auto const slice = sqe.read_frame_slice();
        if (!slice.has_value() || !is_object_uandle(slice->frame)) {
            return false;
        }
        ustl::Arc<object::VmoDispatcher> vmo_disp{};
        Rights held_rights = Rights::None;
        auto const required = same_table ? (Rights::Read | Rights::Duplicate)
                                         : (Rights::Read | Rights::Duplicate | Rights::Transfer);
        if (src_table->get_dispatcher_with_rights(slice->frame, required, &vmo_disp,
                                                  &held_rights) != Status::Ok) {
            return false;
        }
        auto const size_bytes = vmo_disp->size();
        if (slice->length > size_bytes || slice->offset > size_bytes - slice->length) {
            return false;
        }
        auto const ro_rights = Rights::Read | (held_rights & Rights::Map);
        ustl::Box<object::Handle> borrowed{};
        if (src_table->duplicate(slice->frame, ro_rights, &borrowed) != Status::Ok) {
            return false;
        }
        auto const dst_h = dst_table->add(ustl::move(borrowed));
        cleanup = DelegatedPayloadCleanup{
            .src_table = src_table,
            .dst_table = dst_table,
            .obj_count = 1,
            .was_move = false,
        };
        cleanup.dst_obj_handles[0] = dst_h;
        FrameSliceDesc delivered = *slice;
        delivered.frame = dst_h;
        std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
        return true;
    }

    if (sqe.mode != PayloadMode::HandleTransfer) {
        return false;
    }

    auto const xfer = sqe.read_handle_transfer();
    constexpr u8 KNOWN_XFER_FLAGS = HANDLE_XFER_MINT_BADGE | HANDLE_XFER_FRAME_SLICE;
    if (!xfer.has_value() || xfer->count == 0u || xfer->count > HANDLE_XFER_MAX ||
        (xfer->flags & ~KNOWN_XFER_FLAGS) != 0u ||
        (xfer->op != HandleTransferOp::Move && xfer->op != HandleTransferOp::Duplicate)) {
        return false;
    }

    bool const is_move = (xfer->op == HandleTransferOp::Move);
    bool const mint_badge = (xfer->flags & HANDLE_XFER_MINT_BADGE) != 0u;
    bool const frame_slice = (xfer->flags & HANDLE_XFER_FRAME_SLICE) != 0u;
    if (mint_badge && (is_move || frame_slice || xfer->count != 1u || xfer->aux_badge == 0u)) {
        return false;
    }
    if (frame_slice && xfer->count != 1u) {
        return false;
    }

    for (u8 i = 0; i < xfer->count; ++i) {
        if (!is_object_uandle(xfer->handles[i])) {
            return false;
        }
    }

    cleanup = DelegatedPayloadCleanup{
        .src_table = src_table,
        .dst_table = dst_table,
        .obj_count = 0,
        .was_move = is_move,
    };
    HandleTransferDesc delivered = *xfer;

    std::array<ustl::Box<object::Handle>, HANDLE_XFER_MAX> staged_objs{};
    auto rollback_all = [&]() noexcept -> bool {
        for (u8 i = 0; i < xfer->count; ++i) {
            if (is_move && staged_objs[i] && !cleanup.moved_orig_objs[i]) {
                cleanup.moved_orig_objs[i] = ustl::move(staged_objs[i]);
            }
        }
        rollback_delegated_payload(cleanup);
        return false;
    };

    auto const req_rights = xfer->rights_mask;
    if (is_move) {
        std::array<ustl::Box<object::Handle>, HANDLE_XFER_MAX> taken{};
        auto const rm_st = src_table->remove_for_transfer(xfer->handles.data(), xfer->count,
                                                          nullptr, taken.data());
        for (u8 i = 0; i < xfer->count; ++i) {
            if (taken[i]) {
                cleanup.moved_orig_objs[i] = ustl::move(taken[i]);
                cleanup.obj_count = i + 1u;
            }
        }
        if (rm_st != Status::Ok) {
            return rollback_all();
        }
        for (u8 i = 0; i < xfer->count; ++i) {
            auto &orig = cleanup.moved_orig_objs[i];
            auto const type = orig->dispatcher()->type();
            auto const held_rights = orig->rights();
            if (type == ObjectType::Channel || type == ObjectType::Port ||
                (frame_slice && (type != ObjectType::Vmo || !(held_rights & Rights::Read))) ||
                (req_rights != Rights::SameRights &&
                 (std::to_underlying(req_rights) & ~std::to_underlying(held_rights)) != 0u)) {
                return rollback_all();
            }
            if (req_rights != Rights::SameRights && req_rights != held_rights) {
                auto narrowed = object::Handle::clone(orig.as_ptr_mut(), req_rights);
                if (!narrowed) {
                    return rollback_all();
                }
                staged_objs[i] = ustl::move(narrowed);
            } else {
                staged_objs[i] = ustl::move(orig);
            }
        }
    } else {
        for (u8 i = 0; i < xfer->count; ++i) {
            auto const src_h = xfer->handles[i];
            ustl::Arc<object::Dispatcher> disp{};
            Rights held_rights = Rights::None;
            if (src_table->get_untyped(src_h, &disp, &held_rights) != Status::Ok ||
                (disp->type() == ObjectType::Channel || disp->type() == ObjectType::Port) ||
                (frame_slice &&
                 (disp->type() != ObjectType::Vmo || !(held_rights & Rights::Read))) ||
                (!same_table && !(held_rights & Rights::Transfer))) {
                return rollback_all();
            }
            if (mint_badge) {
                ustl::Box<object::Handle> minted{};
                if (src_table->mint(src_h, req_rights, xfer->aux_badge, &minted) != Status::Ok) {
                    return rollback_all();
                }
                staged_objs[i] = ustl::move(minted);
            } else {
                ustl::Box<object::Handle> dup{};
                if (src_table->duplicate(src_h, req_rights, &dup) != Status::Ok) {
                    return rollback_all();
                }
                staged_objs[i] = ustl::move(dup);
            }
        }
    }

    for (u8 i = 0; i < xfer->count; ++i) {
        auto const final_rights = staged_objs[i]->rights();
        if (auto const *const ring_disp =
                staged_objs[i]->dispatcher()->as<object::EventRingDispatcher>();
            ring_disp != nullptr && !!(final_rights & Rights::Read)) {
            set_ring_receiver_table(unpack_ring_id(ring_disp->ring_id()), dst_table);
        }
        auto const new_h = dst_table->add(ustl::move(staged_objs[i]));
        cleanup.dst_obj_handles[i] = new_h;
        cleanup.obj_count = i + 1u;
        delivered.handles[i] = new_h;
        if (xfer->count == 1u) {
            delivered.rights_mask = final_rights;
        }
    }

    std::memcpy(cqe.payload.data(), &delivered, sizeof(delivered));
    return true;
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
                rt.reply_gens[s] = (rt.reply_gens[s] + 1u) & REPLY_GENERATION_MASK;
            }
        }
    }
}

} // namespace ours::event_ring_k
