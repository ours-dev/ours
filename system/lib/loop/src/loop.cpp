/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <loop/loop.hpp>

#include <memory>

#include <ours/port.hpp>
#include <ours/vdso.hpp>

namespace loop {
Loop::Loop(ours::Uandle const port, std::span<Slot> const slots) : m_port{port}, m_slots{slots} {
    // The caller's storage may have been used before; constructing every
    // slot again is what makes "every slot free, at generation 0" true
    // rather than assumed.
    for (auto &slot: m_slots) {
        std::construct_at(&slot);
    }
}

Loop::~Loop() {
    // Nothing is running, so no Waiter is left to close these. A packet already queued goes with
    // the port, closed last.
    for (auto const &slot: m_slots) {
        if (slot.m_source) {
            slot.m_source->disarm(m_port);
        }
    }
    // The port is the Loop's.
    auto _ = ours::uandle_close(m_port);
}

auto Loop::add(ours::Uandle const handle, ours::Signals const signals, Waiter &waiter)
    -> ustl::Result<Key, ours::Status> {
    if (handle == ours::Uandle::Invalid || signals == ours::Signals::None) {
        return ustl::err(ours::Status::InvArgs);
    }
    return add(WaitSource{handle, signals}, waiter);
}

// The lowest free slot: a linear scan, which docs/repairs/261004/loop.md records as the cost of
// every add().
auto Loop::free_index() const -> ustl::Option<u32> {
    auto index = u32{0};
    while (index < m_slots.size() && m_slots[index].m_source) {
        ++index;
    }
    if (index == m_slots.size()) {
        return ustl::NONE;
    }
    return ustl::some(index);
}

auto Loop::arm_slot(u32 const index, Waiter &waiter) -> ustl::Result<Key, ours::Status> {
    auto &slot = m_slots[index];
    auto const key = Key{index, slot.m_generation};
    if (auto const status = slot.m_source->arm(m_port, key.raw()); status != ours::Status::Ok) {
        slot.m_source.reset();
        return ustl::err(status);
    }
    slot.m_waiter = &waiter;
    return ustl::ok(key);
}

auto Loop::find(Key const key) -> ustl::Option<Slot &> {
    // The bound comes before the slot is touched: m_slots[size] is whatever
    // memory follows the table.
    if (key.index() >= m_slots.size()) {
        return ustl::NONE;
    }
    // "In use" is holding a source; the generation then says whether the key was
    // handed out in this life.
    auto &slot = m_slots[key.index()];
    if (!slot.m_source || slot.m_generation != key.generation()) {
        return ustl::NONE;
    }
    return ustl::Option<Slot &>{slot};
}

auto Loop::resume(Key const key) -> ours::Status {
    auto const slot = find(key);
    if (slot.is_none()) {
        return ours::Status::NotFound;
    }
    // Only a slot whose Waiter answered Suspend and returned carries the
    // flag, so this refuses the slot whose Waiter is running (run() sets the
    // flag after on_signals() returns), an armed slot, one whose packet is
    // queued, and a second resume().
    if ((slot->m_flags & Slot::Flags::Suspended) == Slot::Flags::None) {
        return ours::Status::BadState;
    }
    slot->m_flags &= ~Slot::Flags::Suspended;
    // The same rearm as step 3 of run(): a message, a closed peer or an interrupt
    // that arrived while the slot was suspended queues its packet now, behind
    // the ones already queued.
    if (auto const status = slot->m_source->rearm(m_port, key.raw()); status != ours::Status::Ok) {
        fail_rearm(key.index(), status);
        return status;
    }
    return ours::Status::Ok;
}

auto Loop::close(Key const key) -> ours::Status {
    if (find(key).is_none()) {
        return ours::Status::NotFound;
    }
    free_slot(key.index());
    return ours::Status::Ok;
}

auto Loop::free_slot(u32 const index) -> Waiter & {
    auto &slot = m_slots[index];
    // The Waiter is kept, since a caller may owe it a call and the slot is
    // cleared before that.
    auto &waiter = *slot.m_waiter;
    slot.m_source->disarm(m_port);
    slot.m_source.reset();
    slot.m_waiter = nullptr;
    slot.m_flags = Slot::Flags::None;
    // Unsigned, so it wraps after 2^32 lives; see Slot::m_generation.
    ++slot.m_generation;
    return waiter;
}

auto Loop::fail_rearm(u32 const index, ours::Status const cause) -> void {
    // The Waiter is told of a failed rearm, which only its owner can answer
    // for. The slot is free by then, since the call may add() and so take
    // this very slot again, in its new life: the caller touches it no more.
    free_slot(index).on_rearm_failed(cause);
}

// The spec is the comment on class Loop in <loop/loop.hpp>, and the step numbers below are its.
auto Loop::run(ours::Instant const deadline) -> ours::Status {
    while (true) {
        auto packet = ours::PortPacket{};
        if (auto const status = ours::port_wait(m_port, deadline, &packet);
            status != ours::Status::Ok) {
            return status;
        }

        // 1. A suspended slot has asked for nothing, so a packet that names one is
        //    none of this Loop's, and neither is one its source does not accept.
        auto const key = Key::from_raw(packet.key);
        auto const slot = find(key);
        if (slot.is_none() || (slot->m_flags & Slot::Flags::Suspended) != Slot::Flags::None) {
            continue;
        }
        auto const observed = slot->m_source->accept(packet);
        if (observed.is_none()) {
            continue;
        }

        // 2. The slot stays in use while its Waiter runs, so an add() from
        //    inside on_signals() takes another slot, and |slot| still names
        //    this one afterwards: the table is the caller's span and never
        //    moves.
        auto const action = slot->m_waiter->on_signals(*observed);
        // A close() of this slot from inside the call ended the life the answer
        // is about, and an add() may already have started the next.
        if (find(key).is_none()) {
            continue;
        }

        // 3. One on_signals() per packet, then the next one is asked for (I4). A
        //    handle with more queued is level-triggered, so the new wait's packet
        //    goes to the back of the port's queue, behind every other slot's.
        //    A Suspend asks for nothing: the slot is marked, after on_signals()
        //    has returned, and stays as it is until resume().
        if (action == Action::Suspend) {
            slot->m_flags |= Slot::Flags::Suspended;
            continue;
        }
        if (action == Action::Rearm) {
            auto const rearm = slot->m_source->rearm(m_port, key.raw());
            if (rearm == ours::Status::Ok) {
                continue;
            }
            // 4, for a rearm that failed and so left nothing armed: the
            //    slot is freed as for a Close, and its Waiter, which answered
            //    Rearm believing the slot lives on, is told.
            fail_rearm(key.index(), rearm);
            continue;
        }

        // 4. Close: the slot's one packet is the one just taken, so letting go of
        //    the source here leaves nothing of it on the port (I3). The new
        //    generation retires every key of this life.
        //    The Waiter is not told: a Close was its own answer, and it has
        //    released what it held. |slot| is not touched after this call.
        free_slot(key.index());
    }
}
} // namespace loop
