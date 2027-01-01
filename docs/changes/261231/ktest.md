# ktest changes

## Title: a failed check counts from any thread, and a test takes back what it started (T-0069, T-0062, T-0063, T-0044) (2026-12-31)

**Files**
- `kernel/lib/ktest/include/ktest/active_test.hpp`, `session.hpp`, `run_stage.hpp`, `ktest.hpp`: the record of the running test, and the verdict from it
- `kernel/lib/ktest/include/ktest/fixture.hpp`, `instantiate.hpp`: a fixture object per run
- `kernel/lib/ktest/include/ktest/thread_group.hpp`, `test_environment_guard.hpp`, `scoped_knob.hpp` and two sources: new
- `kernel/include/ours/task/scheduler_state.hpp`, `scheduler_profiles.hpp`: two const readers and an `operator==`, for the guard
- `kernel/tests/`: `deadline_pi`, `deadline_pi_stress`, `deadline_sched`, `deadline_balance`, `event_ring`, `irq_revoke`, `hotplug`, `charge`, `handoff`, `ischedule`, `override_stress` on the new scopes; `steal`, `steal_policy`, `sched_checker`, `count_watch`, `balancer` on `ScopedKnob`; `fair_debt`, `wait_queue_key` for T-0044
- `kernel/tests/ktest_guards_test.cpp`, `ktest_fixture_test.cpp`, `kernel/lib/ktest/test/`: the tests of all this

**Symptom**
- A check that failed on a thread the test had started printed an error, and the test was reported `OK`.
- An `ASSERT_*` that failed between starting a thread and joining it returned under the thread, which went on reading the test's popped frame. The same after a join that timed out.
- It also left the shell's thread pinned, or a scheduler knob changed, for every later test.
- Under `repeat=N`, a fixture's second run saw the members its first run had written.
- `DeadlinePi.*` failed now and then on an owner that had not inherited yet.

**Cause**
The framework kept its failure count in state only the test's own thread could reach, and it had no scope for what a test starts. Each test undid its work in its last lines, which an early return skips. The fixture was a function's static object.

T-0044 is a cause of its own. A thread that parks reads as parked before the queue's owner has been given its weight. The tests took the first for the second.

**Change**
- Any thread's failed check counts for the running test. `KTEST_SKIP` stays the test thread's.
- `ktest::ThreadGroup` joins every thread spawned through it, on whichever line the test returns. Its stop callback is called until they have ended. After 10 s it reports the thread by name as a failed check, and keeps waiting.
- The runner puts the test thread's affinities and base profile and the scheduler's knobs back after each test.
- A fixture's object is constructed and destroyed once per run.
- The console line of a failed test is `ktest: FAILED <name> (failed checks: N)`. The number of checks made is not counted any more; nothing read it.
- The tests of T-0044 look at the parked state under the thread's PI lock, which the parking thread holds until the owner has its weight.

Three errors of the tests came up with the moves. `deadline_sched` and `deadline_pi_stress` read a thread after joining it, when it is freed. Two hotplug tests could leave a CPU offline.

`override_stress` keeps its threads detached and its state leaked: its threads are what must survive a deadlock for the watchdog to report.

**Reference**
GoogleTest builds a fixture per test. `std::jthread` stops and joins in its destructor.

**Verification**
Before: on the old framework the new host tests fail, with the worker's failures uncounted and the fixture built once.

A trial that is not committed made the N-th ASSERT of each test fail and counted the threads alive around every test. Over the files T-0062 names, 162 ASSERTs failed in 72 runs on 4 CPUs. The number of live threads was 21 before, between and after, no test without an injected failure failed, and every run ended. The first version of the trial reported no leak because its script could not read a negative count; it was the trial that was wrong, and with it mended two `charge` tests, `deadline_pi_stress` and the last `hotplug` test were found still leaking.

After: `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 365, no failures. Every kernel test on one CPU: 249 passed, 135 skipped. The `numa` profile with `--all`: 380. The host tests under ASan with UBSan, TSan and LSan: 255 each. The kernel under UBSan: 53, 59 and 365; its kernel tests were run by hand (T-0086). `DeadlinePi.*` 50 times on 2 CPUs, the acceptance of T-0044: 50 of 50.

`ktest sel=all repeat=2`: each test passes twice but two, which fail whenever they run again in one boot, on the kernel before this change as well (T-0088).

**Deliberately not done**
- 17 other test files leave a thread behind after an early return, and a heap test panics: T-0087.
- The guard does not notice memory, handles or a CPU left offline.

**How it was found**
By reading, in the design review of `kernel/`. T-0044 was seen failing on 2026-12-30.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why must a `ThreadGroup` be declared after the state its threads use?
2. Why is the stop callback called more than once?
3. Why does a thread that reads as parked not mean that the queue's owner has inherited from it?
