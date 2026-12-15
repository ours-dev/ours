# kernel-sync outstanding repairs

## 1. A woken RwLock writer can be overtaken by other writers

**Severity**
Medium: a writer could wait without bound, and it takes another writer that takes the lock again and again.

**Symptom**
Latent, found by reading the code and not reproduced.

**Cause**
A release wakes one writer without giving it the lock. A writer that asks while nobody holds the lock takes it in the slow path, ahead of the one on its way.

**Change**
Give a writer that has been overtaken the lock at the next release. Measure the cost first: giving every woken writer the lock made the stress test 5 to 25 times slower (`docs/changes/261214/kernel-sync.md`).

**Reference**
Linux `rwsem` hands a writer the lock once it has waited too long (`RWSEM_FLAG_HANDOFF`).

**Acceptance**
A test with one writer in a loop and another beside it, in which the second's acquire returns within a few of the first's holds.
