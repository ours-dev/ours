/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_EVENT_HPP
#define OURS_EVENT_HPP 1

#include <ours/status.hpp>
#include <ours/task/wait_queue.hpp>

#include <gktl/canary.hpp>
#include <ustl/option.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::sync {
// Every byte a thread is made of has a name: a gap is a padding member, sized to be renamed into
// the next field that needs the room.
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wpadded"

/// A state threads wait on, one bit: signalled or not. signal() sets it, waking whoever waits, and
/// unsignal() clears it so a later wait() blocks again. Signals are not counted: a manual-reset
/// event stays signalled through any number of waits, and an AutoUnsignal one keeps at most one
/// signal for the next wait(). A Semaphore counts instead; see it for which a waiter wants.
///
/// An Event says "this has happened" (a transition is done, a handle has closed, a queue has
/// something in it).
class Event {
    using Self = Event;

  public:
    /// How an event behaves once signalled, chosen when it is made.
    ///
    /// None is a manual-reset event: a signal releases every waiter and stays standing until
    /// unsignal(), so every later wait() returns at once. AutoUnsignal hands each signal to exactly
    /// one waiter: signal() wakes one if any is parked and leaves nothing standing, or, with none
    /// parked, latches the signal for the next wait() to consume.
    enum class Options : u32 {
        None = 0,
        AutoUnsignal = 0_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Options);

    /// A manual-reset event, not signalled.
    Event() : Event(Options::None) {}

    /// An event of the kind |options| names, not signalled.
    explicit Event(Options const options)
        : m_wq(), m_canary(this), m_options(options), m_result() {}

    auto signal(Status = Status::Ok) -> void;

    auto unsignal() -> void;

    auto wait() -> Status {
        return wait_etc(time::Deadline::infinite(), task::Interruptible::No,
                        task::ThreadSignals::None);
    }

    auto wait(time::Deadline const &deadline,
              task::ThreadSignals sigmask = task::ThreadSignals::None) -> Status {
        return wait_etc(deadline, task::Interruptible::Yes, sigmask);
    }

    /// A deadline the caller may choose not to be interrupted in: a join
    /// waits out its deadline whatever signals the joiner gets
    /// (Thread::join() blocks with Interruptible::No).
    auto wait(time::Deadline const &deadline, task::Interruptible interruptible) -> Status {
        return wait_etc(deadline, interruptible, task::ThreadSignals::None);
    }

  protected:
    auto wait_etc(time::Deadline, task::Interruptible interruptible, task::ThreadSignals sigmask)
        -> Status;

  private:
    task::WaitQueue m_wq;
    gktl::Canary m_canary;
    Options const m_options;
    ustl::Option<Status> m_result TA_GUARDED(m_wq.get_lock());
};
#pragma clang diagnostic pop

} // namespace ours::sync

#endif // #ifndef OURS_EVENT_HPP