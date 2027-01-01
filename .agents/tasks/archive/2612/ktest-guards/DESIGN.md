# ktest-guards: a failed check counts from any thread, and a test takes back what it started

**Date**: 2026-12-31
**Status**: Implemented

## Problem

Ticket T-0069, with T-0062, T-0063 and T-0044. A kernel test returns from any line an `ASSERT_*` is on. What that left behind was nobody's:

- a thread the test had started went on reading the test's popped frame;
- the shell's thread stayed pinned, and a scheduler knob stayed changed, for every later test.

Two more defects were the framework's own. A failed check of a worker thread was printed as a framework error and did not fail its test. A `KTEST_F` built one object at its first run and kept it for all the others.

## Goals and non-goals

- A check fails the running test whichever thread makes it.
- A test that returns early leaves no thread of its own and the machine as it found it.
- Every run of a fixture's test has its own object.
- Not a goal: taking back what a test allocated, or ending a thread that refuses to end.

## Design

`ActiveTest` is the one record of the running test, in static storage. What another thread touches of it is atomic.

| Operation | Test's own thread | Another thread | No test published |
|---|---|---|---|
| failed `EXPECT_*` | counts, prints | counts, prints | framework error |
| failed `ASSERT_*` | as above, and the body returns | as above, and the worker's function returns | framework error |
| `KTEST_SKIP` | the test is skipped | framework error | framework error |

`Publish` keeps the outer record and puts it back, so a test may run another inside itself.

`ThreadGroup` owns the threads of a test.

| A member is | `finish()` or the destructor |
|---|---|
| never started | starts it with no routine, so that it only ends; joins it |
| running or parked | calls the stop callback, then again every 50 ms; joins it |
| ended | joins it |
| not ended after 10 s | one failed check that names it, and goes on waiting |

- Declared after the state its threads use, it is destroyed before it.
- The callback repeats because one that wakes a queue finds nobody in it if the thread has not parked yet.
- It waits without limit in the end. Returning would hand the thread a dead frame, and a run that hangs with a name on the console says more than one that corrupts itself.

`TestEnvironmentGuard` keeps the hard and soft affinity, the base profile and every knob. The runner holds one around each test.

Order of one run: guard, publish, construct, SetUp, body, TearDown, destroy, read the count, unpublish, guard undone.

Locks: none added. The base profile is read without the PI lock only by its own thread.

## Alternatives considered

- The active test in the thread's own record, inherited by the threads it spawns. It needs a field in `Thread` for the tests alone, and a check in a Dpc or an interrupt has no such thread.
- An `m_aborted` flag, which the ticket names. Nothing would read it.
- The fixture on the stack or the heap. The body shares the shell's kernel stack, and an allocation can fail; one test runs at a time, so one place per fixture type is enough.
- Kill a thread that does not end. It may hold a lock.

## Decisions

None beyond the ticket, which the user confirmed.

## Testing and verification

Host: `kernel/lib/ktest/test/`. Booted: `kernel/tests/ktest_guards_test.cpp`, suites `KtestWorkers`, `KtestThreadGroup`, `KtestEnvironment`, and `KtestFreshFixture`.

## Open questions

None.
