/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_PRIV_FRAME_WAITERS_HPP
#define OURS_MM_PRIV_FRAME_WAITERS_HPP 1

#include <ours/sync/event.hpp>
#include <ours/time/clock.hpp>

#include <type_traits>

namespace ours::mm {
/// The requests waiting for a frame (mm::wait_for_frame_allocation()) and the
/// one event that wakes them. A wake is a chance that a retry may succeed now:
/// the gate armed again, open or refusing, or a zone back over the line where
/// its Low pass admits a frame (relieve()). The event is auto-unsignal, so a
/// wake wakes one waiter, and that waiter passes it on (wait_then_retry()): one
/// wake reaches every waiter in turn without waking them all at once.
class FrameWaiters final {
    using Self = FrameWaiters;

  public:
    /// The one list of waiters.
    static auto get() -> Self &;

    FrameWaiters() = default;
    FrameWaiters(Self const &) = delete;
    auto operator=(Self const &) -> Self & = delete;

    /// Lets one waiter try again.
    auto wake_one() -> void {
        m_wake.signal();
    }

    /// Wakes one waiter for a zone that came back over its Low floor.
    ///
    /// Behavior: counted in pm.zone.relief. It wakes a thread, so it is called with no lock of the
    /// PMM's held.
    auto relieve() -> void;

    /// Sleeps until woken, and answers what |retry|, an allocation, then answers.
    ///
    /// Behavior: the wake goes on to the next waiter unless this one was put off again, by the gate
    /// or at a zone's Low. Then the next opening, or the next return that brings a zone back above
    /// Low, wakes them. A refusal goes on too, so that every waiter hears it.
    ///
    /// Returns:
    ///   - what |retry| answers.
    ///   - TimeOut, or what an interrupted wait answers: |retry| was not called.
    template <typename Retry>
    auto wait_then_retry(time::Deadline const &deadline, task::Interruptible const interruptible,
                         Retry &&retry) -> std::invoke_result_t<Retry> {
        if (auto const status = m_wake.wait(deadline, interruptible); Status::Ok != status) {
            return ustl::err(status);
        }
        auto result = retry();
        if (result || Status::ShouldWait != result.unwrap_err()) {
            wake_one();
        }
        return result;
    }

  private:
    sync::Event m_wake{sync::Event::Options::AutoUnsignal};
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_PRIV_FRAME_WAITERS_HPP
