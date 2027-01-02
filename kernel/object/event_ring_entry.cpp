/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// EventRingDispatcher::enter(): the submission queue read, and its entries
// delivered.
//
//   - An inline entry on its own goes with the entries next to it that go the
//     same way: a run of messages to one ring, or of answers to one caller, is
//     queued in one hold of that ring's lock.
//   - A chain, or an entry that carries handles, goes in two phases. prepare()
//     looks everything up, sets aside every slot and makes every copy; whatever
//     fails there has changed nothing that anybody can see. commit() holds all
//     the handle tables concerned, looks the handles to move up again, and only
//     then delivers.
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/interrupt_dispatcher.hpp>
#include <ours/object/reply_name.hpp>
#include <ours/object/timer_dispatcher.hpp>
#include <ours/syscall.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <utility>

#include <cstring>

namespace ours::object {
namespace {
    auto is_chained(SubmissionEntry const &entry) -> bool {
        return (entry.flags & SQE_FLAG_CHAIN) != 0;
    }

    auto message_of(SubmissionEntry const &entry, u64 const badge) -> CompletionEntry {
        auto const is_call = entry.op == SubmissionOp::Send;
        return CompletionEntry{
            .kind = is_call ? CompletionKind::RpcRequest : CompletionKind::OneWayMessage,
            .mode = entry.mode,
            .inline_size = entry.inline_size,
            .status = 0,
            .correlation_id = entry.correlation_id,
            .sender_badge = badge,
            .reply = ours::Uandle::Invalid,
            .ordinal = entry.ordinal,
            .payload = entry.payload,
        };
    }

    auto answer_of(SubmissionEntry const &entry, u32 const correlation_id) -> CompletionEntry {
        return CompletionEntry{
            .kind = CompletionKind::RpcResponse,
            .mode = entry.mode,
            .inline_size = entry.inline_size,
            .status = 0,
            .correlation_id = correlation_id,
            .sender_badge = 0,
            .reply = ours::Uandle::Invalid,
            .ordinal = entry.ordinal,
            .payload = entry.payload,
        };
    }

    auto has_passed(time::Deadline const &deadline) -> bool {
        return deadline.when() <= time::SteadyClock::now();
    }

    /// Whether an entry may carry a handle to |object|. A port or a channel would let the two
    /// processes reach each other past the ring.
    auto may_be_sent(Dispatcher const &object) -> bool {
        return object.type() != ObjectType::Channel && object.type() != ObjectType::Port;
    }
} // namespace

class EventRingDispatcher::Entry final {
    using Ring = EventRingDispatcher;

  public:
    Entry(Ring &ring, ustl::Arc<HandleTable> &caller, ours::Uandle const own_handle)
        : m_own(ustl::Arc<Ring>::adopt(&ring)), m_caller(caller), m_own_handle(own_handle) {}

    enum class Outcome : u8 {
        Delivered,
        /// Used up without a delivery.
        Rejected,
        /// Stays queued: the destination has no room (held_back()), and only its owner makes some.
        Backpressured,
        /// Stays queued: a completion slot is missing on the ring that is to get an answer, a
        /// timer's or an interrupt's completion, or an interrupt's last completion is unread. Only
        /// that ring's owner helps, by draining it, so waiting for room would be for nothing.
        NoCompletionSlot,
        /// Nothing was done: the ring chosen has closed since it was looked up, and another may
        /// serve in its place. The next look finds it, or finds none.
        Again,
    };

    /// Where an entry that stays queued was held back. Empty when nothing is to be waited for.
    struct HeldBack {
        ustl::Arc<Ring> at;
        bool for_call = false;
    };

    [[nodiscard]]
    auto held_back() -> HeldBack & {
        return m_held_back;
    }

    /// What drain() made of the submission queue.
    struct Drained {
        u32 num_delivered = 0;
        /// Delivered while an entry stays queued, and why.
        Outcome last = Outcome::Delivered;
    };

    /// Takes up to |budget| entries off the queue, which is lowered by as many.
    ///
    /// Returns:
    ///   - what it did; BadState when the program has spoilt the queue's words.
    [[nodiscard]]
    auto drain(u32 &budget, bool &discarding_chain) -> ktl::Result<Drained>;

  private:
    /// What a handle that messages go through names.
    struct Target {
        ours::Uandle handle = ours::Uandle::Invalid;
        ustl::Arc<EndpointDispatcher> endpoint;
        ustl::Arc<Badge> badge;
        Rights rights = Rights::None;
        /// The rings serving it, as they were when it was looked up.
        EndpointDispatcher::Workers workers;

        [[nodiscard]]
        auto has(Rights const needed) const -> bool {
            return (rights & needed) == needed;
        }

        [[nodiscard]]
        auto badge_value() const -> u64 {
            return badge ? badge->value() : 0;
        }
    };

    /// The handles an entry carries, looked up and, where it asks for copies, copied.
    struct Parcel {
        u8 count = 0;
        bool is_move = false;
        bool is_slice = false;
        ustl::Arc<HandleTable> to;
        std::array<ours::Uandle, HANDLE_XFER_MAX> sources{};
        std::array<Rights, HANDLE_XFER_MAX> rights{};
        std::array<ustl::Box<Handle>, HANDLE_XFER_MAX> copies;
        /// Found again in commit(), for a move.
        std::array<Handle *, HANDLE_XFER_MAX> moving{};
        /// The tables that rings among the handles delivered to until now.
        std::array<ustl::Arc<HandleTable>, HANDLE_XFER_MAX> last_receivers;
    };

    /// One entry of a chain, ready to be committed.
    struct Step {
        Message message;
        ustl::Arc<Ring> to;
        /// The message's slot on |to|. Empty for an answer, which takes the one its call set aside.
        EventRingReservation room;
        /// A call's slot for its answer.
        EventRingReservation answer;
        ustl::Arc<Badge> badge;
        /// The call an answer ends.
        ustl::Option<u32> answers_serial;
        /// A call commit() is done with, kept until the tables are let go.
        PendingCall call;
        Parcel parcel;
    };
    using Steps = std::array<Step, MAX_CHAIN_LENGTH>;

    /// Delivers the run of inline entries |entries| starts with, |taken| of them.
    [[nodiscard]]
    auto send_run(std::span<SubmissionEntry const> entries, u32 &taken) -> Outcome;
    [[nodiscard]]
    auto answer_run(std::span<SubmissionEntry const> entries, u32 &taken) -> Outcome;

    /// Delivers |chain| whole, or not at all unless a ring closes or a badge is revoked meanwhile.
    [[nodiscard]]
    auto send_chain(std::span<SubmissionEntry const> chain) -> Outcome;
    [[nodiscard]]
    auto prepare(SubmissionEntry const &entry, std::span<Step const> before, Step &step) -> Outcome;
    [[nodiscard]]
    auto prepare_answer(SubmissionEntry const &entry, std::span<Step const> before, Step &step)
        -> bool;
    [[nodiscard]]
    auto pack(SubmissionEntry const &entry, std::span<Step const> before, Parcel &parcel) -> bool;
    [[nodiscard]]
    auto pack_frame_slice(SubmissionEntry const &entry, Parcel &parcel) -> bool;
    [[nodiscard]]
    auto pack_handles(SubmissionEntry const &entry, std::span<Step const> before, Parcel &parcel)
        -> bool;
    [[nodiscard]]
    auto commit(std::span<Step> steps) -> Outcome;
    [[nodiscard]]
    auto deliver(Step &step) -> Status;

    /// Writes the values the parcel's handles will have in its table into the completion.
    static auto address(Parcel const &parcel, CompletionEntry &cqe) -> void;
    /// Puts the parcel's handles into its table.
    auto hand_over(HandleTable::Exchange &exchange, Parcel &parcel) -> void;

    /// Answers with a failure every call among |refused|, entries that are used up undelivered.
    ///
    /// Returns:
    ///   - false: a ring that is to be told has no slot. Nothing was sent, and the entries have to
    ///     stay queued.
    [[nodiscard]]
    auto tell_refused(std::span<SubmissionEntry const> refused) -> bool;
    [[nodiscard]]
    auto refusal_of(SubmissionEntry const &entry, bool is_chained) -> Status;

    [[nodiscard]]
    auto find_target(ours::Uandle handle, Target &out) -> Status;
    /// The open ring |handle| names, with Read; empty otherwise.
    [[nodiscard]]
    auto find_ring(ours::Uandle handle) -> ustl::Arc<Ring>;

    /// The ring of |target| that gets the next message under |badge|; null, with held_back() set if every open one
    /// is full.
    [[nodiscard]]
    auto choose_worker(Target &target, u64 badge) -> Ring *;

    [[nodiscard]]
    auto run_endpoint_op(EndpointDispatcher &endpoint, SubmissionEntry const &entry) -> Outcome;
    [[nodiscard]]
    auto run_interrupt_op(InterruptDispatcher &interrupt, Rights held, SubmissionEntry const &entry)
        -> Outcome;
    [[nodiscard]]
    auto run_timer_op(TimerDispatcher &timer, Rights held, SubmissionEntry const &entry) -> Outcome;

    [[nodiscard]]
    auto hold_back(ustl::Arc<Ring> const &at, Outcome const why, bool const for_call = false)
        -> Outcome {
        m_held_back = HeldBack{.at = at, .for_call = for_call};
        return why;
    }

    static auto outcome_of(Status const status) -> Outcome {
        return status == Status::Ok ? Outcome::Delivered : Outcome::Rejected;
    }

    ustl::Arc<Ring> m_own;
    ustl::Arc<HandleTable> &m_caller;
    ours::Uandle const m_own_handle;
    HeldBack m_held_back;
};

// =============================================================================
// Looking things up
// =============================================================================

auto EventRingDispatcher::Entry::find_target(ours::Uandle const handle, Target &out) -> Status {
    ustl::Arc<Dispatcher> named;
    Rights rights = Rights::None;
    ustl::Arc<Badge> badge;
    if (auto const status = m_caller->get_untyped(handle, &named, &rights, &badge);
        status != Status::Ok) {
        return status;
    }
    auto endpoint = Dispatcher::downcast<EndpointDispatcher>(std::move(named));
    if (!endpoint) {
        return Status::BadType;
    }
    auto workers = endpoint->workers();
    out = Target{.handle = handle,
                 .endpoint = std::move(endpoint),
                 .badge = std::move(badge),
                 .rights = rights,
                 .workers = std::move(workers)};
    return Status::Ok;
}

auto EventRingDispatcher::Entry::find_ring(ours::Uandle const handle) -> ustl::Arc<Ring> {
    if (handle == m_own_handle) {
        return m_own;
    }
    ustl::Arc<Ring> ring;
    if (m_caller->get_dispatcher(handle, Rights::Read, &ring) != Status::Ok || !ring->is_open()) {
        return {};
    }
    return ring;
}

auto EventRingDispatcher::Entry::choose_worker(Target &target, u64 const badge) -> Ring * {
    auto &rings = target.workers;
    m_held_back = {};
    if (rings.empty()) {
        return nullptr;
    }
    if (rings.size() == 1) {
        return rings[0].as_ptr_mut();
    }
    // A badge keeps to its ring while that has room; without one, each in turn.
    auto const start = badge != 0 ? (badge ^ (badge >> 32)) % rings.size()
                                  : target.endpoint->take_turn() % rings.size();
    for (usize offset = 0; offset < rings.size(); ++offset) {
        auto *const ring = rings[(start + offset) % rings.size()].as_ptr_mut();
        Guard const guard{ring->m_ring_lock, IrqSave};
        if (auto const used = ring->num_used_locked(); used && ring->num_free_locked(*used) != 0) {
            return ring;
        }
    }
    m_held_back.at = rings[start];
    return nullptr;
}

// =============================================================================
// Runs of inline entries
// =============================================================================

auto EventRingDispatcher::Entry::answer_run(std::span<SubmissionEntry const> const entries,
                                            u32 &taken) -> Outcome {
    // A call is taken off this ring as its answer is read, and from then on this run owes it its
    // one completion. The answers go into the slots the calls set aside, so none is held back.
    Run<PendingCall> calls;
    Run<CompletionEntry> answers;
    {
        Run<CallSlot *> slots;
        Guard const guard{m_own->m_ring_lock, IrqSave};
        for (auto const &entry: entries.first(std::min(entries.size(), MAX_RUN))) {
            auto const name = ReplyName::from(entry.target);
            if (is_chained(entry) || entry.op != SubmissionOp::Reply ||
                entry.mode != PayloadMode::Inline || !name ||
                name->ring_number() != *m_own->m_number) {
                break;
            }
            auto *const slot = m_own->find_call_locked(name->serial());
            // A second answer to one call ends the run too, and is refused on its own.
            if (slot == nullptr || std::ranges::find(slots, slot) != slots.end() ||
                (!slots.empty() && slot->call.answer.ring() != slots[0]->call.answer.ring())) {
                break;
            }
            auto _ = slots.push_back(slot);
            auto _ = answers.push_back(answer_of(entry, slot->call.correlation_id));
        }
        m_own->end_calls_locked(slots);
        for (auto *const slot: slots) {
            auto _ = calls.push_back(std::move(slot->call));
        }
    }
    if (calls.empty()) {
        return Outcome::Rejected;
    }
    m_own->m_space_waiters.wake_all();
    taken = static_cast<u32>(calls.size());
    auto caller = calls[0].answer.ring();
    return outcome_of(caller->answer(calls, answers));
}

auto EventRingDispatcher::Entry::send_run(std::span<SubmissionEntry const> const entries,
                                          u32 &taken) -> Outcome {
    Run<Message> messages;
    // The badges the messages are sent under, one for each change of handle.
    Run<ustl::Arc<Badge>> badges;
    // The calls of a run are answered on one ring, so their slots are set aside in one go.
    u32 num_calls = 0;
    ustl::Arc<Ring> answered_on;
    ours::Uandle answered_on_handle = ours::Uandle::Invalid;
    // All go to one endpoint, whose workers are looked at once, and to one of them.
    Target target;
    u64 badge_value = 0;
    Ring *to = nullptr;

    for (auto const &entry: entries.first(std::min(entries.size(), MAX_RUN))) {
        if (is_chained(entry) || entry.mode != PayloadMode::Inline ||
            (entry.op != SubmissionOp::Send && entry.op != SubmissionOp::OneWay)) {
            break;
        }
        auto const is_first = messages.empty();
        auto const is_other_handle = entry.target != target.handle;
        if (is_other_handle) {
            ustl::Arc<Dispatcher> named;
            Rights held = Rights::None;
            ustl::Arc<Badge> badge;
            if (m_caller->get_untyped(entry.target, &named, &held, &badge) != Status::Ok) {
                break;
            }
            if (!is_first && named != target.endpoint) {
                break;
            }
            if (auto *const interrupt = named->as_mut<InterruptDispatcher>()) {
                taken = 1;
                return run_interrupt_op(*interrupt, held, entry);
            }
            if (auto *const timer = named->as_mut<TimerDispatcher>()) {
                taken = 1;
                return run_timer_op(*timer, held, entry);
            }
            if (is_first) {
                target.endpoint = Dispatcher::downcast<EndpointDispatcher>(std::move(named));
                if (!target.endpoint) {
                    break;
                }
                target.workers = target.endpoint->workers();
            }
            target.handle = entry.target;
            target.rights = held;
            badge_value = badge ? badge->value() : 0;
            auto _ = badges.push_back(std::move(badge));
        }
        if (entry.op == SubmissionOp::OneWay &&
            (entry.ordinal == static_cast<u64>(EndpointOp::AttachRing) ||
             entry.ordinal == static_cast<u64>(EndpointOp::DetachRing)) &&
            target.has(Rights::Read | Rights::Destroy)) {
            if (!is_first) {
                break;
            }
            taken = 1;
            return run_endpoint_op(*target.endpoint, entry);
        }
        if (!target.has(Rights::Write)) {
            break;
        }

        // What one badge sends stays on one ring while that has room, which deliver() sees to.
        auto const stays = !is_first && !is_other_handle && badge_value != 0;
        auto *const chosen = stays ? to : choose_worker(target, badge_value);
        if (!is_first && chosen != to) {
            break;
        }
        if (chosen == nullptr) {
            return m_held_back.at ? Outcome::Backpressured : Outcome::Rejected;
        }
        to = chosen;

        auto const is_call = entry.op == SubmissionOp::Send;
        if (is_call && entry.aux != answered_on_handle) {
            auto ring = find_ring(entry.aux);
            if (!ring || (num_calls != 0 && ring != answered_on)) {
                break;
            }
            answered_on = std::move(ring);
            answered_on_handle = entry.aux;
        }
        num_calls += is_call ? 1 : 0;
        auto *const badge = &*badges.back();
        auto _ = messages.push_back(Message{.cqe = message_of(entry, badge_value),
                                            .is_call = is_call,
                                            .badge = *badge ? badge : nullptr});
    }
    auto count = messages.size();
    if (count == 0) {
        return Outcome::Rejected;
    }

    // Every call sets aside the slot its answer will take before the server can see the request;
    // the run ends at the first call that gets none.
    EventRingReservation answers;
    if (num_calls != 0) {
        answers = reserve(answered_on, num_calls, For::Answer);
        auto num_kept = u32{0};
        auto const first_without = std::ranges::find_if(messages, [&](auto const &one) {
            return one.is_call && num_kept++ == answers.num_slots();
        });
        count = static_cast<usize>(first_without - messages.begin());
        if (count == 0) {
            return hold_back(answered_on, Outcome::NoCompletionSlot);
        }
    }

    auto const done = to->deliver(std::span{messages}.first(count), answers);
    taken = static_cast<u32>(done.count);
    if (done.count != 0) {
        return Outcome::Delivered;
    }
    if (done.why != Status::ShouldWait) {
        return done.why == Status::PeerClosed ? Outcome::Again : Outcome::Rejected;
    }
    auto held_at = ustl::Arc<Ring>::adopt(to);
    if (num_calls != 0 && answered_on == held_at) {
        // A ring calling itself: the slot set aside may be what left no room, and only the caller
        // drains that ring.
        return hold_back(held_at, Outcome::NoCompletionSlot);
    }
    return hold_back(held_at, Outcome::Backpressured, done.lacks_call_slot);
}

// =============================================================================
// Entries that are commands: EndpointOp, InterruptOp, TimerOp
// =============================================================================

auto EventRingDispatcher::Entry::run_endpoint_op(EndpointDispatcher &endpoint,
                                                 SubmissionEntry const &entry) -> Outcome {
    auto ring = find_ring(entry.aux);
    if (!ring) {
        return Outcome::Rejected;
    }
    auto const is_done = entry.ordinal == static_cast<u64>(EndpointOp::AttachRing)
                             ? endpoint.attach(ring)
                             : endpoint.detach(*ring);
    return is_done ? Outcome::Delivered : Outcome::Rejected;
}

auto EventRingDispatcher::Entry::run_interrupt_op(InterruptDispatcher &interrupt, Rights const held,
                                                  SubmissionEntry const &entry) -> Outcome {
    if (entry.op != SubmissionOp::OneWay) {
        return Outcome::Rejected;
    }
    switch (static_cast<InterruptOp>(entry.ordinal)) {
        case InterruptOp::Bind: {
            auto const request = entry.read_inline<InterruptBindPayload>();
            if (!(held & Rights::Read) || !request || request->reserved != 0 ||
                request->line_options != 0) {
                return Outcome::Rejected;
            }
            auto ring = find_ring(entry.aux);
            if (!ring) {
                return Outcome::Rejected;
            }
            auto slot = reserve(ring, 1, For::Answer);
            if (!slot) {
                return hold_back(ring, Outcome::NoCompletionSlot);
            }
            return outcome_of(interrupt.bind_ring(std::move(slot), request->vector_badge));
        }
        case InterruptOp::Ack: {
            if (!(held & Rights::Write)) {
                return Outcome::Rejected;
            }
            // An ack held back names no ring, so the program does not wait: the completion it has
            // to read is there already.
            auto const status = interrupt.ack();
            return status == Status::ShouldWait ? hold_back({}, Outcome::NoCompletionSlot)
                                                : outcome_of(status);
        }
        case InterruptOp::Unbind:
            if (!(held & Rights::Read)) {
                return Outcome::Rejected;
            }
            return outcome_of(interrupt.unbind_ring());
        case InterruptOp::Trigger: {
            auto const at = entry.read_inline<u64>();
            if (!(held & Rights::Signal) || !at) {
                return Outcome::Rejected;
            }
            return outcome_of(interrupt.trigger(static_cast<Instant>(*at)));
        }
    }
    return Outcome::Rejected;
}

auto EventRingDispatcher::Entry::run_timer_op(TimerDispatcher &timer, Rights const held,
                                              SubmissionEntry const &entry) -> Outcome {
    if (entry.op != SubmissionOp::OneWay || !(held & Rights::Read)) {
        return Outcome::Rejected;
    }
    switch (static_cast<TimerOp>(entry.ordinal)) {
        case TimerOp::Cancel:
            timer.cancel();
            return Outcome::Delivered;
        case TimerOp::ArmAbsolute: {
            auto const request = entry.read_inline<TimerArmPayload>();
            auto ring = request ? find_ring(entry.aux) : ustl::Arc<Ring>{};
            if (!ring) {
                return Outcome::Rejected;
            }
            // The last arming first, so that arming again on a full ring finds the slot it had.
            timer.cancel();
            auto slot = reserve(ring, 1, For::Answer);
            if (!slot) {
                return hold_back(ring, Outcome::NoCompletionSlot);
            }
            return outcome_of(timer.arm_ring(time::Deadline::from_instant(request->deadline),
                                             std::move(slot), request->timer_badge));
        }
    }
    return Outcome::Rejected;
}

// =============================================================================
// Chains, and entries that carry handles
// =============================================================================

auto EventRingDispatcher::Entry::pack_frame_slice(SubmissionEntry const &entry, Parcel &parcel)
    -> bool {
    auto const slice = entry.read_frame_slice();
    if (!slice) {
        return false;
    }
    auto &caller = *m_caller;
    auto required = Rights::Read | Rights::Duplicate;
    if (parcel.to != m_caller) {
        required |= Rights::Transfer;
    }
    ustl::Arc<VmoDispatcher> memory;
    Rights held = Rights::None;
    if (caller.get_dispatcher_with_rights(slice->frame, required, &memory, &held) != Status::Ok) {
        return false;
    }
    auto const size = memory->size();
    if (slice->length > size || slice->offset > size - slice->length) {
        return false;
    }
    parcel.count = 1;
    return caller.duplicate(slice->frame, Rights::Read | (held & Rights::Map), &parcel.copies[0]) ==
           Status::Ok;
}

auto EventRingDispatcher::Entry::pack_handles(SubmissionEntry const &entry,
                                              std::span<Step const> const before, Parcel &parcel)
    -> bool {
    auto const asked = entry.read_handle_transfer();
    constexpr u8 KNOWN_FLAGS = HANDLE_XFER_MINT_BADGE | HANDLE_XFER_FRAME_SLICE;
    if (!asked || asked->count == 0 || asked->count > HANDLE_XFER_MAX ||
        (asked->flags & ~KNOWN_FLAGS) != 0 ||
        (asked->op != HandleTransferOp::Move && asked->op != HandleTransferOp::Duplicate)) {
        return false;
    }
    auto const mints = (asked->flags & HANDLE_XFER_MINT_BADGE) != 0;
    auto const is_slice = (asked->flags & HANDLE_XFER_FRAME_SLICE) != 0;
    parcel.count = asked->count;
    parcel.is_move = asked->op == HandleTransferOp::Move;
    parcel.is_slice = is_slice;
    if (mints && (parcel.is_move || is_slice || parcel.count != 1 || asked->aux_badge == 0)) {
        return false;
    }
    if (is_slice && parcel.count != 1) {
        return false;
    }

    auto &caller = *m_caller;
    for (usize i = 0; i < parcel.count; ++i) {
        auto const source = asked->handles[i];
        ustl::Arc<Dispatcher> object;
        Rights held = Rights::None;
        if (caller.get_untyped(source, &object, &held) != Status::Ok || !may_be_sent(*object) ||
            (is_slice && (!object->is<VmoDispatcher>() || !(held & Rights::Read))) ||
            ((parcel.is_move || parcel.to != m_caller) && !(held & Rights::Transfer))) {
            return false;
        }
        if (!parcel.is_move) {
            auto const status =
                mints ? caller.mint(source, asked->rights_mask, asked->aux_badge, &parcel.copies[i])
                      : caller.duplicate(source, asked->rights_mask, &parcel.copies[i]);
            if (status != Status::Ok) {
                return false;
            }
            continue;
        }
        auto const wanted = asked->rights_mask == Rights::SameRights ? held : asked->rights_mask;
        if ((wanted & held) != wanted) {
            return false;
        }
        // A handle leaves once.
        auto const moves_it = [source](Parcel const &other, usize const count) {
            return other.is_move &&
                   std::ranges::contains(std::span{other.sources}.first(count), source);
        };
        if (moves_it(parcel, i) || std::ranges::any_of(before, [&](Step const &step) {
                return moves_it(step.parcel, step.parcel.count);
            })) {
            return false;
        }
        parcel.sources[i] = source;
        parcel.rights[i] = wanted;
    }
    return true;
}

auto EventRingDispatcher::Entry::pack(SubmissionEntry const &entry,
                                      std::span<Step const> const before, Parcel &parcel) -> bool {
    switch (entry.mode) {
        case PayloadMode::Inline:
            return true;
        case PayloadMode::FrameSlice:
            return pack_frame_slice(entry, parcel);
        case PayloadMode::HandleTransfer:
            return pack_handles(entry, before, parcel);
    }
    return false;
}

auto EventRingDispatcher::Entry::prepare_answer(SubmissionEntry const &entry,
                                                std::span<Step const> const before, Step &step)
    -> bool {
    auto const name = ReplyName::from(entry.target);
    if (!name || name->ring_number() != *m_own->m_number) {
        return false;
    }
    auto const serial = name->serial();
    if (std::ranges::any_of(before, [serial](Step const &other) {
            return other.answers_serial && *other.answers_serial == serial;
        })) {
        return false;
    }
    auto call = m_own->preview_call(serial);
    if (!call || !call->caller->is_open()) {
        return false;
    }
    step.answers_serial = serial;
    step.message.cqe = answer_of(entry, call->correlation_id);
    step.to = std::move(call->caller);
    return true;
}

auto EventRingDispatcher::Entry::prepare(SubmissionEntry const &entry,
                                         std::span<Step const> const before, Step &step)
    -> Outcome {
    if (entry.op == SubmissionOp::Reply) {
        if (!prepare_answer(entry, before, step)) {
            return Outcome::Rejected;
        }
    } else if (entry.op == SubmissionOp::Send || entry.op == SubmissionOp::OneWay) {
        Target target;
        if (find_target(entry.target, target) != Status::Ok || !target.has(Rights::Write)) {
            return Outcome::Rejected;
        }
        auto *const chosen = choose_worker(target, target.badge_value());
        if (chosen == nullptr) {
            return m_held_back.at ? Outcome::Backpressured : Outcome::Rejected;
        }
        step.to = ustl::Arc<Ring>::adopt(chosen);
        step.badge = std::move(target.badge);
        step.message = Message{.cqe = message_of(entry, step.badge ? step.badge->value() : 0),
                               .is_call = entry.op == SubmissionOp::Send,
                               .badge = step.badge ? &step.badge : nullptr};
        if (step.message.is_call) {
            auto ring = find_ring(entry.aux);
            if (!ring) {
                return Outcome::Rejected;
            }
            step.answer = reserve(ring, 1, For::Answer);
            if (!step.answer) {
                return hold_back(ring, Outcome::NoCompletionSlot);
            }
        }
        step.room = reserve(step.to, 1, step.message.is_call ? For::Call : For::Message);
        if (!step.room && !step.to->is_open()) {
            return Outcome::Again;
        }
        if (!step.room) {
            // A slot this chain set aside there for an answer may be what left none, and then only
            // the program itself makes room, by draining the ring.
            auto const is_answered_there = [&](Step const &other) {
                return other.answer.ring() == step.to;
            };
            auto const why =
                is_answered_there(step) || std::ranges::any_of(before, is_answered_there)
                    ? Outcome::NoCompletionSlot
                    : Outcome::Backpressured;
            return hold_back(step.to, why, step.message.is_call);
        }
    } else {
        return Outcome::Rejected;
    }

    if (entry.mode != PayloadMode::Inline) {
        step.parcel.to = step.to->receiver();
        if (!step.parcel.to) {
            return Outcome::Rejected;
        }
    }
    return pack(entry, before, step.parcel) ? Outcome::Delivered : Outcome::Rejected;
}

auto EventRingDispatcher::Entry::address(Parcel const &parcel, CompletionEntry &cqe) -> void {
    if (parcel.count == 0) {
        return;
    }
    auto const handle_at = [&](usize const i) -> Handle const & {
        return parcel.is_move ? *parcel.moving[i] : *parcel.copies[i];
    };
    if (cqe.mode == PayloadMode::FrameSlice) {
        FrameSliceDesc slice;
        std::memcpy(&slice, cqe.payload.data(), sizeof(slice));
        slice.frame = parcel.to->value_of(handle_at(0));
        std::memcpy(cqe.payload.data(), &slice, sizeof(slice));
        return;
    }
    HandleTransferDesc transfer;
    std::memcpy(&transfer, cqe.payload.data(), sizeof(transfer));
    for (usize i = 0; i < parcel.count; ++i) {
        transfer.handles[i] = parcel.to->value_of(handle_at(i));
    }
    if (parcel.count == 1) {
        transfer.rights_mask = parcel.is_move ? parcel.rights[0] : parcel.copies[0]->rights();
    }
    std::memcpy(cqe.payload.data(), &transfer, sizeof(transfer));
}

auto EventRingDispatcher::Entry::hand_over(HandleTable::Exchange &exchange, Parcel &parcel)
    -> void {
    for (usize i = 0; i < parcel.count; ++i) {
        auto const rights = parcel.is_move ? parcel.rights[i] : parcel.copies[i]->rights();
        auto object =
            parcel.is_move ? parcel.moving[i]->dispatcher() : parcel.copies[i]->dispatcher();
        if (parcel.is_move) {
            exchange.move(*m_caller, *parcel.moving[i], *parcel.to, rights);
        } else {
            exchange.give(*parcel.to, std::move(parcel.copies[i]));
        }
        // A ring goes with the process that may enter it.
        if (auto *const ring = object->as_mut<EventRingDispatcher>();
            ring != nullptr && !!(rights & Rights::Read)) {
            parcel.last_receivers[i] = ring->set_receiver(parcel.to);
        }
    }
}

auto EventRingDispatcher::Entry::deliver(Step &step) -> Status {
    auto const *const expected = step.parcel.count != 0 ? step.parcel.to.as_ptr() : nullptr;
    if (!step.answers_serial) {
        return step.to->deliver_reserved(step.room, step.message, step.answer, expected);
    }
    auto call = m_own->take_call(*step.answers_serial);
    if (!call) {
        // Answered since it was looked at, by whoever closed the reply or revoked its badge.
        return Status::BadHandle;
    }
    step.call = std::move(*call);
    auto const status = step.call.answer.post(step.message.cqe, expected);
    if (status == Status::ShouldWait) {
        // The caller's ring changed receiver after the pre-check and after take_call(): fail the
        // call inline with its still-reserved slot rather than writing stale-table handle values.
        step.call.fail(Status::Cancelled);
        return Status::Cancelled;
    }
    return status;
}

auto EventRingDispatcher::Entry::commit(std::span<Step> const steps) -> Outcome {
    std::array<HandleTable *, HandleTable::Exchange::MAX_TABLES> tables{};
    usize num_tables = 0;
    auto &caller = *m_caller;
    for (auto &step: steps) {
        if (step.parcel.count == 0) {
            continue;
        }
        if (num_tables == 0) {
            tables[num_tables++] = &caller;
        }
        tables[num_tables++] = step.parcel.to.as_ptr_mut();
    }
    // Held until every handle is where its completion says: a program that reads the completion
    // first waits here as it looks the handle up.
    HandleTable::Exchange exchange{std::span{tables}.first(num_tables)};
    for (auto &step: steps) {
        for (usize i = 0; step.parcel.is_move && i < step.parcel.count; ++i) {
            auto *const handle = exchange.find(caller, step.parcel.sources[i]);
            // Re-verify rights under the table lock: a concurrent in-place Move can narrow the
            // handle's rights (or drop Transfer/Read) between prepare() and commit().
            if (handle == nullptr ||
                !handle->has_rights(step.parcel.rights[i] | Rights::Transfer) ||
                !may_be_sent(*handle->dispatcher()) ||
                (step.parcel.is_slice && (!handle->dispatcher()->is<VmoDispatcher>() ||
                                          !handle->has_rights(Rights::Read)))) {
                return Outcome::Rejected;
            }
            step.parcel.moving[i] = handle;
        }
    }

    // Verify every handle-carrying step targets its ring's current receiver, and that no earlier
    // step in this chain moves that ring's receiver to another table before this step delivers.
    for (usize s = 0; s < steps.size(); ++s) {
        auto const &step = steps[s];
        if (step.parcel.count == 0) {
            continue;
        }
        if (!step.to->is_receiver(*step.parcel.to)) {
            return (!step.to->is_open() && step.answers_serial) ? Outcome::Rejected
                                                                : Outcome::Again;
        }
        HandleTable const *effective = step.parcel.to.as_ptr();
        for (usize p = 0; p < s; ++p) {
            auto const &prev = steps[p].parcel;
            for (usize j = 0; j < prev.count; ++j) {
                auto const rights = prev.is_move ? prev.rights[j] : prev.copies[j]->rights();
                auto const &object =
                    prev.is_move ? prev.moving[j]->dispatcher() : prev.copies[j]->dispatcher();
                if (object.as_ptr() == step.to.as_ptr() && !!(rights & Rights::Read)) {
                    effective = prev.to.as_ptr();
                }
            }
        }
        if (effective != step.parcel.to.as_ptr()) {
            return Outcome::Rejected;
        }
    }

    for (usize i = 0; i < steps.size(); ++i) {
        auto &step = steps[i];
        address(step.parcel, step.message.cqe);
        auto const status = deliver(step);
        if (status == Status::Ok) {
            hand_over(exchange, step.parcel);
            continue;
        }
        if (i == 0) {
            return (status == Status::PeerClosed || status == Status::ShouldWait) &&
                           !step.answers_serial
                       ? Outcome::Again
                       : Outcome::Rejected;
        }
        // The steps before it are delivered, so this one is dropped, its handles where they were.
        // Only a ring that closed, changed receiver, or a badge revoked since prepare() gets here.
        if (step.answer) {
            step.call = PendingCall{.answer = std::move(step.answer),
                                    .correlation_id = step.message.cqe.correlation_id,
                                    .badge = {}};
            step.call.fail(status == Status::ShouldWait ? Status::Cancelled : status);
        }
    }
    return Outcome::Delivered;
}

auto EventRingDispatcher::Entry::send_chain(std::span<SubmissionEntry const> const chain)
    -> Outcome {
    // What is left over in the steps is dropped after commit() has let the tables go.
    Steps steps;
    for (usize i = 0; i < chain.size(); ++i) {
        auto const before = std::span<Step const>{steps}.first(i);
        if (auto const outcome = prepare(chain[i], before, steps[i]);
            outcome != Outcome::Delivered) {
            return outcome;
        }
    }
    return commit(std::span{steps}.first(chain.size()));
}

// =============================================================================
// Refusals
// =============================================================================

auto EventRingDispatcher::Entry::refusal_of(SubmissionEntry const &entry, bool const is_chained)
    -> Status {
    Target target;
    if (!is_handle_uandle(entry.target)) {
        return Status::BadHandle;
    }
    if (auto const status = find_target(entry.target, target); status != Status::Ok) {
        return status;
    }
    if (!target.has(Rights::Write)) {
        return Status::AccessDenied;
    }
    if (target.workers.empty()) {
        return Status::PeerClosed;
    }
    if (!find_ring(entry.aux)) {
        return Status::BadHandle;
    }
    // Nothing wrong with this one: another entry of its chain refused it.
    return is_chained ? Status::Cancelled : Status::InvArgs;
}

auto EventRingDispatcher::Entry::tell_refused(std::span<SubmissionEntry const> const refused)
    -> bool {
    struct Refusal {
        PendingCall call;
        Status why = Status::Ok;
    };
    std::array<Refusal, MAX_CHAIN_LENGTH> refusals;
    usize count = 0;
    // A malformed chain can be longer than any chain; only as many calls as one may hold are
    // answered, so that the slots asked for always fit on a ring.
    for (auto const &entry: refused.first(std::min(refused.size(), MAX_CHAIN_LENGTH))) {
        if (entry.op != SubmissionOp::Send) {
            continue;
        }
        // The ring the call asked to be answered on, if its sender may name it; else the one it
        // was submitted on, so that the caller still learns.
        auto ring = find_ring(entry.aux);
        if (!ring) {
            ring = m_own;
        }
        auto slot = reserve(ring, 1, For::Answer);
        if (!slot) {
            auto const _ = hold_back(ring, Outcome::NoCompletionSlot);
            return false;
        }
        refusals[count++] = Refusal{
            .call = {.answer = std::move(slot),
                     .correlation_id = entry.correlation_id,
                     .badge = {}},
            .why = refusal_of(entry, refused.size() > 1),
        };
    }
    for (auto &refusal: std::span{refusals}.first(count)) {
        refusal.call.fail(refusal.why);
    }
    return true;
}

// =============================================================================
// The submission queue
// =============================================================================

auto EventRingDispatcher::Entry::drain(u32 &budget, bool &discarding_chain)
    -> ktl::Result<Drained> {
    Drained done;
    auto queue = m_own->m_view.sq_view();
    static constexpr u32 WINDOW = 16;
    alignas(SubmissionEntry) std::byte raw[(WINDOW + MAX_CHAIN_LENGTH) * sizeof(SubmissionEntry)];
    // Copied before they are looked at, since the program can write to the queue meanwhile.
    auto *const entries = reinterpret_cast<SubmissionEntry *>(raw);

    while (budget > 0) {
        auto const available = queue.available();
        if (!available) {
            return ustl::err(Status::BadState);
        }
        if (*available == 0) {
            break;
        }
        // Finish discarding the tail of an over-length malformed chain split across enter() calls.
        if (discarding_chain) {
            u32 discarded = 0;
            while (discarded < *available) {
                auto const entry = queue.peek_at(discarded);
                discarded += 1;
                if (!is_chained(entry)) {
                    discarding_chain = false;
                    break;
                }
            }
            queue.advance_head(discarded);
            budget -= std::min(budget, discarded);
            continue;
        }
        // A chain that begins within |limit| is read to its end.
        auto const limit = std::min({*available, budget, WINDOW});
        auto const num_read =
            std::min(*available, std::min(budget, WINDOW) + static_cast<u32>(MAX_CHAIN_LENGTH));
        for (u32 i = 0; i < num_read; ++i) {
            entries[i] = queue.peek_at(i);
        }

        u32 cursor = 0;
        auto outcome = Outcome::Delivered;
        auto is_incomplete = false;
        while (cursor < limit && !is_incomplete) {
            auto const &head = entries[cursor];
            u32 taken = 0;
            auto terminated = true;
            if (!is_chained(head) && head.mode == PayloadMode::Inline) {
                std::span<SubmissionEntry const> const run{entries + cursor, limit - cursor};
                outcome =
                    head.op == SubmissionOp::Reply ? answer_run(run, taken) : send_run(run, taken);
                taken = std::max(taken, u32{1});
            } else {
                // Up to the first entry that is not chained to the next.
                auto const *const last =
                    std::find_if(entries + cursor, entries + num_read,
                                 [](auto const &entry) { return !is_chained(entry); });
                if (last == entries + num_read) {
                    // The rest has yet to be submitted, or the chain is longer than any.
                    is_incomplete = num_read == *available && num_read - cursor <= MAX_CHAIN_LENGTH;
                    if (is_incomplete) {
                        break;
                    }
                    taken = num_read - cursor;
                    terminated = false;
                    // Consume the rest of this malformed chain through its unchained terminator so
                    // its tail never executes standalone.
                    while (cursor + taken < *available) {
                        auto const next = queue.peek_at(cursor + taken);
                        taken += 1;
                        if (!is_chained(next)) {
                            terminated = true;
                            break;
                        }
                    }
                } else {
                    taken = static_cast<u32>(last - (entries + cursor)) + 1;
                }
                if (cursor + taken > limit && cursor > 0 && taken <= MAX_CHAIN_LENGTH) {
                    break;
                }
                outcome = taken > MAX_CHAIN_LENGTH ? Outcome::Rejected
                                                   : send_chain({entries + cursor, taken});
            }
            if (outcome == Outcome::Again) {
                continue;
            }
            if (outcome == Outcome::Rejected &&
                !tell_refused({entries + cursor, std::min(taken, num_read - cursor)})) {
                outcome = Outcome::NoCompletionSlot;
            }
            if (outcome == Outcome::Backpressured || outcome == Outcome::NoCompletionSlot) {
                break;
            }
            if (!terminated) {
                discarding_chain = true;
            }
            cursor += taken;
            if (outcome == Outcome::Delivered) {
                done.num_delivered += taken;
            }
        }

        queue.advance_head(cursor);
        budget -= std::min(budget, cursor);
        if (outcome == Outcome::Backpressured || outcome == Outcome::NoCompletionSlot) {
            done.last = outcome;
            break;
        }
        if (cursor == 0) {
            break;
        }
    }
    return ustl::ok(done);
}

auto EventRingDispatcher::enter(ustl::Arc<HandleTable> caller, ours::Uandle const own_handle,
                                u32 const max_submit, EventRingEnterOptions const options,
                                time::Deadline const &deadline, Progress *const out) -> Status {
    *out = {};
    if (!is_open()) {
        return Status::BadHandle;
    }
    if (m_receiver_koid.load(std::memory_order_acquire) != caller->koid()) {
        auto const last = set_receiver(caller);
    }
    // The program may have drained the queue since it was last here, which wakes nobody by itself.
    m_space_waiters.wake_all();

    Entry entry{*this, caller, own_handle};
    auto budget = max_submit;
    auto last = Entry::Outcome::Delivered;
    for (;;) {
        {
            Guard guard{m_submit_lock};
            auto const drained = entry.drain(budget, m_discarding_chain);
            if (!drained) {
                return drained.unwrap_err();
            }
            out->num_submitted += drained->num_delivered;
            last = drained->last;
        }
        if (last != Entry::Outcome::Backpressured || !(options & EventRingEnterOptions::WaitSend)) {
            break;
        }
        if (has_passed(deadline)) {
            return Status::TimeOut;
        }
        auto held_back = std::exchange(entry.held_back(), {});
        if (auto const status = held_back.at->wait_for_room(held_back.for_call, deadline);
            status != Status::Ok && status != Status::PeerClosed) {
            return status;
        }
        // Closed meanwhile, the ring is not chosen again: another may serve in its place.
    }

    // A program held back for want of a slot on another ring would wait here for a completion that
    // does not free one, so it is not made to wait.
    auto const may_wait =
        !!(options & EventRingEnterOptions::Wait) &&
        (last != Entry::Outcome::NoCompletionSlot || entry.held_back().at.as_ptr() == this);
    return wait_for_completion(may_wait, deadline, &out->num_ready);
}
} // namespace ours::object
