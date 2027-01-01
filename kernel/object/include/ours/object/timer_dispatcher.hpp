/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_TIMER_DISPATCHER_HPP
#define OURS_OBJECT_TIMER_DISPATCHER_HPP 1

#include <ours/dpc.hpp>
#include <ours/lockdep.hpp>
#include <ours/object/dispatcher.hpp>
#include <ours/object/event_ring_reservation.hpp>
#include <ours/object/handle.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/time/timer.hpp>
#include <ours/types.hpp>

#include <ustl/rc.hpp>

namespace ours::object {
/// Rights a freshly created timer handle carries. Read and Write arm and cancel the timer;
/// Destroy permits revoking minted handles when applicable.
constexpr auto RIGHTS_DEFAULT_TIMER =
    Rights::Basic | Rights::Read | Rights::Write | Rights::Destroy;

class TimerDispatcher;
using TimerDispatcherBase = SoloDispatcher<TimerDispatcher, RIGHTS_DEFAULT_TIMER>;

/// A monotonic oneshot timer exposed as a kernel object.
///
/// The dispatcher owns a `time::Timer` and, while armed, a slot on the ring its expiry goes to.
/// Thread-context arm, cancel, and teardown operations serialize on `m_op_lock` so
/// `time::Timer::cancel()` always runs with `m_state_lock` dropped, preventing deadlocks with
/// expiration callbacks running in interrupt context.
///
/// An expiry does two things, in two contexts. Its handler, in interrupt context, delivers the
/// completion to the ring. `Signals::Signaled` is raised under a Mutex, so the handler only records
/// that it is owed and queues a Dpc, which raises it in a thread. Whoever holds `m_op_lock` settles
/// what is owed: the Dpc, or an arm or a cancel that came before it, which raises the signal for
/// the observers and then clears it, so no expiry goes untold and none shows after a cancel.
class TimerDispatcher final: public TimerDispatcherBase {
    using Base = TimerDispatcherBase;
    using Self = TimerDispatcher;

  public:
    /// Creates a new disarmed monotonic `TimerDispatcher` into |out| with default rights in
    /// |rights|.
    ///
    /// Returns:
    ///   - `Status::Ok`: timer created and written to |out|.
    ///   - `Status::InvArgs`: |out| or |rights| is null.
    ///   - `Status::NoMemory`: kernel allocation failed.
    [[nodiscard]]
    static auto create(KernelHandle<TimerDispatcher> *out, Rights *rights) -> Status;

    /// Arms this timer for |deadline|, in place of any arming before it, to deliver its expiry as a
    /// completion with |key| in |slot|.
    ///
    /// Behavior: `Signals::Signaled` is raised after the completion is delivered, by a Dpc, so a
    /// reader of the completion may not see it yet.
    ///
    /// Returns:
    ///   - Ok: armed.
    ///   - Cancelled: the timer's last handle has closed. The slot is given back.
    ///
    /// Pre:
    ///   - |slot| holds one.
    [[nodiscard]]
    auto arm_ring(time::Deadline deadline, EventRingReservation slot, u64 key) -> Status;

    /// Cancels any pending arming, waits for any in-flight expiration handler to finish, clears
    /// `Signals::Signaled`, and gives back the slot of an arming that did not expire.
    auto cancel() -> void;

    /// Marks the timer closed, and cancels any arming, when the last user handle closes.
    auto on_zero_handles() -> void;

  private:
    friend class Dispatcher;

    TimerDispatcher() = default;
    ~TimerDispatcher();

    /// The object's yes/no facts, as one word, written under m_state_lock.
    enum class Flags : u8 {
        None,
        /// The last handle is gone: no arming, and no signal for an expiry.
        Closed = 0_bit,
        /// An expiry has still to raise Signals::Signaled.
        SignalOwed = 1_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    static auto on_timer_expired(Self *self, time::Timer *timer) -> time::Timer::HandlerResult;

    /// The Dpc's callback. It may drop the last reference to the object.
    static auto on_signal_dpc(Dpc *dpc) -> void;

    /// Takes the slot of the last arming out, for the caller to drop with no spin lock held.
    [[nodiscard]]
    TA_REQUIRES(m_op_lock) auto take_slot() -> EventRingReservation;

    /// Raises Signals::Signaled if an expiry still owes it.
    TA_REQUIRES(m_op_lock)
    auto raise_owed_signal() -> void;

    mutable lockdep::Lock<sync::Mutex> m_op_lock{lockdep::lock_class<struct TimerOpMutex>};
    mutable lockdep::Lock<sync::SpinLock> m_state_lock{
        lockdep::lock_class<struct TimerStateSpinLock>};
    /// Where the expiry goes. Spent by it, in interrupt context, and then kept for a thread to drop
    /// with the next arming, a cancel or the Dpc.
    EventRingReservation m_slot TA_GUARDED(m_state_lock);
    u64 m_key TA_GUARDED(m_state_lock) = 0;
    Flags m_flags TA_GUARDED(m_state_lock) = Flags::None;
    /// The queued Dpc's reference to the object; empty when the Dpc is not queued.
    ustl::Arc<Self> m_signal_dpc_ref TA_GUARDED(m_state_lock);
    Dpc m_signal_dpc{&Self::on_signal_dpc, this};
    time::Timer m_timer{time::ClockId::Monotonic};
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_TIMER_DISPATCHER_HPP
