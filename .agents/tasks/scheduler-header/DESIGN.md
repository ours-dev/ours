# scheduler-header: the public header declares only what other code calls

**Date**: 2026-12-30
**Status**: Accepted

## Problem
`ours/task/scheduler.hpp` declares 44 private member functions of `Scheduler`. Only 11 are called by the classes `Scheduler` names friends (table below). The others are there because C++ gives private access to a class's members and friends, never to a namespace:

- 35 of the 44 use `Scheduler`'s own members, so they must be members of something with that access.
- `Thread`, `SchedulerState`, `OwnedWaitQueue` and others name `class Scheduler` a friend. With those lines removed, 37 functions stop compiling, 17 of them only because `Thread::scheduler_state()` is private.

So a helper cannot be written in a namespace in a `.cpp`; it goes into the header, and each change to one rebuilds its includers (about 49 of the 353 objects of the dbg kernel). The user raised this on 2026-12-29. A change in the working tree that day moves `wait_until_off_cpu()` into an anonymous namespace and does not compile: `'scheduler_state' is a private member of 'ours::task::Thread'`.

## Goals and non-goals
Goals:
- The public header declares what other code calls, and no other function.
- A helper only one `.cpp` uses is written once, in that `.cpp`.
- The run queue lock stays checked by Clang's thread safety analysis.
- No change to behaviour, state, locks or lock order. `fair.hpp` and `fair.cpp` are not edited.

Non-goals:
- Moving `Scheduler`'s data members out of the public header.
- Changing how classes dispatch (`sched-ops-table`).

## Design
A nested class has the access its enclosing class has, and the access that class was granted as a friend. `Scheduler::Pi` already relies on this. The helpers become static functions of nested classes that the public header only names.

### Objects
| Object | Declared in | Holds | Never |
|---|---|---|---|
| `Scheduler` | `ours/task/scheduler.hpp` | the per-CPU state and lock, the public verbs, the operations its friends call | declares a helper no outsider calls |
| `Scheduler::Impl` | `kernel/kernel/task/scheduler_impl.hpp`, private to the scheduler | helpers shared by `scheduler.cpp`, `scheduler_pi.cpp` and the test access | holds data |
| `Scheduler::Local` | `scheduler.cpp`, bodies in the class | helpers only that file uses | is named outside it |

### The public header
```cpp
class Scheduler {
  public:            // unchanged
  private:
    // friends, unchanged
    struct Impl;     // shared by the scheduler's sources
    struct Local;    // scheduler.cpp only

    static auto preempt(Thread *) -> void;                          // Thread::Current
    static auto reschedule(Thread *) -> void;                       // Thread::Current
    static auto yield_thread(Thread *) -> void;                     // Thread::Current
    static auto yield_to_thread(Thread *, Thread *) -> Status;      // Thread::Current
    static auto set_idling(bool) -> void;                           // Thread::Current
    auto set_state(State, bool) -> void;                            // set_active()
    auto update_runtime() -> void;                                  // RunQueueGuard
    // data members, unchanged
};
```

### A helper
```cpp
struct Scheduler::Impl {
    TA_REQUIRES(self.get_lock())
    static auto enqueue_thread(Scheduler &self, Thread *thread, EnqueueOptions options) -> void;
};
```
`Impl` holds what crosses files: `enqueue_thread`, `dequeue_thread`, `schedule_of`, `check_profile_preempt`, `assert_thread_in_scheduler`, `reschedule_mask`, `with_thread_rq`, and the test hooks. Every other helper goes to `Local`.

### Thread state
`Thread::scheduler_state() const` becomes public; the non-const overload stays with the friends. A helper that only reads is then a plain function in an anonymous namespace, taking `Thread const &`:

```cpp
namespace {
    auto wait_until_off_cpu(Thread const &thread) -> void;
}
```

`thread_of()` and `state_of()`, which only lend `Scheduler`'s friendship to the tests, are deleted; `Thread` names `SchedulerTestAccess` a friend.

### Who reaches what
| Caller | Reaches | After |
|---|---|---|
| other subsystems, Fair | public verbs, `of()`, `num_runnable()`, domains | unchanged |
| `Thread::Current` | five operations | unchanged |
| `RunQueueGuard` | `update_runtime` | unchanged |
| `DeadlineScheduler` | `m_clock` | unchanged |
| `ISchedule::Puller` | `attach_thread`, `detach_thread`, `finish_migration`, `schedule_of`, `reschedule_mask` | through `Impl` or `Local`, being a friend |
| `Scheduler::Pi` | queue operations | through `Impl` |
| tests | a few helpers, thread state | include the private header, as the IRQ tests do |
| a free function in a `.cpp` | thread state, read only | `Thread const &` |

### Concurrency and failure
No lock, context, order or state changes, and no new failure path. An annotation that named `get_lock()` names `self.get_lock()`. A probe compiled with the kernel's flags against copies of the headers showed:

- a nested class reads private `Scheduler` and `SchedulerState` members;
- calling a `TA_REQUIRES(self.get_lock())` function without the lock is still an error;
- with the const overload public, a namespace function reads through `Thread const &`, and through `Thread &` is still refused.

Linux draws the same line with files: `struct rq` and the helpers are in `kernel/sched/sched.h`, private to that directory.

## Alternatives considered
- **A static facade plus a private class** (`Scheduler` holds only static verbs; `CpuScheduler`, with data and methods, is defined in the private header). Helpers stay methods, and the data, `fair.hpp` and `deadline.hpp` leave the public header. Rejected for now: every outside `Scheduler::of(cpu).x()` needs a facade function, which is the adapter this work removes, and `fair.cpp`, the user's file, has such calls. The chosen design does not block it later.
- **Free functions with public accessors.** They cannot reach `Scheduler`'s members, which 35 of the 44 use, unless those become public to every includer.
- **A friend declaration per function.** Each names the function in the header: the same growth.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Where helpers live | nested classes; facade plus private class | nested classes | - | nested classes, 2026-12-30 |
| Helpers only `scheduler.cpp` uses | `Local`, written once in the file; all declared in the private header | `Local` | - | `Local`, 2026-12-30 |
| `Thread::scheduler_state() const` | public; friends only | public | - | public, 2026-12-30 |
| Test hooks | tests include the private header; keep them in the public header | private header | - | private header, 2026-12-30 |

The cost of the choice: a method becomes a static function with a `Scheduler &self` parameter, so inside a helper a member reads `self.m_clock`.

## Testing and verification
- Behaviour does not change, so no new behaviour test: both images build and boot, and the scheduler's kernel tests pass.
- One class of helpers per commit, each building on its own.
- `./ours perf code-size` and `step-count` on the switch and wakeup paths before and after. A static function with a reference has a member function's calling convention, so no difference is expected. A body written in the class is implicitly inline and may be inlined where it was not; any difference is explained before the step lands.

## Open questions
- The uncommitted change in the baseline checkout edits `scheduler.hpp` and `scheduler.cpp`: it is merged here when it is committed.
- `sched-ops-table` (Proposed) edits the same files: one after the other, not beside each other.
- `feat/sched-idle-checker`, merged into this branch, adds `is_movable` and `log_count`, which move with the rest: 46 private functions, not 44.
