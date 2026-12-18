# benches-sched changes

## Stage 2 of the priority-inversion report: the Mutex lends its waiters' weight to its holder, measured (2026-12-17)

**Files**
- `docs/perf/261215/priority-inversion.md` — the new Stage 2 section and Conclusion, and the Status, which is now Optimizing
- `docs/perf/261215/priority-inversion/stage-2-before-rr.csv`, `stage-2-rr.csv`, `stage-2-before-fair.csv`, `stage-2-fair.csv` — the raw samples: 30 of each case and metric in each build
- `benches/kernel/sched/inversion_bench.cpp` — comments only
- `docs/repairs/260915/sync-mutex.md` — deleted, its one item fixed by the Mutex's priority inheritance (`docs/changes/261216/kernel-sync.md`)
- `docs/repairs/261216/kernel-task-sched.md` — item 5, the slice-sized handoff the samples found under Fair

**Symptom**
The Mutex gave its holder no priority inheritance (`docs/perf/261215/priority-inversion.md`, Baseline), and then did (`docs/changes/261216/kernel-sync.md`), with nothing to say what that was worth in numbers.

**Cause**
The previous stage's comments in the bench describe a Mutex that inherits nothing: the `boosted` cases as the most inheritance could win back, the `boost-mid` cases as inheritance done by hand. In a build where the Mutex inherits, every case with a medium thread has a raised holder, so those descriptions are wrong, and the `boost-mid` cases cannot tell whether a weight changed under a running thread reaches its CPU's run queue.

**Change**
The report's Stage 2 measures the tree before the Mutex took part (`6bec6471a`) and after (`7dd0e9a2b`) in the same boots: four builds, three boots each, taking turns, so that the host's load is in both. The comments say what each case is under each kind of Mutex, without a before and an after in them.

**Reference**
None, this project's own measurement; the method is that of the baseline and of Stage 1.

**Verification**
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi` booted dbg (48 passed, 5 skipped) and rel (46 passed, 8 skipped), with 186 host tests and 137 ktests passed, none failed. `--out out/pi-fair --no-tests` booted both images. clang-tidy reports nothing in the bench.
- Every number in the report's prose was recomputed from the samples by two read-only reviews, which found fifteen problems in the first draft and ten smaller ones in its corrections. All are corrected in the report.
- The gain: under Fair `l stretch` falls from 5.72 and 11.3 in the control to 1.23 and 1.54 (4.65 and 7.33 times), and `h wait` from 1657 and 3264 ms to 379 and 505 ms. Under round-robin nothing moved, within noise. A slice-sized `h handoff` appears in two thirds of the `boosted` cases under Fair, which the report does not explain.

**Deliberately not done**
- **No change to the code.** The 65 ms handoff under Fair, and the tail of the after build, are recorded and to be measured before anything is changed (CLAUDE.md, performance work); the first is item 5 of `docs/repairs/261216/kernel-task-sched.md`.
- **No re-measurement of the commits between.** The control and the after build are two points, not each commit's step.

**How it was found**
By running the bench on both builds, three boots each, and reading `perf_stats.py --compare`. The handoff is in the count of `h handoff` over 10 ms per case and per boot.

**The user's prediction**
None: the user has paused predictions. What the weights give was worked out in the report and compared with the result.

**Three questions you should be able to answer**
- Why is `l stretch` the figure to compare across the baseline, stage 1 and stage 2, where the milliseconds are not?
- Why does a `boost-mid` holder in a build where the Mutex inherits say nothing about reweighting, and which build's `boost-mid` is the raise by hand?
- What is `h handoff`, and why is a handoff of 65 ms under Fair not the Mutex's inheritance working but is something that began with it?
