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

## A writer woken from an RwLock keeps new readers out until it has the lock (2026-12-14)

**Files**
- `kernel/kernel/sync/rwlock.cpp` — `release_wake_slowpath()` leaves `WRITER_WAITING` set when it wakes a writer
- `kernel/include/ours/sync/rwlock.hpp` — the class comment
- `kernel/tests/rwlock_stress.cpp` — `RwLockStress.AReaderInALoopDoesNotStarveAWriter`

**Symptom**
The hand-off above moved starvation from readers to writers. With the tree lock of `perf/cow-rwlock`, a CPU cloning beside 7 faulting CPUs finished 12 or 13 clones in a window where it had finished 141 to 175, and in the new test 122 of 200 exclusive acquisitions sat through more than 4 reader holds.

**Cause**
The last reader's release woke the writer and, when it was the only one, cleared `WRITER_WAITING`. A wake is not a grant, so the lock was free and open to readers while the writer got onto a CPU. A reader in a loop was on one already, took the lock again, and the writer parked again. It did not show before readers were given the lock, because the writer of such a loop never had to park.

**Change**
Before, in the branch for the last reader's release:

```cpp
take_writer();
...
m_state.fetch_and(~(HAS_WAITERS | WRITER_WAITING) | waiter_bits_locked(),
                  std::memory_order_release);
```

After, the two bits stay while the woken writer is on its way, and the same holds where a writer's release wakes another writer:

```cpp
if (!writer_woken) {
    m_state.fetch_and(~(HAS_WAITERS | WRITER_WAITING) | waiter_bits_locked(),
                      std::memory_order_release);
}
```

The bits are recomputed from the queues by whoever takes the lock next in the slow path, which the woken writer must do: the fast path wants a state of zero.

The price is paid only under contention: every turn between a writer and looping readers now costs a wake-up on both sides. The lock stress test takes 554 to 643 ms where it took 211 to 233, and with the tree lock a fault beside a writer takes 198,000 to 212,000 ns at 8 CPUs where it took 145,000 (`docs/perf/261214/cow-lock-granularity.md`).

**Reference**
Linux `rwsem` hands a writer the lock once it has waited too long (`RWSEM_FLAG_HANDOFF`); here readers are held off from the writer's first wake-up, and no hand-off is made.

**Verification**
`ktest all`: at 4 CPUs, twice, 95 passed and 1 failed, the known `PmNode.LowZonesKeepAReserve`; at 8 CPUs, twice, 96 passed; with `lockdep_enable=true` at 4 and 8 CPUs, 96 passed and no lockdep report. `boot_check.py`: dbg PASS, rel PASS, 186 host tests passed. The new test failed before the change.

**Deliberately not done**
Writers are not fair among themselves: one can overtake a woken one (`docs/repairs/261214/kernel-sync.md`). No spinning before parking, which is where the wake-ups could be saved.

**How it was found**
Measuring the previous fix on `cowclone.bench mixed`: the `n` of `ns/pair` fell from over a thousand to about 15.

**The user's prediction**
None. The user chose this over reverting the hand-off.

**Three questions you should be able to answer**
- Why is one reader in a loop enough to keep a woken writer out?
- Who clears `WRITER_WAITING` now, and why can it not stay set for good?
- Why did the stress test get slower when no hold got longer?
