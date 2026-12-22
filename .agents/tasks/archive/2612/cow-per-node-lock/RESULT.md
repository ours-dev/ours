# cow-per-node-lock: a mutex per COW node

**Date**: 2026-12-14

## Delivered
A mutex per `VmCowPages` node, `maybe_dead_transition()` and `LifeCycle`, and one lock of each ancestor for a run of lookups. Merged into `baseline/20260824` as `882d89721` (branch `perf/cow-per-node`). Beside it, on the baseline: `sync::RwLock` bounds the wait of both readers and writers (`44cb40ae7`, `884246f5c`).

## Verification
On the branch tip, the tree that landed: `ktest all`, 113 run, at 4 CPUs 95 passed and the known `PmNode.LowZonesKeepAReserve` failed, at 8 CPUs and with `lockdep_enable=true` at 4 and 8 CPUs 96 passed with no lockdep report; `cowclone.bench mixed` and `all`, 10 samples, under lockdep at 4 and 8 CPUs with no report; `boot_check.py` dbg and rel PASS, 186 host tests. Measurements: `docs/perf/261214/cow-lock-granularity.md`, on QEMU; not measured on hardware.

## Deviations from the design
DESIGN.md recommended a reader-writer lock per tree; the user chose a mutex per node from the measurements.

## Found along the way
`sync::RwLock` starved readers behind a writer in a loop, fixed. Open: `docs/repairs/261214/kernel-sync.md`, `docs/repairs/261214/mm.md`.

## Not done
The hidden node as a point of contention and the lock shared by a VMO's slices: `docs/repairs/261214/mm.md`. The concurrent content-checking test came after (`kernel/tests/vmo_cow_stress_test.cpp`, `docs/changes/261214/kernel-tests.md`).
