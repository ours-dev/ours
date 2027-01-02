/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/object/interrupt_dispatcher.hpp>
#include <ours/object/interrupt_event_dispatcher.hpp>
#include <ours/object/virtual_interrupt_dispatcher.hpp>
#include <ours/panic.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer.hpp>

#include <atomic>
#include <utility>

#include <cstring>

#include <gktl/defer.hpp>

namespace ours::object {
namespace {
    /// Tests publish a scheduling hook while other CPUs may enter wait or ack.
    /// Acquire/release keeps the hook's context setup visible to those readers.
    constinit std::atomic<InterruptDispatcher::InterleaveHook> INTERLEAVE_HOOK{nullptr};
} // namespace

auto InterruptDispatcher::set_interleave_hook_for_test(InterleaveHook const hook) -> void {
    INTERLEAVE_HOOK.store(hook, std::memory_order_release);
}

auto InterruptDispatcher::run_interleave_hook(InterleavePoint const point) -> void {
    if (auto const hook = INTERLEAVE_HOOK.load(std::memory_order_acquire); hook != nullptr) {
        hook(*this, point);
    }
}

auto InterruptDispatcher::deferred_work_complete() -> bool {
    Guard const guard{m_spinlock, IrqSave};
    return m_state == State::Idle || m_state == State::Waiting;
}

/// Takes what is pending, or parks and looks again once woken. Woken does not
/// mean an interrupt is there to take -- destroy() wakes the waiter too -- so
/// the second look decides, under the lock.
///
/// A wait that acked the last interrupt on its way to the park tells the line
/// so after begin_wait() has dropped the lock, and before it parks: the line
/// may raise the next interrupt from then on, which this wait is about to
/// wait for. The line rechecks the current debt under L1 -> L2 before it can
/// unmask, so work admitted after begin_wait() is not completed by this wait.
auto InterruptDispatcher::wait(Instant *const out_timestamp) -> Status {
    m_canary.verify<Self>();

    for (;;) {
        auto const start = begin_wait(out_timestamp);
        if (start.answer.is_some()) {
            return *start.answer;
        }
        if (start.debt == Debt::Cleared) {
            run_interleave_hook(InterleavePoint::BeforeCompletion);
            unmask_interrupt();
        }
        run_interleave_hook(InterleavePoint::BeforePark);
        if (auto const status = park(); status != Status::Ok) {
            return status;
        }
    }
}

/// A bound interrupt answers BadState before its state is looked at: its interrupts go to the port,
/// and a wait would take one the port should have had. That holds once it is destroyed too, since
/// destroy() keeps the binding.
///
/// One waiter at a time, and m_waiter, not the state, says whether there is one. A thread whose
/// wait found nothing to take is m_waiter from then until its park returns, and every other wait
/// meanwhile answers BadState, whatever the state says: a trigger moves Waiting on to Triggered
/// before the waiter has parked, so a second wait would find Triggered, take the interrupt and
/// unsignal the signal latched for the first waiter, leaving it parked with nothing to wake it.
///
/// Each answer that takes an interrupt unsignals m_event under the lock: the interrupt it takes may
/// have signalled the event with no one parked, and an auto-unsignal event latches such a signal,
/// which would wake the next park at once for an interrupt this wait has already taken.
auto InterruptDispatcher::begin_wait(Instant *const out_timestamp) -> WaitStart {
    // IrqSave alone: nothing here wakes a thread, so no reschedule can be
    // asked for under the lock. unsignal() only takes the event's queue lock.
    Guard const guard{m_spinlock, IrqSave};
    if (m_port || is_bound_to_ring()) {
        return {.answer = Status::BadState};
    }
    // Before the waiter: a wait on a destroyed object is told so, even while
    // the waiter the destroy woke has not left yet.
    if (m_state == State::Destroyed) {
        return {.answer = Status::Cancelled};
    }
    if (m_waiter != nullptr) {
        return {.answer = Status::BadState};
    }
    auto debt = Debt::Unchanged;
    switch (m_state) {
        case State::Triggered:
            m_state = State::NeedAck;
            take_timestamp_locked(out_timestamp);
            m_event.unsignal();
            return {.answer = Status::Ok};

        case State::NeedAck:
            // This wait is the ack of the interrupt the last one took. One
            // that arrived since is pending, and is taken at once, as if
            // Triggered; the object stays in NeedAck, owed an ack for it, and
            // the next wait acks this one.
            if (m_timestamp.is_some()) {
                take_timestamp_locked(out_timestamp);
                m_event.unsignal();
                return {.answer = Status::Ok};
            }
            // Nothing since: the object owes nothing more, which wait() tells
            // the line once the lock is dropped.
            debt = Debt::Cleared;
            break;

        case State::Idle:
            break;

        case State::Waiting:
        case State::Destroyed:
            // Neither gets here: Waiting stands only while m_waiter is set,
            // since this sets the two together and park() clears them
            // together, and Destroyed is answered above.
            unreachable();
    }
    m_state = State::Waiting;
    m_waiter = task::Thread::Current::get();
    return {.answer = ustl::NONE, .debt = debt};
}

/// The waiter gives up m_waiter as its park returns, however the park ended,
/// and Waiting goes with it, so the next wait neither finds Waiting with no
/// one there nor is refused for a thread that has left. Woken by a trigger or
/// a destroy, the state has moved on already. Ended early -- the wait is
/// interruptible, so a kill or a suspend ends it -- the object goes back to
/// Idle; if an interrupt arrived meanwhile it is Triggered, and stays so for
/// the next wait to take.
///
/// From then on another wait may come in. Woken, the waiter goes round wait()
/// again and looks under the lock for what woke it; a wait that gets the lock
/// first may take that interrupt, and the woken one then parks again. Either
/// way one thread at most is parked.
auto InterruptDispatcher::park() -> Status {
    auto const status = m_event.wait(time::Deadline::infinite());
    Guard const guard{m_spinlock, IrqSave};
    DEBUG_ASSERT(m_waiter == task::Thread::Current::get(),
                 "a thread parked on an interrupt it was not the waiter of");
    m_waiter = nullptr;
    if (m_state == State::Waiting) {
        m_state = State::Idle;
    }
    return status;
}

auto InterruptDispatcher::take_timestamp_locked(Instant *const out_timestamp) -> void {
    // Every way into Triggered records a time first, and NeedAck reaches here
    // only with one pending.
    DEBUG_ASSERT(m_timestamp.is_some(), "an interrupt taken with no time recorded");
    *out_timestamp = *m_timestamp;
    m_timestamp.reset();
}

/// A pending time is kept: the first interrupt since the last was taken is the one a wait or a
/// packet reports, and later ones fold into it. The time is pending until a wait takes it, and it
/// is kept in an Option rather than a bare time whose 0 means "none pending", so a trigger at time
/// 0 is recorded.
auto InterruptDispatcher::trigger(Instant const timestamp) -> Status {
    m_canary.verify<Self>();

    // An object's class never changes, so this needs no lock.
    if (!is<VirtualInterruptDispatcher>()) {
        return Status::BadState;
    }

    auto status = Status::Ok;
    {
        // Preemption off: the signal may wake a thread, and the reschedule that
        // asks for has to wait until the lock is dropped.
        Guard const guard{m_spinlock, IrqSaveAndPreemptDisable};
        if (m_state == State::Destroyed) {
            status = Status::Cancelled;
        } else {
            if (m_timestamp.is_none()) {
                m_timestamp = timestamp;
            }
            deliver_locked();
        }
    }
    // The debt moved (or, for a destroyed object, the signal says it owes
    // nothing again): after the state, with the lock dropped.
    sync_signals();
    return status;
}

auto InterruptDispatcher::sync_signals() -> void {
    if (!is<VirtualInterruptDispatcher>()) {
        return;
    }

    auto const owed = [this]() -> bool {
        Guard const guard{m_spinlock, IrqSave};
        return m_state == State::Triggered || m_state == State::NeedAck;
    };

    auto now = owed();
    for (;;) {
        if (now) {
            update_state(Signals::Idle, Signals::None);
        } else {
            update_state(Signals::None, Signals::Idle);
        }
        // The debt moved while the signal was being set: set it again, from
        // the newer state. A change that happens after this read has its own
        // call after it.
        auto const again = owed();
        if (again == now) {
            return;
        }
        now = again;
    }
}

/// A line's interrupt brings no time of its own, so it is taken here, on the
/// clock interrupt_wait's and the packets' times are read against.
///
/// The guard turns interrupts and preemption off although interrupt context
/// has both off already. It costs a nesting count, and keeps the path right
/// when a kernel test drives a dispatch from a thread: a signal or a post
/// below may wake a thread, and the reschedule that asks for must wait until
/// the lock is dropped, as in trigger().
///
/// Destroyed is checked under the lock, which is what lets destroy() let the
/// line go without holding it: a handler that got here after destroy() set
/// the state delivers nothing, and destroy()'s detach waits for it to return.
auto InterruptDispatcher::handle_interrupt() -> void {
    m_canary.verify<Self>();

    Guard const guard{m_spinlock, IrqSaveAndPreemptDisable};
    if (m_state == State::Destroyed) {
        return;
    }
    if (m_timestamp.is_none()) {
        m_timestamp = time::SteadyClock::now().time_since_epoch().count();
    }
    deliver_locked();
}

auto InterruptDispatcher::deliver_locked() -> void {
    // Bound: a packet goes out unless one is waiting for its ack, in which
    // case the time recorded is what ack() sends next.
    if (m_port) {
        if (m_state != State::NeedAck) {
            auto _ = send_packet_locked(); // A packet still queued takes this one in.
            m_state = State::NeedAck;
        }
        return;
    }
    if (is_bound_to_ring()) {
        if (m_state != State::NeedAck) {
            if (deliver_ring_locked()) {
                m_state = State::NeedAck;
            } else {
                // Delivery failed (ring closed or spoilt): keep the interrupt pending rather than
                // sticking in NeedAck.
                m_state = State::Triggered;
            }
        }
        return;
    }

    m_event.signal();

    // In NeedAck the state stays: the time recorded is what tells the next
    // wait an interrupt is pending, and that wait acks the last one before
    // it takes this one.
    if (m_state != State::NeedAck) {
        m_state = State::Triggered;
    }
}

/// Queues under the port's interrupt lock (L3), taken inside m_spinlock
/// (L2), and the port posts its semaphore after letting L3 go. The waiter
/// that post wakes may take the packet on another CPU while this one still
/// holds L2; it reads the packet only under L3, so L2 need not cover it.
///
/// The time is cleared whether or not the packet went on the queue. If it
/// was still queued, unread, the reader has not seen the last interrupt yet
/// and gets this one with it: one packet stands for every interrupt up to
/// the moment it is read.
auto InterruptDispatcher::send_packet_locked() -> bool {
    DEBUG_ASSERT(m_timestamp.is_some(), "a packet sent with no time recorded");
    auto const queued = m_port->queue_interrupt_packet(&m_port_packet, *m_timestamp);
    m_timestamp.reset();
    return queued;
}

auto InterruptDispatcher::deliver_ring_locked() -> bool {
    DEBUG_ASSERT(m_timestamp.is_some(), "a ring interrupt sent with no time recorded");
    CompletionEntry cqe{
        .kind = CompletionKind::IrqFired,
        .mode = PayloadMode::Inline,
        .inline_size = sizeof(Instant),
        .status = 0,
        .correlation_id = 0,
        .sender_badge = m_ring.key,
        .reply = ours::Uandle::Invalid,
        .ordinal = 0,
    };
    auto const timestamp = *m_timestamp;
    std::memcpy(cqe.payload.data(), &timestamp, sizeof(Instant));
    auto const position = m_ring.slot.post_and_keep(cqe);
    if (!position) {
        return false;
    }
    m_ring.last_position = position;
    m_ring.last_timestamp = timestamp;
    m_timestamp.reset();
    return true;
}

/// The line is masked and let go of outside the lock, after the state is set: a physical line's
/// mask_interrupt() is empty, and the detach that lets the line go masks it, under the line's lock,
/// as the line's last action leaves. Once Destroyed is set, a handler that still runs finds it and
/// does nothing. A physical line's handler is called under its line's lock (L1), which letting go
/// of the line takes to wait for a handler in flight; holding L2 across that would be L2 -> L1
/// against the handler's L1 -> L2. For a virtual interrupt the three calls do nothing. The design's
/// open questions on this order are in .agents/tasks/archive/2610/microkernel-interrupts/DESIGN.md.
auto InterruptDispatcher::destroy() -> Status {
    m_canary.verify<Self>();

    auto old_state = State::Destroyed;
    {
        Guard const guard{m_spinlock, IrqSave};
        old_state = std::exchange(m_state, State::Destroyed);
    }
    if (old_state == State::Destroyed) {
        // Destroyed already: by an earlier destroy(), or by the kernel taking
        // the line away. In the second case the removal may be using the
        // object -- the action embedded in it -- until it lets the line go,
        // and this caller is about to free the object. The detach waits for
        // the removal, or finds it done.
        unregister_interrupt_handler();
        return Status::Ok;
    }

    // After the state, so that a thread this wakes finds the object destroyed.
    sync_signals();

    // Physical lines are masked by irq::detach() under L1; virtual interrupts
    // have no line to detach.
    unregister_interrupt_handler();

    {
        Guard const guard{m_spinlock, IrqSaveAndPreemptDisable};

        // Bound: no thread is parked to wake, since a bind refuses an interrupt
        // a thread waits on (m_waiter) and a wait refuses a bound one. The packet
        // comes off the port instead, as the port keeps only a pointer into this
        // object. Once Destroyed is set nothing queues it again, so after this
        // no port holds it.
        if (m_port) {
            auto const removed = m_port->remove_interrupt_packet(&m_port_packet);
            if (old_state == State::NeedAck && !removed) {
                return Status::NotFound;
            }
            return Status::Ok;
        }
        if (is_bound_to_ring()) {
            m_ring.slot.give_back();
            return Status::Ok;
        }
        // Wakes the parked waiter -- one at most, as m_waiter keeps it -- which
        // then finds Destroyed and answers Cancelled; with none parked, the
        // signal is latched and the next wait finds Destroyed before it would
        // park.
        m_event.signal();
    }
    return Status::Ok;
}

auto InterruptDispatcher::line_revoked() -> void {
    m_canary.verify<Self>();
    // A virtual interrupt has no line to lose, and its destroy raises Idle
    // through a mutex that cannot be taken under L2.
    DEBUG_ASSERT(!is<VirtualInterruptDispatcher>(), "a virtual interrupt's line was taken away");

    // Ahead of the guard, so that it runs after it.
    auto const told = gktl::defer([this] { run_interleave_hook(InterleavePoint::LineRevoked); });
    Guard const guard{m_spinlock, IrqSaveAndPreemptDisable};
    auto const old_state = std::exchange(m_state, State::Destroyed);
    if (old_state == State::Destroyed) {
        return;
    }

    // destroy()'s tail: a bound port loses the packet it holds, whose time is
    // lost with the object; otherwise the parked waiter wakes and finds
    // Destroyed, and with none parked the signal is latched for the next wait.
    // Only a physical interrupt has a line to lose, so no signal to keep up.
    if (m_port) {
        // Nothing to report: the object is destroyed, and a packet already
        // read by the port's reader is not this removal's to give back.
        auto _ = m_port->remove_interrupt_packet(&m_port_packet);
        return;
    }
    if (is_bound_to_ring()) {
        m_ring.slot.give_back();
        return;
    }
    m_event.signal();
}

auto InterruptDispatcher::bind(ustl::Arc<PortDispatcher> port, u64 const key) -> Status {
    m_canary.verify<Self>();

    // Preemption off: a packet sent here posts the port's semaphore, which
    // may wake a thread.
    Guard const guard{m_spinlock, IrqSaveAndPreemptDisable};
    if (m_state == State::Destroyed) {
        return Status::Cancelled;
    }
    // Nothing signals m_event once bound, nor does a destroy of a bound interrupt, so a thread left
    // waiting under a bind would stay parked for good. m_waiter, not Waiting, says whether one is:
    // a trigger moves the state on to Triggered before the waiter has parked.
    if (m_waiter != nullptr) {
        return Status::BadState;
    }
    if (m_port || is_bound_to_ring()) {
        return Status::AlreadyBound;
    }

    // The packet is on no port's queue: an unbind took it back or found it
    // read, and a never-bound interrupt never sent it. So the key can be
    // written under L2 alone; the port reads it under L3 once queued.
    m_port = std::move(port);
    m_port_packet.key = key;

    // Nothing signals m_event while bound, and nothing may stand latched on it either: a signal
    // latched by a trigger before the bind, with no one parked, would wake the first wait after an
    // unbind at once, and that wait would find the Waiting it set itself and answer BadState.
    m_event.unsignal();

    // An interrupt nobody has taken yet goes out now. One in NeedAck waits
    // for the ack: the wait that took the last interrupt is still owed one.
    if (m_state == State::Triggered) {
        auto _ = send_packet_locked(); // Never queued here, so it cannot fold.
        m_state = State::NeedAck;
    }
    return Status::Ok;
}

/// The port reference is moved out under the lock and dropped after it:
/// the last reference to a port runs its destructor, which is no work for a
/// spin lock held with interrupts off.
auto InterruptDispatcher::unbind(ustl::Arc<PortDispatcher> const &port) -> Status {
    m_canary.verify<Self>();

    ustl::Arc<PortDispatcher> unbound;
    Guard const guard{m_spinlock, IrqSave};
    if (m_port != port) {
        return Status::NotFound;
    }
    if (m_state == State::Destroyed) {
        return Status::Cancelled;
    }

    // Taken back first, while the port still holds it, so that no packet of
    // an unbound interrupt stays queued: a port_wait after the unbind would
    // otherwise read a packet whose interrupt may already be gone.
    auto const removed = m_port->remove_interrupt_packet(&m_port_packet);
    m_port_packet.key = 0;
    unbound = std::move(m_port);

    // A packet nobody read was never delivered, so the interrupt it carried
    // is pending again, for a wait or the next bind. A packet already read
    // was delivered, and the interrupt stays in NeedAck, owed its ack -- now
    // a wait, as it is unbound.
    if (m_state == State::NeedAck && removed) {
        m_state = State::Triggered;
        m_timestamp = m_port_packet.timestamp;
        m_port_packet.timestamp = 0;
    }
    return Status::Ok;
}

auto InterruptDispatcher::bind_ring(EventRingReservation slot, u64 const key) -> Status {
    m_canary.verify<Self>();
    DEBUG_ASSERT(slot.num_slots() == 1, "an interrupt bound to a ring without a slot there");

    Guard const guard{m_spinlock, IrqSaveAndPreemptDisable};
    if (m_state == State::Destroyed) {
        return Status::Cancelled;
    }
    if (m_waiter != nullptr) {
        return Status::BadState;
    }
    if (m_port || is_bound_to_ring()) {
        return Status::AlreadyBound;
    }

    m_ring.slot = std::move(slot);
    m_ring.key = key;
    m_ring.last_position.reset();
    m_ring.last_timestamp = 0;
    m_event.unsignal();

    if (m_state == State::Triggered) {
        if (deliver_ring_locked()) {
            m_state = State::NeedAck;
        }
    }
    return Status::Ok;
}

auto InterruptDispatcher::unbind_ring() -> Status {
    m_canary.verify<Self>();

    // Ahead of the guard, so that the ring is let go of after it.
    RingBinding unbound;
    Guard const guard{m_spinlock, IrqSave};
    if (!is_bound_to_ring()) {
        return Status::NotFound;
    }
    if (m_state == State::Destroyed) {
        return Status::Cancelled;
    }
    auto const unread = m_ring.last_position && m_ring.slot.is_unread(*m_ring.last_position);
    unbound = std::exchange(m_ring, {});

    // A completion nobody read yet was not acknowledged, so restore the interrupt as pending for
    // the next wait or bind, matching unbind(port). A completion already read stays in NeedAck.
    if (m_state == State::NeedAck && unread) {
        m_state = State::Triggered;
        m_timestamp = unbound.last_timestamp;
    }
    return Status::Ok;
}

/// Only the path that moves to Idle clears the debt, and it tells the line so
/// after the lock is dropped, as wait() does. Every other path returns from
/// inside the lock's scope: an ack that sends the next packet leaves the
/// object owed an ack for it, and telling the line there would unmask a
/// level line whose device the driver has not serviced for that packet yet.
/// The line rechecks the owner's debt under L1 -> L2, so an older ack cannot
/// clear a newer dispatch's hold after this scope releases L2.
auto InterruptDispatcher::ack() -> Status {
    m_canary.verify<Self>();

    {
        // Preemption off: the next packet, if one goes out, may wake a thread.
        Guard const guard{m_spinlock, IrqSaveAndPreemptDisable};
        if (!m_port && !is_bound_to_ring()) {
            return Status::BadState;
        }
        if (m_state == State::Destroyed) {
            return Status::Cancelled;
        }
        if (m_state != State::NeedAck) {
            return Status::Ok;
        }
        // Folding into the unread completion, as a port does, would lose an interrupt: the
        // program may have looked at it already and not yet published its head.
        if (is_bound_to_ring() && m_ring.last_position &&
            m_ring.slot.is_unread(*m_ring.last_position)) {
            return Status::ShouldWait;
        }

        // Interrupts arrived since the last packet: the next goes out at
        // once, and the object stays in NeedAck, owed an ack for it.
        if (m_timestamp.is_some()) {
            auto const sent = m_port ? send_packet_locked() : deliver_ring_locked();
            if (!sent) {
                // The last packet is still queued, unread, or the ring is full.
                return Status::BadState;
            }
            return Status::Ok;
        }
        m_state = State::Idle;
    }

    run_interleave_hook(InterleavePoint::BeforeCompletion);
    unmask_interrupt();
    return Status::Ok;
}

auto InterruptDispatcher::on_zero_handles() -> void {
    // Nothing to report to: the last handle is gone, and a destroy that has
    // already run makes this one do nothing.
    auto _ = destroy();
}

auto InterruptDispatcher::unmask_interrupt() -> void {
    if (auto *const physical = as_mut<InterruptEventDispatcher>(); physical != nullptr) {
        physical->unmask_line();
        return;
    }
    sync_signals();
}

auto InterruptDispatcher::unregister_interrupt_handler() -> void {
    if (auto *const physical = as_mut<InterruptEventDispatcher>(); physical != nullptr) {
        physical->unregister_line();
    }
}
} // namespace ours::object
