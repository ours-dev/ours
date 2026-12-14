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

## The hidden node's share of a copy-on-write fault, measured with a probe kept as a patch (2026-12-13)

**Files**
- `docs/perf/261207/cow-per-node-lock/h-section-probe.patch` — a temporary probe in `VmCowPages::find_content()`, `VmCowPages::cow_page()` and `cowclone.bench`, not applied to the tree
- `docs/perf/261207/cow-per-node-lock/h-section-probe-1.csv`, `h-section-probe-2.csv` — 25 samples of every case, twice, with the probe applied
- `docs/perf/261207/cow-per-node-lock.md` — the section "How much of a fault is done under the hidden node's lock" and the ceiling it gives

**Symptom**
None that can be observed. The ceiling of 3.2 times for a per-node lock assumed that four CPUs meeting at the hidden node cost nothing, and the benchmark could not say what a hold of that lock would cost.

**Cause**
A per-node lock moves the work of a fault under two locks: the leaf's, and the hidden node's for whatever the fault reads or changes there. Four leaves of one origin share the hidden node, so the time under its lock is the part that stays serial. How long that is depends on what the code puts under it, and the code as written puts all of `cow_page()` there, because it runs under the one tree lock.

**Change**
None to the kernel. The probe, applied with `git apply`, adds a per-CPU cache-line-padded set of counters (`cow_probe.hpp`) and three timed regions: the walk up in `find_content()`, the copy and share-count update in `cow_page()`, and all of `cow_page()`. The benchmark prints each as a per-round row `<case>/probe`.

Rejected: timing with `SteadyClock::now()`. Its step is 1 us and a read costs about 1 us under QEMU, more than the regions timed (a scope read 935 to 1,024 ns of itself), so the first run's numbers were thrown away. The probe uses `rdtsc`, calibrated against `SteadyClock` over 100 ms (999 ticks per us), and a scope reads 23 to 26 ns of itself.

**Reference**
None, this project's own measurement.

**Verification**
- The probe applies to the tree at `a20aca1f1` (`git apply --check`) and was removed after the runs: `git status` is clean apart from the new files under `docs/`.
- `python3 scripts/kshell_run.py --out out/cleanup "log verb=level level=info" "cowclone.bench csv samples=25"` twice, probe applied, dbg.1 image, QEMU tcg, 4 CPUs.
- Result, from `docs/perf/261207/cow-per-node-lock.md`: the copy and the share count are 31.6 to 32.1% of a one-CPU round, all of `cow_page()` is 65.8 to 66.0%, the walk up is under 1%.

**Deliberately not done**
The memcpy was not timed apart from the share-count drop, and its speed on hardware was not measured: QEMU's `memcpy` runs at about 1.9 GB/s, so the share of the copy is a QEMU number. No kernel change was made on the strength of it. The probe was run on one kernel and one machine shape.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why is the metric of an `smp-*` case at least the time one CPU spends under the hidden node's lock, and not four times it?
- Which parts of `cow_page()` need the hidden node's lock, and which only the leaf's?
- Why was the first probe's data unusable, although each region it timed was real?
