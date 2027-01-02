/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_USER_THREAD_HPP
#define OURS_TASK_USER_THREAD_HPP 1

#include <ours/exception.hpp>
#include <ours/types.hpp>

namespace arch {
struct IrqFrame;
} // namespace arch

namespace ours::task {
/// The kinds of exception and policy codes are ABI (<ours/exception.hpp>); the kernel uses the same
/// definitions, not a copy.
using ours::ExceptionType;
using ours::PolicyCode;

[[nodiscard]]
constexpr auto to_string(ExceptionType const type) -> char const * {
    switch (type) {
        case ExceptionType::General:
            return "General";
        case ExceptionType::FatalPageFault:
            return "FatalPageFault";
        case ExceptionType::UndefinedInstruction:
            return "UndefinedInstruction";
        case ExceptionType::SwBreakpoint:
            return "SwBreakpoint";
        case ExceptionType::HwBreakpoint:
            return "HwBreakpoint";
        case ExceptionType::UnalignedAccess:
            return "UnalignedAccess";
        case ExceptionType::PolicyError:
            return "PolicyError";
        case ExceptionType::ProcessStarting:
            return "ProcessStarting";
    }
    return "?";
}

[[nodiscard]]
constexpr auto to_string(PolicyCode const code) -> char const * {
    switch (code) {
        case PolicyCode::BadSyscall:
            return "BadSyscall";
    }
    return "?";
}

/// What becomes of a thread that raised a user exception, as the object layer
/// decides it; the architecture acts on nothing else. Resume returns to ring 3
/// through the frame the exception saved, which a handler may have changed.
/// End never returns there: the object layer has given the thread the Kill
/// signal, its process's or its own, and the pending-signal check on the way
/// out ends it.
enum class ExceptionOutcome : u8 {
    Resume,
    End,
};

/// Everything known about one user exception, gathered by the architecture where it happened and
/// carried up to the object layer, which decides what becomes of the thread. The architecture fills
/// in what only it can read (the vector's name, the error code, CR2) while it still can, so nothing
/// above includes an arch header or re-reads a register.
struct ExceptionContext {
    ExceptionType type;
    /// The architecture's name for the vector ("page fault"), or the reason
    /// for a synthetic exception.
    char const *vector_name;
    usize error_code;
    VirtAddr ip;
    VirtAddr sp;
    /// The address that faulted, for a page fault; zero otherwise.
    VirtAddr fault_address;
    /// For a synthetic exception, which rule was broken and a detail of it
    /// (the call number, say); zero for an architectural one.
    u32 synth_code;
    u64 synth_data;
    /// The registers at the time, or null for a synthetic exception raised
    /// from inside a system call.
    arch::IrqFrame const *frame;
};

/// Prints the registers of |context|'s frame, or says there is none.
/// Implemented by the architecture (x86: faults.cpp).
auto arch_dump_exception_context(ExceptionContext const &context) -> void;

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

#endif // #ifndef OURS_TASK_USER_THREAD_HPP
