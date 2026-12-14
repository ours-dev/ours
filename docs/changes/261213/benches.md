# benches changes

## cowclone.bench measures the best a per-node lock could do: one private tree per CPU (2026-12-13)

**Files**
- `benches/kernel/mm/cow_clone_bench.cpp` — `bench_smp_shared_fault()` becomes `bench_smp_fault()` with a `TreeSharing` parameter; a new case `smp-private-tree-fault-64` runs the same fault round with an origin and a hidden node per CPU
- `docs/perf/261207/cow-per-node-lock/baseline-rerun-1.csv` and `baseline-rerun-2.csv` — 25 samples of every case, twice, with the new case, on the unmodified lock
- `docs/perf/261207/cow-per-node-lock.md` — the performance report, started with the baseline and this ceiling

**Symptom**
None that can be observed. A decision is missing: `smp-clone-shared-fault-64` runs four CPUs over one COW tree and is slow, but the benchmark cannot say how much of that is the tree's one mutex and how much is four CPUs contending for anything else (the frame allocator, TLB shootdowns, the hidden node's pages).

**Cause**
The step that replaces `VmCowPages::HierarchyState` with one lock per node is a large change to a delicate structure (`.agents/tasks/cow-per-node-lock/PLAN.md`, step 3). Its gain is bounded by what the workload costs when no two CPUs share a tree, and nothing measured that. Without it the 3.9x slowdown in `baseline.csv` reads as the gain on offer, which it is not: a per-node lock still has the four leaves meet at their shared hidden node.

**Change**
The SMP fault case is parameterised by how its workers share trees.

Before:

```cpp
auto bench_smp_shared_fault(usize const samples, bool const csv) -> Status
// one origin, one anchor; every worker clones origin
```

After:

```cpp
enum class TreeSharing : u8 { Shared, PerWorker };
auto bench_smp_fault(usize const samples, bool const csv, TreeSharing const sharing) -> Status
// Shared: one origin and anchor. PerWorker: one of each per worker.
// Worker i clones origins[i % num_trees].
```

With `PerWorker` every worker has its own origin, its own permanent sibling clone (which keeps the pages in a hidden node, as the shared case does) and so its own tree mutex, its own hidden node and its own pages. Nothing is shared but the machine: the frame allocator, the TLB shootdown IPIs and the page queues. What this case costs is the floor under any lock redesign.

Rejected: a per-node lock first, measured afterwards. It is the larger change, and if the floor sat near the shared case's median it would not have been worth making.

**Reference**
None, this project's own benchmark coverage for `VmCowPages` hierarchy locking.

**Verification**
- `python3 scripts/format_cpp.py --check benches/kernel/mm/cow_clone_bench.cpp`: clean.
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/cleanup --header-filter='^$' benches/kernel/mm/cow_clone_bench.cpp`: no diagnostics.
- `python3 scripts/kshell_run.py --out out/cleanup "log verb=level level=info" "cowclone.bench csv samples=25"` on the dbg.1 image, QEMU tcg, 4 CPUs: `cowclone.bench: ok`. The statistics are in `docs/perf/261207/cow-per-node-lock.md`: the private-tree case has a median of 144,500 ns and 142,250 ns in two runs, the shared case 472,000 ns and 459,250 ns. The same unmodified code gave 1,606,000 ns for the shared case on 2026-12-07, so `baseline.csv` does not reproduce and a stage has to be compared with a baseline taken in its own session.

**Deliberately not done**
The ceiling was not measured on hardware: QEMU's TLB and its vCPU scheduling are not a real machine's, and the report marks it so. The other SMP cases (`smp-clone-private-read-256`, `smp-clone-lifecycle`) got no private-tree variant: they are not the case the per-node lock is for.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does a case in which no two CPUs share a tree give a floor for any per-node lock, and what does it leave out?
- The SMP cases report the round's wall time divided by the number of CPUs. What number would four CPUs doing no more than one CPU's work give, in terms of the single-CPU case?
- Why does each tree in the private case keep its own permanent sibling clone?
