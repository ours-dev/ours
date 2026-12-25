# mm outstanding repairs

## 1. The page reclaim test assumes no one else has a reclaimable page

**Severity**
Low, a test's isolation: nothing outside the tests has a reclaimable page during a run today.

**Symptom**
Latent, cannot be triggered today. With a page source in user space at work during the run, `PageReclaim`'s count checks (`nr_reclaimable() == baseline + 4`) and its "evicts the two oldest pages" verdicts could fail.

**Cause**
`nr_reclaimable()` (`kernel/tests/page_reclaim_test.cpp`) sums the reclaimable queues of every node, and `PageQueues::reclaim(2)` takes the node's oldest pages whoever owns them. The same shape failed `PageQueues.FilesPagesByKindAndAgesThem` (`docs/changes/261224/mm.md`), where the shared queue was the pinned one.

**Change**
Ask about the test's own pages, as `page_queues_test.cpp` now does. The eviction order checks need the node's reclaimable queues to themselves, which no interface gives today; decide that when a second source of reclaimable pages appears.

**Reference**
None, this project's own test.

**Acceptance**
`./ours ktest --out <dir> 'ktest sel=PageReclaim.*'` passes while another page source holds supplied pages.
