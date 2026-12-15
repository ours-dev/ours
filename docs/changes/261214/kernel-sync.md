# kernel-sync changes

## A writer that releases an RwLock gives it to the readers that wait (2026-12-14)

**Files**
- `kernel/kernel/sync/rwlock.cpp`, `kernel/include/ours/sync/rwlock.hpp` — `release()` keeps the writer bit until the waiters are served and trades it for the readers' count; a woken reader holds the lock
- `kernel/tests/rwlock_stress.cpp` — `RwLockStress.AWriterInALoopDoesNotStarveAReader`

**Symptom**
A reader waited milliseconds behind a writer that took the lock again and again. With the tree lock of `perf/cow-rwlock`, the p99 of a fault under a writer was 9.6 ms; in the new test 117 to 133 of 200 shared acquisitions sat through more than 4 of the writer's holds.

**Cause**
`release()` cleared the writer bit and then woke the readers. A wake is not a grant: the lock was free while they got onto a CPU, the writer was on one already, and its next `acquire()` won the fast path, so the readers parked again. `WRITER_WAITING` kept readers from starving writers, and nothing kept a writer from starving readers, although the class called itself writer-fair.

**Change**
Before, in `release()`:

```cpp
auto const prev = m_state.fetch_and(~WRITER_ACTIVE, std::memory_order_release);
if ((prev & HAS_WAITERS) != 0) {
    release_wake_slowpath();
}
```

After, the writer bit stays until `m_slow_lock` is held, and one store takes it off and puts the readers on:

```cpp
auto const readers = take_readers();
if (readers == 0) {
    take_writer();
}
m_state.store(readers | waiter_bits_locked(), std::memory_order_release);
```

A plain store is enough because nobody else can change `m_state` then: a writer takes the lock only from zero or under `m_slow_lock`, and the writer bit keeps readers out. A reader that returns from its park holds the lock and does not look at `m_state`. A writer is still only woken.

Rejected: giving the lock to a woken writer as well, so that neither side can be starved. It was built and measured (`rwlock-full-handoff.patch` and `rwlock-wake-policy.csv` in `docs/perf/261214/cow-lock-granularity/`), two runs each on 4 CPUs:

| load | before | readers only | readers and writers |
|---|---|---|---|
| 2 readers and 2 writers, 8000 turns each | 187 ms | 211 to 233 ms | 971 to 1688 ms |
| faults against `protect()` on one aspace | 12.8 ms | 11.3 ms | 315 to 336 ms |

With both sides given the lock, every turn waits for a thread to wake while the lock is held by it, and two sides in a loop alternate strictly. A phase-fair ticket lock was not tried: it replaces the whole lock.

**Reference**
Zircon `BrwLock<PI>::ReleaseWakeup()` counts the woken readers, or the writer, into the state before it wakes them; this follows it for readers only. Linux `rwsem_mark_wake()` grants the read lock to the readers it wakes, and hands a writer the lock only once it has waited too long.

**Verification**
`ktest all`: at 8 CPUs, twice, 95 passed and 0 failed; at 4 CPUs, twice, 94 passed and 1 failed, the known `PmNode.LowZonesKeepAReserve`. `boot_check.py`: dbg PASS, rel PASS, 186 host tests passed. The new test failed before the change.

**Deliberately not done**
A woken writer still has to win the lock (`docs/repairs/261214/kernel-sync.md`). No priority inheritance: a reader that was given the lock and has not run holds up the next writer.

**How it was found**
`cowclone.bench mixed` on `perf/cow-rwlock`, then a counter in the slow path that saw one acquisition park 501 times.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why can `release()` use a plain store to trade the writer bit for the readers' count?
- Why does `release_shared()` not have to give readers anything?
- Why did giving writers the lock as well make the faults so much slower?
