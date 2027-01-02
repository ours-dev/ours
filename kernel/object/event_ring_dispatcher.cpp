/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/reply_name.hpp>

#include <algorithm>
#include <bit>
#include <utility>

#include <gktl/defer.hpp>
#include <heap/new.hpp>

namespace ours::object {
namespace {
    /// Which ring a ReplyName means, for the one call that names a reply and no ring: closing it.
    /// Numbers are handed out in turn, so one comes back only after all the others.
    class RingNumbers final {
      public:
        /// None when every number is taken.
        [[nodiscard]]
        auto take(EventRingDispatcher &ring) -> ustl::Option<u32> {
            Guard guard{m_lock};
            for (u32 tried = 0; tried < m_rings.size(); ++tried) {
                auto const number = m_next;
                m_next = (m_next + 1) % static_cast<u32>(m_rings.size());
                if (m_rings[number] == nullptr) {
                    m_rings[number] = &ring;
                    return number;
                }
            }
            return ustl::NONE;
        }

        /// A ring gives its number back as it is destroyed.
        auto give_back(u32 const number) -> void {
            Guard guard{m_lock};
            m_rings[number] = nullptr;
        }

        /// Empty when no ring has |number|, or the one that has it is being destroyed.
        [[nodiscard]]
        auto find(u32 const number) -> ustl::Arc<EventRingDispatcher> {
            Guard guard{m_lock};
            if (number >= m_rings.size() || m_rings[number] == nullptr) {
                return {};
            }
            return ustl::Arc<EventRingDispatcher>::try_adopt(m_rings[number]);
        }

      private:
        lockdep::Lock<sync::Mutex> m_lock{lockdep::lock_class<struct RingNumbersLock>};
        u32 m_next TA_GUARDED(m_lock) = 0;
        std::array<EventRingDispatcher *, usize{1} << ReplyName::RING_BITS>
            m_rings TA_GUARDED(m_lock){};
    };

    RingNumbers RING_NUMBERS;

    auto failure_of(u32 const correlation_id, Status const why) -> CompletionEntry {
        return CompletionEntry{
            .kind = CompletionKind::RpcResponse,
            .mode = PayloadMode::Inline,
            .inline_size = 0,
            .status = static_cast<u8>(why),
            .correlation_id = correlation_id,
            .sender_badge = 0,
            .reply = ours::Uandle::Invalid,
            .ordinal = 0,
        };
    }
} // namespace

// =============================================================================
// Reservations and pending calls
// =============================================================================

EventRingReservation::EventRingReservation() = default;

EventRingReservation::EventRingReservation(ustl::Arc<EventRingDispatcher> ring, u32 const num_slots,
                                           bool const holds_call)
    : m_ring(std::move(ring)), m_num_slots(num_slots), m_holds_call(holds_call) {}

EventRingReservation::EventRingReservation(Self &&other) noexcept
    : m_ring(std::move(other.m_ring))
    , m_num_slots(std::exchange(other.m_num_slots, 0))
    , m_holds_call(std::exchange(other.m_holds_call, false)) {}

auto EventRingReservation::operator=(Self &&other) noexcept -> Self & {
    if (this != &other) {
        give_back();
        m_ring = std::move(other.m_ring);
        m_num_slots = std::exchange(other.m_num_slots, 0);
        m_holds_call = std::exchange(other.m_holds_call, false);
    }
    return *this;
}

EventRingReservation::~EventRingReservation() {
    give_back();
}

auto EventRingReservation::take_one() -> Self {
    DEBUG_ASSERT(m_num_slots != 0 && !m_holds_call, "no slot to split off");
    if (m_num_slots == 1) {
        return std::move(*this);
    }
    m_num_slots -= 1;
    return Self{m_ring, 1, false};
}

auto EventRingReservation::post(CompletionEntry const &cqe,
                                HandleTable const *const expected_receiver) -> Status {
    DEBUG_ASSERT(m_num_slots != 0 && !m_holds_call, "a completion without a slot");
    auto const status = [&] {
        Guard const guard{m_ring->m_ring_lock, IrqSaveAndPreemptDisable};
        if (expected_receiver != nullptr && m_ring->is_open() &&
            m_ring->m_receiver.as_ptr() != expected_receiver) {
            return Status::ShouldWait;
        }
        auto const placed = m_ring->post_locked(cqe, true);
        if (!placed) {
            return placed.unwrap_err();
        }
        m_ring->m_num_set_aside -= 1;
        m_num_slots -= 1;
        return Status::Ok;
    }();
    if (status != Status::Ok && status != Status::ShouldWait) {
        give_back();
    }
    return status;
}

auto EventRingReservation::post_and_keep(CompletionEntry const &cqe) -> ustl::Option<u32> {
    DEBUG_ASSERT(m_num_slots != 0 && !m_holds_call, "a completion without a slot");
    Guard const guard{m_ring->m_ring_lock, IrqSaveAndPreemptDisable};
    auto const placed = m_ring->post_locked(cqe, true);
    if (!placed) {
        return ustl::NONE;
    }
    return *placed;
}

auto EventRingReservation::is_unread(u32 const position) const -> bool {
    if (!m_ring) {
        return false;
    }
    Guard const guard{m_ring->m_ring_lock, IrqSave};
    if (!m_ring->is_open()) {
        return false;
    }
    // Both counters wrap, so the test is whether |position| lies in [head, tail).
    auto const head = m_ring->m_view.cq_ctrl().head.load(std::memory_order_acquire);
    return position - head < m_ring->m_cq_tail - head;
}

auto EventRingReservation::give_back() -> void {
    if (m_num_slots == 0) {
        return;
    }
    {
        Guard const guard{m_ring->m_ring_lock, IrqSaveAndPreemptDisable};
        m_ring->m_num_set_aside -= m_num_slots;
        if (m_holds_call) {
            m_ring->m_num_calls_promised -= m_num_slots;
        }
    }
    m_num_slots = 0;
    m_holds_call = false;
    m_ring->m_space_waiters.wake_all();
}

auto PendingCall::fail(Status const why) -> void {
    // Fails only when the caller's ring has closed or its words are spoilt: nobody is left to tell.
    auto _ = answer.post(failure_of(correlation_id, why));
}

// =============================================================================
// Creation and closing
// =============================================================================

EventRingDispatcher::EventRingDispatcher(KernelHandle<EndpointDispatcher> endpoint,
                                         ustl::Arc<mm::VmObjectPaged> memory,
                                         DynamicRingView const view,
                                         ustl::Arc<HandleTable> receiver)
    : m_endpoint(std::move(endpoint))
    , m_memory(std::move(memory))
    , m_view(view)
    , m_receiver(std::move(receiver))
    , m_receiver_koid(0) {}

EventRingDispatcher::~EventRingDispatcher() {
    if (m_number) {
        RING_NUMBERS.give_back(*m_number);
    }
}

auto EventRingDispatcher::create(ustl::Arc<HandleTable> receiver,
                                 EventRingCreateOptions const options) -> ktl::Result<NewRing> {
    auto const capacity = event_ring_capacity_from_options(options);
    if (!receiver || capacity == 0) {
        return ustl::err(Status::InvArgs);
    }
    auto const size = event_ring_vmo_bytes_for_capacity(capacity);

    NewRing made;
    auto const allocated =
        size == PAGE_SIZE
            ? VmoDispatcher::create_resident(size, made.memory, made.memory_rights)
            : VmoDispatcher::create_contiguous(size, 0, made.memory, made.memory_rights);
    if (allocated != Status::Ok) {
        return ustl::err(allocated);
    }
    auto memory = made.memory.dispatcher()->paged();
    PhysAddr base{};
    if (auto const status = memory->lookup_contiguous(0, size, &base); status != Status::Ok) {
        return ustl::err(status);
    }
    if (!mm::PhysMap::is_valid_phys_addr(base) ||
        !mm::PhysMap::is_valid_phys_addr(base + (size - 1))) {
        return ustl::err(Status::InternalError);
    }
    DynamicRingView const view{mm::PhysMap::phys_to_virt<void>(base), static_cast<u32>(capacity)};
    view.reset();

    KernelHandle<EndpointDispatcher> endpoint;
    Rights ignored = Rights::None;
    if (auto const status = EndpointDispatcher::create(&endpoint, &ignored); status != Status::Ok) {
        return ustl::err(status);
    }

    auto const koid = receiver->koid();
    auto self = ustl::Arc<Self>::adopt(new (mm::ALLOC_KERNEL) Self(
        std::move(endpoint), std::move(memory), view, std::move(receiver)));
    if (!self) {
        return ustl::err(Status::NoMemory);
    }
    self->m_receiver_koid.store(koid, std::memory_order_release);
    self->m_number = RING_NUMBERS.take(*self);
    if (!self->m_number) {
        return ustl::err(Status::NoResource);
    }
    [[maybe_unused]]
    auto const attached = self->m_endpoint.dispatcher()->attach(self);
    DEBUG_ASSERT(attached, "a new endpoint has room for a worker");

    made.ring_rights = default_right();
    made.ring = adopt_new(std::move(self));
    return ustl::ok(std::move(made));
}

auto EventRingDispatcher::on_zero_handles() -> void {
    close();
}

auto EventRingDispatcher::close() -> void {
    // Dropped after the lock: it may be the last reference to a table full of handles.
    ustl::Arc<HandleTable> receiver;
    {
        Guard const guard{m_ring_lock, IrqSaveAndPreemptDisable};
        m_is_open.store(false, std::memory_order_release);
        receiver = std::move(m_receiver);
        m_receiver_koid.store(0, std::memory_order_release);
    }
    m_cq_waiters.wake_all();
    m_space_waiters.wake_all();

    // No call is recorded on a closed ring, so this ends. One at a time, each answered with this
    // lock let go, since its answer goes onto another ring.
    for (;;) {
        auto call = [&]() -> ustl::Option<PendingCall> {
            Guard const guard{m_ring_lock, IrqSave};
            if (m_calls_used == 0) {
                return ustl::NONE;
            }
            auto const index = static_cast<usize>(std::countr_zero(m_calls_used));
            return ustl::some(take_call_locked(m_calls[index]));
        }();
        if (!call) {
            return;
        }
        call->fail(Status::PeerClosed);
    }
}

auto EventRingDispatcher::set_receiver(ustl::Arc<HandleTable> table) -> ustl::Arc<HandleTable> {
    auto const koid = table->koid();
    Guard const guard{m_ring_lock, IrqSave};
    if (!is_open()) {
        return table;
    }
    m_receiver_koid.store(koid, std::memory_order_release);
    std::swap(m_receiver, table);
    return table;
}

auto EventRingDispatcher::receiver() -> ustl::Arc<HandleTable> {
    Guard const guard{m_ring_lock, IrqSave};
    return m_receiver;
}

auto EventRingDispatcher::is_receiver(HandleTable const &table) const -> bool {
    Guard const guard{m_ring_lock, IrqSave};
    return m_receiver.as_ptr() == &table;
}

// =============================================================================
// The completion queue
// =============================================================================

auto EventRingDispatcher::num_used_locked() const -> ktl::Result<u32> {
    if (!is_open()) {
        return ustl::err(Status::PeerClosed);
    }
    auto const &shared = m_view.cq_ctrl();
    auto const used = m_cq_tail - shared.head.load(std::memory_order_acquire);
    if (shared.capacity != m_view.capacity() ||
        shared.tail.load(std::memory_order_relaxed) != m_cq_tail || used > m_view.capacity()) {
        return ustl::err(Status::BadState);
    }
    return ustl::ok(used);
}

auto EventRingDispatcher::num_free_locked(u32 const num_used) const -> u32 {
    auto const taken = num_used + m_num_set_aside;
    return taken < m_view.capacity() ? m_view.capacity() - taken : 0;
}

auto EventRingDispatcher::place_locked(CompletionEntry const &cqe) -> u32 {
    auto const position = m_cq_tail;
    m_view.cq_entries()[position & (m_view.capacity() - 1)] = cqe;
    m_cq_tail = position + 1;
    m_view.cq_ctrl().tail.store(m_cq_tail, std::memory_order_release);
    return position;
}

auto EventRingDispatcher::post_locked(CompletionEntry const &cqe, bool const in_set_aside_slot)
    -> ktl::Result<u32> {
    auto const used = num_used_locked();
    if (!used) {
        return ustl::err(used.unwrap_err());
    }
    if (!in_set_aside_slot && num_free_locked(*used) == 0) {
        return ustl::err(Status::ShouldWait);
    }
    // A set-aside slot is missing only if the program moved its head backwards.
    if (*used == m_view.capacity()) {
        return ustl::err(Status::BadState);
    }
    auto const position = place_locked(cqe);
    m_cq_waiters.wake_all();
    return ustl::ok(position);
}

auto EventRingDispatcher::post(CompletionEntry const &cqe) -> Status {
    Guard const guard{m_ring_lock, IrqSaveAndPreemptDisable};
    auto const placed = post_locked(cqe, false);
    return placed ? Status::Ok : placed.unwrap_err();
}

auto EventRingDispatcher::reserve(ustl::Arc<EventRingDispatcher> &ring, u32 const want,
                                  For const what) -> EventRingReservation {
    auto granted = u32{0};
    {
        auto &self = *ring;
        Guard const guard{self.m_ring_lock, IrqSave};
        auto const used = self.num_used_locked();
        if (!used) {
            return {};
        }
        auto room = self.num_free_locked(*used);
        if (what == For::Answer && room != 0) {
            room -= 1;
        }
        if (what == For::Call) {
            room = std::min(room, self.num_free_calls_locked());
        }
        granted = std::min(want, room);
        self.m_num_set_aside += granted;
        if (what == For::Call) {
            self.m_num_calls_promised += granted;
        }
    }
    if (granted == 0) {
        return {};
    }
    return EventRingReservation{ring, granted, what == For::Call};
}

auto EventRingDispatcher::wait_for_room(bool const for_call, time::Deadline const &deadline)
    -> Status {
    // Before the look at the head: the ring's owner moves it without a lock, and only then wakes
    // whoever is waiting.
    auto const waiting = m_space_waiters.enter();
    {
        Guard const guard{m_ring_lock, IrqSave};
        auto const used = num_used_locked();
        if (!used) {
            return used.unwrap_err();
        }
        if (num_free_locked(*used) != 0 && (!for_call || num_free_calls_locked() != 0)) {
            return Status::Ok;
        }
    }
    return waiting.park(deadline);
}

auto EventRingDispatcher::wait_for_completion(bool const may_wait, time::Deadline const &deadline,
                                              u32 *const num_ready) -> Status {
    for (;;) {
        // Before the look, so that a completion queued after it ends the wait.
        auto const waiting = m_cq_waiters.enter();
        auto const used = [&] {
            Guard const guard{m_ring_lock, IrqSave};
            return num_used_locked();
        }();
        if (!used) {
            return used.unwrap_err() == Status::PeerClosed ? Status::Cancelled : used.unwrap_err();
        }
        if (*used != 0 || !may_wait) {
            *num_ready = *used;
            return Status::Ok;
        }
        if (auto const status = waiting.park(deadline); status != Status::Ok) {
            return status;
        }
    }
}

// =============================================================================
// Calls
// =============================================================================

auto EventRingDispatcher::num_free_calls_locked() const -> u32 {
    auto const taken = static_cast<u32>(std::popcount(m_calls_used)) + m_num_calls_promised;
    return taken < MAX_CALLS ? MAX_CALLS - taken : 0;
}

auto EventRingDispatcher::take_place_locked() -> CallSlot & {
    static_assert(MAX_CALLS == 64, "the places are the bits of a u64");
    DEBUG_ASSERT(m_calls_used != ~u64{0}, "a call with no place for it");
    // The first serial from the next whose place is free.
    auto const first = static_cast<int>(m_next_serial % MAX_CALLS);
    auto const skipped = static_cast<u32>(std::countr_zero(std::rotr(~m_calls_used, first)));
    auto const serial = (m_next_serial + skipped) & ReplyName::SERIAL_MASK;
    m_next_serial = serial + 1;
    m_calls_used |= u64{1} << (serial % MAX_CALLS);

    auto &slot = m_calls[serial % MAX_CALLS];
    slot.ring = this;
    slot.serial = serial;
    return slot;
}

auto EventRingDispatcher::place_group_locked(std::span<Message> const messages,
                                             std::span<CallSlot *const> const calls,
                                             EventRingReservation &answers) -> bool {
    auto *const badge = messages.front().badge;
    // The badge's own lock decides: a revocation finds the calls on the list, or is seen here.
    if (badge != nullptr && !(*badge)->add_calls({}, calls)) {
        return false;
    }
    auto next_call = calls.begin();
    for (auto &message: messages) {
        if (message.is_call) {
            auto &slot = **next_call;
            next_call += 1;
            slot.call = PendingCall{
                .answer = answers.take_one(),
                .correlation_id = message.cqe.correlation_id,
                .badge = badge != nullptr ? *badge : ustl::Arc<Badge>{},
            };
            message.cqe.reply = ReplyName{*m_number, slot.serial}.value();
        }
        place_locked(message.cqe);
    }
    return true;
}

auto EventRingDispatcher::find_call_locked(u32 const serial) -> CallSlot * {
    auto &slot = m_calls[serial % MAX_CALLS];
    if ((m_calls_used & (u64{1} << (serial % MAX_CALLS))) == 0 || slot.serial != serial) {
        return nullptr;
    }
    return &slot;
}

auto EventRingDispatcher::free_places_locked(std::span<CallSlot *const> const slots) -> void {
    for (auto const *const slot: slots) {
        m_calls_used &= ~(u64{1} << (slot->serial % MAX_CALLS));
    }
}

auto EventRingDispatcher::end_calls_locked(std::span<CallSlot *const> const slots) -> void {
    free_places_locked(slots);
    // Neighbours mostly share a badge, whose lock is then taken once for all of them.
    for (auto rest = slots; !rest.empty();) {
        auto &badge = rest.front()->call.badge;
        auto const same = static_cast<usize>(
            std::ranges::find_if_not(
                rest, [&](CallSlot const *const slot) { return slot->call.badge == badge; }) -
            rest.begin());
        if (badge) {
            badge->remove_calls({}, rest.first(same));
        }
        rest = rest.subspan(same);
    }
}

auto EventRingDispatcher::take_call_locked(CallSlot &slot) -> PendingCall {
    std::array const one{&slot};
    end_calls_locked(one);
    return std::move(slot.call);
}

auto EventRingDispatcher::take_call(u32 const serial) -> ustl::Option<PendingCall> {
    auto taken = [&]() -> ustl::Option<PendingCall> {
        Guard const guard{m_ring_lock, IrqSave};
        auto *const slot = find_call_locked(serial);
        if (slot == nullptr) {
            return ustl::NONE;
        }
        return ustl::some(take_call_locked(*slot));
    }();
    if (taken) {
        m_space_waiters.wake_all();
    }
    return taken;
}

auto EventRingDispatcher::preview_call(u32 const serial) -> ustl::Option<CallPreview> {
    Guard const guard{m_ring_lock, IrqSave};
    auto const *const slot = find_call_locked(serial);
    if (slot == nullptr) {
        return ustl::NONE;
    }
    return CallPreview{.caller = slot->call.answer.ring(),
                       .correlation_id = slot->call.correlation_id};
}

auto EventRingDispatcher::cancel_reply(HandleTable const &caller, ours::Uandle const reply)
    -> Status {
    auto const name = ReplyName::from(reply);
    if (!name) {
        return Status::BadHandle;
    }
    auto ring = RING_NUMBERS.find(name->ring_number());
    if (!ring || ring->m_receiver_koid.load(std::memory_order_acquire) != caller.koid()) {
        return Status::BadHandle;
    }
    auto call = ring->take_call(name->serial());
    if (!call) {
        return Status::BadHandle;
    }
    call->fail(Status::Cancelled);
    return Status::Ok;
}

// =============================================================================
// Messages to this ring, and answers
// =============================================================================

auto EventRingDispatcher::deliver(std::span<Message> const messages, EventRingReservation &answers)
    -> Delivery {
    DEBUG_ASSERT(messages.size() <= MAX_RUN, "a run longer than any");
    Delivery done;
    Guard const guard{m_ring_lock, IrqSaveAndPreemptDisable};
    auto const used = num_used_locked();
    if (!used) {
        done.why = used.unwrap_err();
        return done;
    }
    auto room = num_free_locked(*used);
    auto num_free_calls = num_free_calls_locked();
    // One group of neighbours with the same badge at a time, so that its lock is taken once.
    for (auto rest = messages; !rest.empty() && done.why == Status::Ok;) {
        Run<CallSlot *> calls;
        usize size = 0;
        for (auto const &message: rest) {
            if (message.badge != rest.front().badge) {
                break;
            }
            done.lacks_call_slot = message.is_call && num_free_calls == 0;
            if (room == 0 || done.lacks_call_slot) {
                done.why = Status::ShouldWait;
                break;
            }
            if (message.is_call) {
                num_free_calls -= 1;
                auto _ = calls.push_back(&take_place_locked());
            }
            room -= 1;
            size += 1;
        }
        if (size == 0) {
            break;
        }
        if (!place_group_locked(rest.first(size), calls, answers)) {
            free_places_locked(calls);
            done.why = Status::BadHandle;
            break;
        }
        done.count += size;
        rest = rest.subspan(size);
    }
    if (done.count != 0) {
        m_cq_waiters.wake_all();
    }
    return done;
}

auto EventRingDispatcher::deliver_reserved(EventRingReservation &room, Message &message,
                                           EventRingReservation &answer,
                                           HandleTable const *const expected_receiver) -> Status {
    DEBUG_ASSERT(room.ring().as_ptr() == this && room.num_slots() == 1 &&
                     room.m_holds_call == message.is_call,
                 "a message with a slot of another kind, or of another ring");
    Guard const guard{m_ring_lock, IrqSaveAndPreemptDisable};
    auto const used = num_used_locked();
    if (!used) {
        return used.unwrap_err();
    }
    if (expected_receiver != nullptr && m_receiver.as_ptr() != expected_receiver) {
        return Status::ShouldWait;
    }
    if (*used == m_view.capacity()) {
        return Status::BadState;
    }
    Run<CallSlot *> call;
    if (message.is_call) {
        auto _ = call.push_back(&take_place_locked());
    }
    if (!place_group_locked({&message, 1}, call, answer)) {
        free_places_locked(call);
        return Status::BadHandle;
    }
    m_num_set_aside -= 1;
    m_num_calls_promised -= message.is_call ? 1 : 0;
    room.m_num_slots = 0;
    room.m_holds_call = false;
    m_cq_waiters.wake_all();
    return Status::Ok;
}

auto EventRingDispatcher::answer(std::span<PendingCall> const calls,
                                 std::span<CompletionEntry const> const answers) -> Status {
    Guard const guard{m_ring_lock, IrqSaveAndPreemptDisable};
    auto const used = num_used_locked();
    if (!used) {
        return used.unwrap_err();
    }
    // Short only if the program moved its head backwards; what does not fit is then lost.
    auto const fits = std::min(answers.size(), usize{m_view.capacity() - *used});
    for (auto const &cqe: answers.first(fits)) {
        place_locked(cqe);
    }
    for (auto &call: calls) {
        DEBUG_ASSERT(call.answer.ring().as_ptr() == this, "an answer to another ring");
        m_num_set_aside -= std::exchange(call.answer.m_num_slots, 0);
    }
    m_cq_waiters.wake_all();
    return Status::Ok;
}
} // namespace ours::object
