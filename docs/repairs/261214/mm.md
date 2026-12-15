# mm outstanding repairs

## 1. Every CPU reading the shared pages of one hidden node queues for its mutex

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

## 2. A VMO's slices and mappings share one lock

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

## 3. `PageQueues.FilesPagesByKindAndAgesThem` fails on a two-CPU machine now and then

**Severity**
Low: a test that fails on a machine no check boots.

**Symptom**
`SMP=2 python3 scripts/kshell_run.py --out out/<dir> "ktest all"`: `page_queues_test.cpp:460: before == after is false: with every VMO here gone, every queue holds what it held before`. One of two runs on 2026-12-14; 4 and 8 CPUs passed.

**Cause**
Not diagnosed.

**Change**
Loop the test at `SMP=2` and print which queue differs and by how much.

**Reference**
None.

**Acceptance**
`ktest sel=PageQueues.*` passes fifty runs in a row at `SMP=2`.
