# benches-sched changes

## waitkey.bench measures the most frequent, the best and the worst case of the wait queue's key, not only a favourable one (2026-12-21)

**Files**
- `benches/kernel/sched/waitkey_bench.cpp` — three kinds of case and the key's own work
- `docs/perf/261218/wait-queue-key.md` and `docs/perf/261218/wait-queue-key/` — the report rewritten around the three scenarios, its samples replaced, `scenario-basis.csv` added

**Symptom**
The report gave one number, a speedup of 188 to 347 times, from `k` of 2 and 4 threads ahead and `c` of 10 ms. Both values were the author's choice and both favoured the key, so the number said nothing about how often the gain happens or what the key costs when it does not.

**Cause**
The bench had only the case the key was made for, and no measurement said which `k` and `c` the kernel produces.

**Change**
The `k` and `c` of the scenarios came first from a temporary instrumentation of the wait queues (not committed; counts in `scenario-basis.csv`): at boot every park finds no other waiter. The bench now has, with `k` waiters and a section of `c`: `typical` (2 and 3 threads hand one `Mutex` to each other; the metric is the time of a hand-off beyond the section), `best` (`k` of 4 and 16 by `c` of 100 us, 1 ms and 10 ms, and a control), `worst` (a light waiter that 16 heavy waiters arrive after) and `key-cost` (the clock read and the division the key adds to a park, in a loop). `best` and `worst` also count the threads that took the gate first, so the order of the queue is read apart from the time it costs.

**Reference**
None, this project's own measurement.

**Verification**
- `waitkey.bench csv rounds=11` ran on the trees before and after the key, three boots each, under round-robin and Fair, 330 rows a boot.
- The `typical` cases' queue depth was checked against the instrumentation: each iteration parks, with `k` as named.
- `boot_check` and clang-tidy: see the commit.

**Deliberately not done**
- **No case with an arrival gap past the key's window**, and none with a chain of two queues.
- **The 170 us hand-off at `k` = 0** against 21 us at `k` = 1 is not explained; it is the same in both trees, so it does not enter the comparison.

**How it was found**
The user rejected the first report because `k` and `c` were not stated as a choice and could have been picked to favour the key.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why is `threads before` in the bench when `h after release` already shows the order?
- Why does the `typical` case put a `yield` inside the section?
- Why does the key cost something in the `typical` case and save nothing?
