/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_USER_THREAD_CALLBACKS_HPP
#define OURS_TASK_USER_THREAD_CALLBACKS_HPP 1

#include <ours/task/exception.hpp>


namespace ours::task {
/// What a thread that runs a user program tells the layer that gave it the program.
///
/// The scheduler's side knows a user thread by this alone: whether there is one says whether the
/// thread enters user mode. Every call but on_destroy() is made by the thread itself, with
/// interrupts on and no lock held, so an implementation may block.
class UserThreadCallbacks {
  public:
    UserThreadCallbacks(UserThreadCallbacks const &) = delete ("its thread points to it");
    auto operator=(UserThreadCallbacks const &)
        -> UserThreadCallbacks & = delete ("its thread points to it");

    /// The thread is about to stop for a suspend.
    virtual auto on_suspend() -> void = 0;

    /// The thread runs again after on_suspend().
    virtual auto on_resume() -> void = 0;

    /// The thread raised |context| in user mode and the architecture cannot resolve it.
    ///
    /// Returns:
    ///   - Resume: the thread goes back to user mode.
    ///   - End: the thread has been given the Kill signal, which ends it on its way there.
    [[nodiscard]]
    virtual auto on_user_exception(ExceptionContext const &context) -> ExceptionOutcome = 0;

    /// The thread exits, and does not enter user mode again.
    virtual auto on_exit() -> void = 0;

    /// The thread is off its stack and its memory is given back.
    ///
    /// Behavior: the last call, made on the thread that reaps this one. What was kept alive for the
    /// thread, this object included, may go here.
    virtual auto on_destroy() -> void = 0;

  protected:
    UserThreadCallbacks() = default;
    ~UserThreadCallbacks() = default;
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_USER_THREAD_CALLBACKS_HPP
