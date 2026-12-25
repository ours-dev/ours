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

    RingSink old_sink{};
    bool closed = false;
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{m_state_lock};
        old_sink = m_sink;
        m_sink = {};
        closed = m_closed;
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
        m_closed = true;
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
    bool closed = false;
    {
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> const guard{self->m_state_lock};
        sink = self->m_sink;
        self->m_sink = {};
        closed = self->m_closed;
    }
    if (!closed) {
        self->update_state(Signals::None, Signals::Signaled);
    }
    if (sink.deliver != nullptr) {
        auto const now = static_cast<Instant>(time::SteadyClock::now().time_since_epoch().count());
        sink.deliver(sink.context, sink.ring_id, sink.key, now);
    }
    return time::Timer::HandlerResult::Handled;
}
} // namespace ours::object
