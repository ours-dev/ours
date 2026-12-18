# benches-sched changes

## waitkey.bench measures how much sooner a lock's holder is woken when the wait queue's key follows its weight (2026-12-18)

**Files**
- `benches/kernel/sched/waitkey_bench.cpp` — the `waitkey.bench` console command
- `benches/kernel/sched/BUILD.gn`, `benches/kernel/BUILD.gn` — the `waitkey-bench` target, linked through `//benches/kernel:commands`
- `docs/perf/261218/wait-queue-key.md` and `docs/perf/261218/wait-queue-key/` — the report that uses it, with its samples beside it

**Symptom**
Latent, cannot be triggered today. The wait queue's key was changed so that a waiter that holds a lock a heavy thread waits for is woken ahead of the waiters that came before it (`docs/changes/261218/kernel-sync.md`), on the argument that each waiter passed over costs the holder one critical section. Nothing measured it.

**Cause**
`inversion.bench` measures a holder that waits for the CPU, with medium threads in the way. The cost here is a holder that waits for a lock behind other waiters, with nothing else on the CPU, and no case of it made the order of a wait queue visible in a time.

**Change**
`waitkey.bench` builds the case: a gate lock held by one thread, `k` threads ahead of the holder in its queue, the holder taking another lock first and then waiting for the gate, and a high thread waiting for that other lock. It lets the gate go and notes the time until the high thread has the lock (`h after release`), and from the high thread's own ask (`h wait`). The cases are none, two and four ahead, each holding the gate for 10 ms by the clock. The harness follows `inversion.bench`: the controller on one CPU, every other thread on another, a warm-up round, `csv` for the raw samples, `rounds=N`.

**Reference**
None, this project's own measurement; the method is `inversion.bench`'s.

**Verification**
- Build: `out/pi` builds with no warning; clang-tidy reports nothing in the bench.
- `waitkey.bench csv rounds=11` ran on both trees under both disciplines, three boots each, and printed 60 rows a boot (`docs/perf/261218/wait-queue-key.md`).
- `boot_check`: see the commit.

**Deliberately not done**
- **No case with a changed arrival gap**, which would show where a heavier waiter stops passing an earlier one and so whether the key's period is right.
- **No longer chain**: one queue between the high thread and the gate thread.

**How it was found**
By the argument of the key's design: what the key buys is what a waiter ahead costs, so the bench makes waiters ahead and times the hand-off.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why is the holder let go of the lock before the gate in `holder_routine()`?
- Why is `h after release` the metric that shows the key, and `h wait` is not?
- Why is the control, no thread ahead, in the bench?
