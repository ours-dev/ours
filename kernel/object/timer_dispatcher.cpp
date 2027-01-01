/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/timer_dispatcher.hpp>
#include <ours/time/clock.hpp>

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
    *out = KernelHandle<TimerDispatcher>(ustl::move(self));
    return Status::Ok;
}

auto TimerDispatcher::arm_ring(time::Deadline const deadline, RingSink const sink) -> Status {
    if (!sink.bound()) {
        return Status::InvArgs;
    }

    Guard op_guard{m_op_lock};
    auto _ = m_timer.cancel();
    raise_owed_signal();

    RingSink old_sink{};
    bool closed = false;
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{m_state_lock};
        old_sink = m_sink;
        m_sink = {};
        closed = !!(m_flags & Flags::Closed);
    }
    if (old_sink.release != nullptr) {
        old_sink.release(old_sink.context, old_sink.ring_id);
    }
    if (closed) {
        return Status::Cancelled;
    }

    update_state(Signals::Signaled, Signals::None);
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{m_state_lock};
        m_sink = sink;
    }
    m_timer.activate(deadline, &Self::on_timer_expired, this);
    return Status::Ok;
}

auto TimerDispatcher::cancel() -> void {
    Guard op_guard{m_op_lock};
    auto _ = m_timer.cancel();
    raise_owed_signal();

    RingSink old_sink{};
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{m_state_lock};
        old_sink = m_sink;
        m_sink = {};
    }
    update_state(Signals::Signaled, Signals::None);
    if (old_sink.release != nullptr) {
        old_sink.release(old_sink.context, old_sink.ring_id);
    }
}

auto TimerDispatcher::on_zero_handles() -> void {
    Guard op_guard{m_op_lock};
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{m_state_lock};
        m_flags |= Flags::Closed;
        m_flags &= ~Flags::SignalOwed;
    }
    auto _ = m_timer.cancel();

    RingSink old_sink{};
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{m_state_lock};
        old_sink = m_sink;
        m_sink = {};
    }
    if (old_sink.release != nullptr) {
        old_sink.release(old_sink.context, old_sink.ring_id);
    }
}

auto TimerDispatcher::on_timer_expired(Self *const self, time::Timer *const /*timer*/)
    -> time::Timer::HandlerResult {
    if (self == nullptr) {
        return time::Timer::HandlerResult::Handled;
    }
    RingSink sink{};
    bool queue_dpc = false;
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{self->m_state_lock};
        sink = self->m_sink;
        self->m_sink = {};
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
    if (sink.deliver != nullptr) {
        auto const now = static_cast<Instant>(time::SteadyClock::now().time_since_epoch().count());
        sink.deliver(sink.context, sink.ring_id, sink.key, now);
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
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{self.m_state_lock};
        ref = ustl::move(self.m_signal_dpc_ref);
    }
    Guard op_guard{self.m_op_lock};
    self.raise_owed_signal();
}

auto TimerDispatcher::raise_owed_signal() -> void {
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{m_state_lock};
        if (!(m_flags & Flags::SignalOwed)) {
            return;
        }
        m_flags &= ~Flags::SignalOwed;
    }
    update_state(Signals::None, Signals::Signaled);
}
} // namespace ours::object
