# mm changes

## The page queue test asks about its own pages, not the node's counts (2026-12-24)

**Files**
- `kernel/tests/page_queues_test.cpp` — the before/after comparison of node 0's queue counts is replaced by a per-check question about the pages that check saw filed

**Symptom**
`PageQueues.FilesPagesByKindAndAgesThem` failed once in the whole suite under `SMP=2 MEM=128` on `before == after`, then passed ten times alone and once more in the suite.

**Cause**
The test compared every queue's count on node 0 at its start and end, about 6 s apart (it sleeps a whole aging period). A queue is its node's, not the test's: every kernel stack and `vmalloc` area is a pinned VMO whose pages sit on it (`kernel/mm/stack.cpp`, `kernel/lib/heap/src/vmalloc.cpp`), and user space's anonymous pages do too. Any of those made or destroyed by another thread in the window changes the count. A detached thread exiting moves `Pinned` by its stack's four pages.

That this mechanism fails the test is shown. That it was what failed the one observed run is not: the run's `pagequeues: pinned ... ->` line was not kept, and two dozen whole-suite runs of the unchanged test did not reproduce it.

**Change**

```cpp
// before
auto const before = counts();
/* every check */
EXPECT_TRUE(before == counts(), ...);
// after, once for each check that makes a VMO
FiledPages filings;
check(filings);                       // its VMOs are gone when it returns
EXPECT_EQ(usize{0}, filings.still_queued(), ...);
```

A page counts as still queued when its frame names the same owner, index and kind as when the check saw it. The question is asked after each check and not once at the end: a later VMO readily gets the freed COW node's address and the same frame, and one question at the end reported such pages as left behind.

Rejected: leaving `Pinned` out of the comparison (user space's pages move the other counts the same way); waiting until the counts settle (a timing workaround that also hides a real leak); a per-owner count in `PageQueues` (production interface for one test).

The new check is narrower in one way: it sees the pages the checks looked up, not a page nobody looked at.

**Reference**
None, this project's own test.

**Verification**
With a detached thread that exits during the test (added for the measurement, then removed): the old assertion failed (`pinned 94 -> 90`), the new one passes. With the VMO of `check_pinned`, then of `check_reclaimable`, kept alive on purpose: the new one fails.

**Deliberately not done**
`page_reclaim_test.cpp` counts reclaimable pages across nodes too (`docs/repairs/261224/mm.md`).

**How it was found**
Logged the counts after every step (constant in a passing run: pinned 90, anonymous 8), then started a detached thread that sleeps 2 s and exits, which failed the test every time.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Which pages sit on a node's `Pinned` queue that no test made?
2. Why did the test pass nearly every time all the same?
3. Why ask after each check rather than once at the end?
