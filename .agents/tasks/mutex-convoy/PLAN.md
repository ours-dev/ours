# mutex-convoy: implement a release that wakes the head waiter and leaves the mutex free

**Date**: 2026-12-22
**Status**: Accepted

## Request

Implement `DESIGN.md` as explained to the user on 2026-12-22, then show the key code in VS Code. The non-goals are the design's: no queue for spinners, no adaptive spin, nothing for `CriticalMutex` or `RwLock`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1 and D2 | see `DESIGN.md` | (a) and (a) | None | (a) and (a), 2026-12-22 |

## Steps

1. Explore the state machine (`model.py`). It has to hold before any kernel code. No commit of its own.
2. Write the kernel tests for the new behaviour and see them fail on the old release.
3. Change `Mutex`, add the park that keeps a waiter's place and the owner assignment under a held queue lock. `verify`, then measure before and after. One commit for tests and change together, since the old tests of the hand-off cannot pass on the new release.

## Files

- `kernel/kernel/sync/mutex.cpp`, `kernel/include/ours/sync/mutex.hpp`: the protocol.
- `kernel/include/ours/task/wait_queue_base.hpp`, `kernel/kernel/task/wait_queue_base.cpp`: a waiter's place, kept across two parks.
- `kernel/include/ours/task/owned_wait_queue.hpp`, `kernel/kernel/task/owned_wait_queue.cpp`: the park that takes a place, and `assign_owner_locked()`.
- `kernel/tests/mutex_wake_test.cpp` (new), `kernel/tests/mutex_handoff_test.cpp`, `kernel/tests/pi_chain_test.cpp`: the contract.

## Test plan

- `python3 .agents/tasks/mutex-convoy/model.py --threads 3` and `--threads 4` print `no thread can be kept out for ever`; each `--mutate` fails.
- `ktest sel=Mutex*.*` passes, and the new tests fail before the change.
- `boot_check.py` passes on both images.
- `handlelookup.bench all samples=30`: no `slow:` line in ten boots.
