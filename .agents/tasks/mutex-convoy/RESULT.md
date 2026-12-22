# mutex-convoy: a release of a contended Mutex leaves it free and wakes the head waiter

**Date**: 2026-12-22

## Delivered
The commit that adds this file, on `exp/mutex-wake`: the protocol of DESIGN.md in `mutex.{hpp,cpp}`, `OwnedWaitQueue::assign_owner_locked()`, `WaiterState::Place`, the tests, the change record and stage 2 of `docs/perf/261222/mutex-convoy.md`. Not merged anywhere.

## Verification
- `model.py`: all invariants and no starvation for up to four threads; each of its three mutations fails.
- The five new tests failed on the old release; `ktest sel=Mutex*.*` is 9 of 9 on the new one.
- `boot_check.py`: dbg and rel pass, host 186 of 186, ktest 147 passed, 26 skipped. `clang-tidy`: nothing on changed lines.
- `handlelookup.bench`, ten boots in turns with the tree without the change: the control has slow rounds in every boot, this has them in one.
- `waitkey.bench`: two or three threads of one CPU pay 3 to 4.5 us more a turn.
- Not measured: hardware, the worst single wait of one thread.

## Deviations from the design
PLAN.md asked for no `slow:` line in ten boots. One of ten had some, and 3 of 21 instrumented boots; their counters show parks in the tens, not thousands (`stage-2-slow-rounds.csv`).

## Found along the way
The claim reserves the mutex for a waiter whose CPU may not be running: `docs/repairs/261222/kernel-sync.md`.

## Not done
No measurement on hardware and none of fairness. `CriticalMutex` and `RwLock` are unchanged.
