# scheduler-header: no adapter is declared in the public scheduler header

**Date**: 2026-12-30
**Status**: Implemented

## Problem
`ours/task/scheduler.hpp` grows with accessors, queries, assertions and wrappers that no outside code needs. C++ gives private access to a class's members and friends, never to a namespace:

- `Thread`, `SchedulerState`, `OwnedWaitQueue` and others name `class Scheduler` a friend, and the helpers read `Scheduler`'s own members. So a helper cannot be written in a namespace in a `.cpp`.
- It goes into the header instead, and each change to one rebuilds the header's includers (about 49 of the 353 objects of the dbg kernel).

The user raised this on 2026-12-29: unimportant things that need not be exposed swell the header. The complaint is about these adapters, not about the scheduler declaring its own operations.

## Goals and non-goals
Goals:
- The public header declares the scheduler's interface and its own operations, private ones included, and no adapter.
- A helper only one `.cpp` uses is written once, in that `.cpp`.
- The run queue lock stays checked by Clang's thread safety analysis.
- No change to behaviour, state, locks or lock order. `fair.hpp` and `fair.cpp` are not edited.

Non-goals:
- Moving `Scheduler`'s data members out of the public header.
- Moving private functions out merely because no outside code calls them.
- Changing how classes dispatch (`sched-ops-table`).

## Design

### What leaves the header
| Kind | Test | Where it goes |
|---|---|---|
| The scheduler's own operation | it changes a run queue or the running thread, or decides where a thread goes or whether to preempt | declared in the class |
| An adapter | all it does is hand out a field, answer a bookkeeping question, assert, or wrap a lock or a walk around a caller's work | `Impl`, `Local`, or a namespace of its `.cpp` |

Of the 41 private functions left after the read-only helpers and the test accessors went, 11 are adapters:

| Goes to | Functions |
|---|---|
| `Scheduler::Impl` (more than one source calls it) | `schedule_of`, `assert_thread_in_scheduler`, `with_thread_rq`, `reschedule_mask`, `num_kept`, `num_profile_reschedules` |
| `Scheduler::Local` (only `scheduler.cpp`) | `schedule_unlocked`, `with_target_rq`, `for_each_waiting`, `is_current_charged`, `log_count` |

The 30 operations that stay:

| Group | Functions |
|---|---|
| called by `Thread::Current` | `preempt`, `reschedule`, `yield_thread`, `yield_to_thread`, `set_idling` |
| run queue | `enqueue_thread`, `dequeue_thread`, `attach_thread`, `detach_thread`, `account_enqueue`, `account_dequeue` |
| placement and migration | `select_cpu_for`, `place_woken_thread`, `enforce_affinity`, `finish_migration`, `drain_migrations` |
| preemption | `check_unpark_preempt`, `check_profile_preempt`, `arm_preemption_deadline` |
| switching | `reschedule_common`, `pick_next_thread`, `prepare_next_thread`, `put_prev_thread`, `set_next_thread`, `switch_context`, `complete_context_switch` |
| time and state | `update_clock`, `charge_current`, `update_runtime`, `set_state` |

### Objects
A nested class has the access its enclosing class has, and the access that class was granted as a friend. `Scheduler::Pi` already relies on this. The public header only names the two classes.

| Object | Declared in | Holds | Never |
|---|---|---|---|
| `Scheduler` | `ours/task/scheduler.hpp` | the per-CPU state and lock, the public verbs, its own operations | declares an adapter |
| `Scheduler::Impl` | `kernel/kernel/task/scheduler_impl.hpp`, private to the scheduler | adapters shared by `scheduler.cpp`, `scheduler_pi.cpp` and the test access | holds data |
| `Scheduler::Local` | `scheduler.cpp`, bodies in the class | adapters only that file uses | is named outside it |

```cpp
struct Scheduler::Impl {
    TA_REQUIRES(self.get_lock())
    static auto schedule_of(Scheduler &self, Discipline discipline) -> ISchedule &;
};
```

### Thread state
`Thread::scheduler_state() const` is public; the non-const overload stays with the friends. A helper that only reads is a plain function in an anonymous namespace, taking `Thread const &`:

```cpp
namespace {
    auto wait_until_off_cpu(Thread const &thread) -> void;
}
```

`thread_of()` and `state_of()`, which only lent `Scheduler`'s friendship to the tests, are gone; `Thread` names `SchedulerTestAccess` a friend.

### Who reaches what
| Caller | Reaches | After |
|---|---|---|
| other subsystems, Fair | public verbs, `of()`, `num_runnable()`, domains | unchanged |
| `Thread::Current`, `RunQueueGuard`, `DeadlineScheduler` | operations and `m_clock` | unchanged |
| `ISchedule::Puller`, `Scheduler::Pi` | queue operations, `schedule_of`, `reschedule_mask` | operations as before; adapters through `Impl` |
| tests | queue operations, counters, thread state | include the private header, as the IRQ tests do |
| a free function in a `.cpp` | thread state, read only | `Thread const &` |

### Concurrency and failure
No lock, context, order or state changes, and no new failure path. An annotation that named `get_lock()` names `self.get_lock()`. A probe compiled with the kernel's flags against copies of the headers showed:

- a nested class reads private `Scheduler` and `SchedulerState` members;
- calling a `TA_REQUIRES(self.get_lock())` function without the lock is still an error;
- with the const overload public, a namespace function reads through `Thread const &`, and through `Thread &` is still refused.

Linux draws the same line with files: `struct rq` and the helpers are in `kernel/sched/sched.h`, private to that directory.

## Alternatives considered
- **Move every private function no outside code calls** (the first version of this design). Landed as `661b2ac35` and `9fa8be916`, reverted by `43af97eb4`: it took `enqueue_thread`, `put_prev_thread`, `set_next_thread` and the rest of the scheduler's own operations out of the class, leaving 7 declarations that did not say what the scheduler does.
- **A static facade plus a private class** (`Scheduler` holds only static verbs; `CpuScheduler`, with data and methods, is defined in the private header). Rejected for now: every outside `Scheduler::of(cpu).x()` needs a facade function, which is the adapter this work removes, and `fair.cpp`, the user's file, has such calls. The chosen design does not block it later.
- **Free functions with public accessors.** They cannot reach `Scheduler`'s members unless those become public to every includer.
- **A friend declaration per function.** Each names the function in the header: the same growth.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Where adapters live | nested classes; facade plus private class | nested classes | - | nested classes, 2026-12-30 |
| Adapters only `scheduler.cpp` uses | `Local`, written once in the file; all declared in the private header | `Local` | - | `Local`, 2026-12-30 |
| `Thread::scheduler_state() const` | public; friends only | public | - | public, 2026-12-30 |
| Test hooks | tests include the private header; keep them in the public header | private header | - | private header, 2026-12-30 |
| What leaves the header | every private function no outside code calls; adapters only | adapters only | - | adapters only, 2026-12-30, after the first choice landed and was reverted |

The cost of the choice: a method becomes a static function with a `Scheduler &self` parameter, so inside an adapter a member reads `self.m_clock`.

## Testing and verification
- Behaviour does not change, so no new behaviour test: both images build and boot, and the scheduler's kernel tests pass.
- One class of adapters per commit, each building on its own.
- `./ours perf code-size` and `step-count` on the switch and wakeup paths before and after. A static function with a reference has a member function's calling convention, so no difference is expected. A body written in the class is implicitly inline and may be inlined where it was not; any difference is explained before the step lands.

## Open questions
- The uncommitted change in the baseline checkout edits `scheduler.hpp` and `scheduler.cpp`: whichever lands second resolves the conflict.
- `sched-ops-table` (Proposed) edits the same files: one after the other, not beside each other.
