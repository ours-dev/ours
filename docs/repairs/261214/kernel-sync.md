# kernel-sync outstanding repairs

## 1. Readers that come back fast enough can keep a woken RwLock writer out

**Severity**
Medium: a writer could wait without bound, and it takes readers that overlap without a break.

**Symptom**
Latent, found by reading the code and not reproduced.

**Cause**
The last reader's release wakes one writer and, when it was the only one, clears `WRITER_WAITING`. Until that writer runs, new readers take the fast path, and it parks again.

**Change**
Keep `WRITER_WAITING` set until the woken writer has the lock. Measure the cost first: giving writers the lock outright made a stress run 5 to 25 times slower (`docs/changes/261214/kernel-sync.md`).

**Reference**
Linux `rwsem` hands a writer the lock once it has waited too long (`RWSEM_FLAG_HANDOFF`).

**Acceptance**
A test with readers in a loop and one writer, in which the writer's acquire returns within a few of the readers' holds.
