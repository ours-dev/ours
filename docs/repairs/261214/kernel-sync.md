# kernel-sync outstanding repairs

## 1. Readers that come back fast enough keep a woken RwLock writer out

**Severity**
High: a writer can wait without bound. Since `44cb40ae7` a loop of readers and one writer reaches it.

**Symptom**
With the tree lock of `perf/cow-rwlock`, a CPU cloning beside 7 faulting CPUs finished 12 or 13 clones in a window where it had finished 141 to 175, and a clone took 4.8 ms at the median where it had taken 0.19 ms (`docs/perf/261214/cow-lock-granularity.md`, stage 3).

**Cause**
The last reader's release wakes one writer and, when it was the only one, clears `WRITER_WAITING`. Until that writer runs, new readers take the fast path, and it parks again. Before readers were given the lock the writer of such a loop never parked, so it did not show.

**Change**
The user's decision between three: keep `WRITER_WAITING` set until the woken writer has the lock (measured, `rwlock-keep-waiting.patch`: nobody starves, and every turn under contention costs a wake-up on both sides); revert `44cb40ae7`, which starves readers instead; or leave it.

**Reference**
Linux `rwsem` hands a writer the lock once it has waited too long (`RWSEM_FLAG_HANDOFF`).

**Acceptance**
A test with readers in a loop and one writer, in which the writer's acquire returns within a few of the readers' holds.
