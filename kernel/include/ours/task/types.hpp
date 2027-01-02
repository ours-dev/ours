/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_TYPES_HPP
#define OURS_TASK_TYPES_HPP 1

#include <ours/types.hpp>

#include <ustl/util/enum_bits.hpp>

namespace ours::task {
/// A thread's entry point: a plain function plus one pointer of context, which travels beside the
/// routine (`Thread::spawn()`); the routine's return value is the thread's exit code. Not a
/// `std::function`: the kernel has no global `operator new`, so a `std::function` works only while
/// what it stores fits the small buffer and panics when it does not, whereas a function pointer and
/// a `void *` cannot outgrow anything.
using ThreadStartRoutine = auto (*)(void *arg) -> i32;
using ThreadTrampolineRoutine = auto() -> void;

class Thread;
class IdlePowerThread;
class UserThreadCallbacks;

class AutoPreemptDisabler;
class AutoEagerReschedDisabler;

class WaiterState;
class WaitQueueBase;
class WaitQueue;
class OwnedWaitQueue;
class PiGraph;

/// Whether a thread parked on a wait queue may be woken by a signal. It describes how a thread
/// blocks, and the queues that read it are task's.
enum class Interruptible {
    Yes,
    No,
};

/// Requests pending against a thread: stop at the next safe point, die, or have its user stack
/// sampled before it returns to user space. They are orders the kernel gives one of its own
/// threads, checked when the thread parks and on its way back to user space, and no program sees
/// them; they are not ours::Signals, the ABI type of object signals that observers wait on through
/// a handle.
enum class ThreadSignals : u32 {
    None,
    Suspend = 0_bit,
    Kill = 1_bit,
    /// The sampling timer interrupted this thread in user space: walk its user stack on the way
    /// back there (Thread::Current::request_stack_sample()). Not a reason to stop waiting, unlike
    /// the two above.
    SampleStack = 2_bit,
};
USTL_ENABLE_ENUM_BITMASK(ThreadSignals);

/// The places every thread has for a pointer of a layer above, which alone knows what it points
/// to. A type kept in one names it as its `THREAD_SLOT` (Thread::slot()).
enum class ThreadSlot : u8 {
    /// object::PendingDeletions.
    PendingDeletions,
    /// object::ThreadDispatcher.
    ThreadDispatcher,
};
constexpr inline usize NUM_THREAD_SLOTS = 2;

} // namespace ours::task

#endif // #ifndef OURS_TASK_TYPES_HPP
