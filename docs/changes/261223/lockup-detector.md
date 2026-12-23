# lockup-detector changes

## A CPU coming back online is a heartbeat (2026-12-23)

**Files**
- `kernel/lib/lockup_detector/src/checker.cpp` — `beat()`, called by the heartbeat timer and by `on_cpu_online()`; `heartbeat()`.
- `kernel/lib/lockup_detector/include/lockup_detector/lockup_detector.hpp` — declares `heartbeat()`, a read of one CPU's count, for the test.
- `kernel/lib/lockup_detector/include/lockup_detector/heartbeat_note.hpp` — comments only.
- `kernel/lib/lockup_detector/test/heartbeat_note_test.cpp` — `ChecksOfDifferentStaysOnlineDoNotAddUp`.
- `kernel/tests/hotplug_test.cpp`, `kernel/tests/BUILD.gn` — `Hotplug.ComingBackIsAHeartbeat`.
- `kernel/lib/lockup_detector/README.md` — states the rule.

**Symptom**
`ktest sel=Hotplug.TakesACpu*` run again and again in one boot panicked on its 11th run with `lockup: cpu3 had no heartbeat for 10 s`, while CPU 3 was idle with interrupts on.

**Cause**
The detector asks "has this CPU's heartbeat moved since I last looked?", and took "no" to mean "no timer interrupt has run". That holds only for a CPU that has been online throughout. Coming back armed the first beat a whole second later, so a CPU that left within the second never beat: CPU 3 was online 50 times after its first departure, 0.85 s at most, and stayed at 3 beats. Each checking CPU looks once a second, met it online now and then, and counted one more check without a beat. Nothing in between started the count over, because being offline is not something a check sees: it skips the CPU. Ten such meetings, spread over 33 s, read as ten seconds of silence.

**Change**
Running the online hook proves that the CPU runs, so it counts as a beat:

```cpp
// before
if (THRESHOLD.load(std::memory_order_relaxed) != 0) {
    arm_this_cpu();
}
// after
if (THRESHOLD.load(std::memory_order_relaxed) != 0) {
    beat();
    arm_this_cpu();
}
```

The hook runs before the CPU enters the online mask, so a check that finds the CPU online also finds the beat. The count still has one writer, its own CPU with interrupts off, and no lock. The price: a CPU's beats in `lockup status` and in a report include its returns, so they are no longer only seconds.

Rejected:
- A count of returns per CPU, which each note compares and starts over on. The beats stay pure, for one more per-CPU atomic, a field in every note, and two values to read at each check.
- Starting a note over when a check finds its CPU offline. A check comes once a second and misses a CPU that is away for less.

**Reference**
None, this project's own design.

**Verification**
- Before the fix: `Hotplug.ComingBackIsAHeartbeat` failed 3 of 3 checks; the 12-run boot panicked in run 11.
- After: 12 runs in one boot pass, and `lockup verb=status` then shows CPU 3 at most 0 checks in a row without a beat, on every checking CPU.
- `lockup verb=spin cpu=1` is reported after 10 s, and so is `lockup verb=spin cpu=3` after CPU 3 has been offline and back.
- `./ours test`: dbg and rel pass, 203 host tests, `ktest sel=all` 176 passed, 0 failed, 40 skipped (on `ad55cffc0`).

**Deliberately not done**
The heartbeat timer's first beat stays a whole second after the return: with the return itself a beat, an earlier one would add nothing.

**How it was found**
While looking into a thread that ran about 1 s late in the same test. The report's own lines gave it away: CPU 3 `interrupts on`, in its idle thread, with 3 beats against the others' 36. Its `is online` and `is offline` lines in the log gave the length of each stay.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does a check that skips offline CPUs not notice that one has been away?
2. Why can a CPU stuck with interrupts off never get the new beat?
3. What makes a check that finds the CPU online also see the beat it made on the way in?
