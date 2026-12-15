# mm outstanding repairs

## 1. `PmNode.LowZonesKeepAReserve` fails on the default machine

**Severity**
Medium: a kernel test fails on the machine `verify` boots. Whether the reserve table or the test's expectation is wrong is not known.

**Symptom**
`python3 scripts/kshell_run.py --out out/<dir> "ktest all"` on the dbg image reports `ktest: FAIL PmNode.LowZonesKeepAReserve ../../kernel/tests/pm_node_test.cpp:1620: table_ok is false: each zone keeps 1/256 of the memory above it on its node`; 110 ran, 92 passed, 17 skipped, 1 failed. The boot check passes, since the test commands do not run at boot.

**Cause**
Not diagnosed. Seen on 2026-12-14 at `c7547a82c`, with and without the uncommitted change to `cow_page()`. The check compares every zone's `lowmem_reserve()` with the managed frames above it divided by `PmZone::LOWMEM_RESERVE_RATIO`.

**Change**
Print the zone, the request's highest type, the reserve and the frames above for the first mismatch, then decide which side is wrong.

**Reference**
Linux `setup_per_zone_lowmem_reserve()`.

**Acceptance**
`ktest all` reports `failed=0` on the default machine and on `NUMA=1`.

## 2. Every CPU reading the shared pages of one hidden node queues for its mutex

**Severity**
Medium: performance. Slower than one mutex for the whole tree at 8 CPUs.

**Symptom**
`cowclone.bench`, `smp-clone-shared-fault-64` at 8 CPUs: 2,962,625 ns a 64 pages where one mutex per tree took 2,186,125 and a reader-writer lock per tree 92,250. A read fault beside a cloning CPU takes 417,000 ns where it took 224,000 (`docs/perf/261214/cow-lock-granularity.md`; QEMU numbers).

**Cause**
The hidden node's mutex is exclusive, and a read fault takes it twice: once for its own page and once for the run of pages around it. A contended mutex hands itself to a sleeper, so each turn costs a wake-up.

**Change**
Performance work, to be measured and decided with the user. Candidates: one acquisition a fault; a shared mode for a node's lock, which brings the wake-up cost of `sync::RwLock` to writers.

**Reference**
None.

**Acceptance**
`smp-clone-shared-fault-64` at 8 CPUs is no slower than with one mutex per tree.

## 3. No test runs faults, clones and deaths of one tree together and checks what they read

**Severity**
Medium: the lock order of the per-node locks rests on the argument, on lockdep and on a benchmark that checks no content.

**Symptom**
Latent: nothing seen.

**Cause**
`ktest` runs the snapshot tests on one thread. `cowclone.bench mixed` runs faults beside clone and destroy but does not look at the pages, and builds no chain deeper than one.

**Change**
A test that writes a known pattern, then faults, clones and destroys at random on several CPUs, with chains several nodes deep and siblings that die together, and checks every page it reads; run it with `lockdep_enable=true` too.

**Reference**
None.

**Acceptance**
The test passes at 4 and 8 CPUs with and without lockdep.

## 4. A VMO's slices and mappings share one lock

**Severity**
Low: a possible point of contention, not measured.

**Symptom**
Latent. BootFS is one VMO with a slice for each file and the vDSO is mapped by every process, so their faults meet on one mutex.

**Cause**
A slice views its backing node, and the node's lock covers the pages and the views (`VmCowPages::m_lock`). Splitting the tree per node did not change this.

**Change**
Measure first: N slices of one VMO faulted by N CPUs against N VMOs.

**Reference**
None.

**Acceptance**
The two are measured, and either the difference is shown not to matter or the lock is split.
