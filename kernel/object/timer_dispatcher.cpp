/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/timer_dispatcher.hpp>
#include <ours/time/clock.hpp>

#include <cstring>

#include <heap/new.hpp>

namespace ours::object {
TimerDispatcher::~TimerDispatcher() {
    cancel();
}

auto TimerDispatcher::create(KernelHandle<TimerDispatcher> *const out, Rights *const rights)
    -> Status {
    if (out == nullptr || rights == nullptr) {
        return Status::InvArgs;
    }
    auto self = ustl::Arc<Self>::adopt(new (mm::ALLOC_KERNEL) Self());
    if (!self) {
        return Status::NoMemory;
    }
    *rights = default_right();
    *out = adopt_new(std::move(self));
    return Status::Ok;
}

auto TimerDispatcher::arm_ring(time::Deadline const deadline, EventRingReservation slot,
                               u64 const key) -> Status {
    DEBUG_ASSERT(slot.num_slots() == 1, "a timer armed without a slot for its expiry");

    // Declared before op_guard so the last Arc<EventRingDispatcher> drops outside m_op_lock.
    EventRingReservation last;
    Guard op_guard{m_op_lock};
    auto _ = m_timer.cancel();
    raise_owed_signal();
    last = take_slot();
    {
        Guard const guard{m_state_lock, IrqSaveAndPreemptDisable};
        if (!!(m_flags & Flags::Closed)) {
            return Status::Cancelled;
        }
    }

    update_state(Signals::Signaled, Signals::None);
    {
        Guard const guard{m_state_lock, IrqSaveAndPreemptDisable};
        m_slot = std::move(slot);
        m_key = key;
    }
    m_timer.activate(deadline, &Self::on_timer_expired, this);
    return Status::Ok;
}

auto TimerDispatcher::cancel() -> void {
    EventRingReservation last;
    Guard op_guard{m_op_lock};
    auto _ = m_timer.cancel();
    raise_owed_signal();
    last = take_slot();
    update_state(Signals::Signaled, Signals::None);
}

auto TimerDispatcher::on_zero_handles() -> void {
    EventRingReservation last;
    Guard op_guard{m_op_lock};
    {
        Guard const guard{m_state_lock, IrqSaveAndPreemptDisable};
        m_flags |= Flags::Closed;
        m_flags &= ~Flags::SignalOwed;
    }
    auto _ = m_timer.cancel();
    last = take_slot();
}

auto TimerDispatcher::take_slot() -> EventRingReservation {
    Guard const guard{m_state_lock, IrqSaveAndPreemptDisable};
    return std::move(m_slot);
}

auto TimerDispatcher::on_timer_expired(Self *const self, time::Timer *const /*timer*/)
    -> time::Timer::HandlerResult {
    if (self == nullptr) {
        return time::Timer::HandlerResult::Handled;
    }
    bool queue_dpc = false;
    {
        Guard const guard{self->m_state_lock, IrqSaveAndPreemptDisable};
        if (self->m_slot) {
            auto const now = time::SteadyClock::now().time_since_epoch().count();
            CompletionEntry cqe{
                .kind = CompletionKind::TimerExpired,
                .mode = PayloadMode::Inline,
                .inline_size = sizeof(now),
                .status = 0,
                .correlation_id = 0,
                .sender_badge = self->m_key,
                .reply = ours::Uandle::Invalid,
                .ordinal = 0,
            };
            std::memcpy(cqe.payload.data(), &now, sizeof(now));
            auto _ = self->m_slot.post(cqe);
        }
        if (!(self->m_flags & Flags::Closed)) {
            if (!self->m_signal_dpc_ref) {
                // Empty when the destructor is running and waits for this handler in cancel():
                // nobody is left to signal.
                self->m_signal_dpc_ref = ustl::Arc<Self>::try_adopt(self);
                queue_dpc = static_cast<bool>(self->m_signal_dpc_ref);
            }
            if (self->m_signal_dpc_ref) {
                self->m_flags |= Flags::SignalOwed;
            }
        }
    }
    if (queue_dpc) {
        // High, because the Normal worker also frees the threads that exit.
        auto _ = DpcRunner::enqueue(self->m_signal_dpc, DpcRunner::Level::High);
    }
    return time::Timer::HandlerResult::Handled;
}

auto TimerDispatcher::on_signal_dpc(Dpc *const dpc) -> void {
    auto &self = *dpc->arg<Self>();
    // Before the reference is taken: from there on the timer may queue the Dpc again, and with the
    // last reference the Dpc goes.
    DpcRunner::release(*dpc);
    // Declared before the guard: dropping it may destroy the object, its lock included.
    ustl::Arc<Self> ref;
    {
        Guard const guard{self.m_state_lock, IrqSaveAndPreemptDisable};
        ref = std::move(self.m_signal_dpc_ref);
    }
    EventRingReservation spent;
    Guard op_guard{self.m_op_lock};
    self.raise_owed_signal();
    // The slot this expiry spent, unless the timer is armed again.
    spent = [&self]() -> EventRingReservation {
        Guard const guard{self.m_state_lock, IrqSaveAndPreemptDisable};
        if (self.m_slot) {
            return {};
        }
        return std::move(self.m_slot);
    }();
}

auto TimerDispatcher::raise_owed_signal() -> void {
    {
        Guard const guard{m_state_lock, IrqSaveAndPreemptDisable};
        if (!(m_flags & Flags::SignalOwed)) {
            return;
        }
        m_flags &= ~Flags::SignalOwed;
    }
    update_state(Signals::None, Signals::Signaled);
}
} // namespace ours::object
