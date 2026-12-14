# benches-mm changes

## cowclone.bench times page faults while one CPU clones and destroys (2026-12-14)

**Files**
- `benches/kernel/mm/cow_clone_bench.cpp` — `cowclone.bench mixed`: four cases, one sample for each fault and for each clone and destroy pair
- `scripts/perf_stats.py`, `docs/perf/TEMPLATE.md` — a p99 column

**Symptom**
Latent: the two lock designs for the COW tree were compared only on loads in which every CPU does the same thing, so neither a writer stalling readers nor a lock held up an ancestor chain could show.

**Cause**
The bench was written to find how far the single tree mutex was from the best possible, not to compare designs: no case mixed faults with clone and destroy, and it recorded one time for a whole round, so a single stalled fault could not be seen.

**Change**
One CPU makes and destroys a clone of a branch without a pause; every other CPU times each fault on its own clone. A fault is either a write to a page the clone already copied, or a read of a page in the hidden node above. The churned branch is in the faulting CPUs' tree (`-same`) or in another (`-other`): the control, which does the same work for the machine and shares no lock, so the difference between the two is the lock's. The branch holds one page and keeps no clone, so every pair makes a hidden node and merges it back.

**Reference**
None, this project's own design.

**Verification**
`boot_check.py`: dbg PASS (46 passed, 5 skipped), rel PASS (44 passed, 8 skipped, 7/7 required), host tests 186 passed. `cowclone.bench mixed` runs to completion on the baseline with 4 CPUs.

**Deliberately not done**
Deep chains, the death of a node with many pages, and a randomised stress of fault, clone and death.

**How it was found**
The user asked whether the measurements covered the weak side of each lock.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why is the control a churn in another tree and not no churn at all?
- Why does the churned branch keep no clone of its own?
- What would a round's total time have hidden that one sample a fault shows?
