# cow-per-node-lock: replace HierarchyState with per-node VmCowPages locking

**Date**: 2026-12-07
**Status**: Accepted

## Request

Address the review comment on `kernel/mm/include/ours/mm/vm_cow_pages.hpp:426-427` (`这个层级状态有优化空间吗？怎么配合lockdep？`) via Option B (approved 2026-12-07): measure 4-CPU shared-COW-tree lock contention first, complete the `system/lib/lockdep` cutover (`.agents/tasks/lockdep-cutover/PLAN.md`), replace `VmCowPages::HierarchyState` with Zircon-style per-node `lockdep::Lock<sync::Mutex>` (`ValidationOptions::Nestable`) and bottom-up `lock_order_` validation, and report the measured SMP speedup in `docs/perf/261207/cow-per-node-lock.md`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| `VmCowPages` hierarchy locking and `lockdep` integration strategy | (A) Per-node `VmCowPages` mutex first, `lockdep` cutover later; (B) Full `system/lib/lockdep` cutover (`interface.md`, no raw-lock `Guard`) first, then Zircon-style per-node `VmCowPages` locking with `ValidationOptions::Nestable` and `lock_order_` | Option B | None | Option B (2026-12-07) |

## Steps

1. **Extend `cowclone.bench` with 4-CPU shared-tree contention benchmarks & collect baseline**:
   - Add `PinnedWorkerTeam` (`1` pinned leader + `N - 1` pinned persistent worker threads, zero CPU oversubscription) and six single-CPU / 4-CPU shared-tree cases to `benches/kernel/mm/cow_clone_bench.cpp`: `single-clone-private-read-256`, `smp-clone-private-read-256`, `single-clone-shared-fault-64`, `smp-clone-shared-fault-64`, `single-clone-lifecycle`, and `smp-clone-lifecycle`.
   - Verify with `format_cpp.py`, `clang-tidy`, `lint_docs.py`, and `boot_check.py`, collect `docs/perf/261207/cow-per-node-lock/baseline.csv` (`25` samples), and commit.
2. **Execute `lockdep-cutover` Steps 1–2**:
   - Tracked in `.agents/tasks/lockdep-cutover/PLAN.md`.
3. **Replace `VmCowPages::HierarchyState` with per-node `VmCowPages` locking**:
   - Embed per-node `lockdep::Lock<sync::Mutex>` (`ValidationOptions::Nestable`) in `VmCowPages` with bottom-up non-contiguous `m_lock_order` (`LOCK_ORDER_DELTA = 3`, `LOCK_ORDER_FIRST_ANON = UINT64_MAX / 2`, `LOCK_ORDER_ROOT = UINT64_MAX - 3`, compiled only when `lockdep` is enabled).
   - Introduce `LockedPtr` / `LockedRefPtr` (using `Guard::take() -> Adoptable` and `TA_ASSERT`), hand-over-hand `LockedParentWalker` for ancestor lookups/COW copies/share-count walks, and `maybe_dead_transition()` + deferred parent teardown for safe sibling lock re-acquisition during 2-child hidden-node merge.
   - Verify `boot_check.py` (including `lockdep_enable=true`), `VmoSnapshot.*`, `PageReclaim.*`, and `PageQueues.*`, collect `docs/perf/261207/cow-per-node-lock/stage-1.csv`, write `docs/perf/261207/cow-per-node-lock.md` and `RESULT.md`, and commit.

## Files

- `.agents/tasks/cow-per-node-lock/PLAN.md` — benchmark and per-node `VmCowPages` locking plan
- `.agents/tasks/cow-per-node-lock/RESULT.md` — delivery summary and measured SMP scaling gains
- `benches/kernel/mm/cow_clone_bench.cpp` — single-CPU and 4-CPU shared-COW-tree contention benchmarks
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — remove `HierarchyState`, add per-node `Nestable` lock, `LockedPtr`, `LockedParentWalker`, and `LifeCycle`
- `kernel/mm/vm_cow_pages.cpp` — hand-over-hand ancestor walks, `create_clone` gap lock orders, and `maybe_dead_transition()`
- `kernel/mm/include/ours/mm/vm_object.hpp` — virtual `lock()` capability routing
- `kernel/mm/include/ours/mm/vm_object_paged.hpp` — `lock()` forwarding to `m_cow_pages->lock()`
- `docs/changes/261207/benches.md` — change record for `cowclone.bench` SMP contention cases
- `docs/changes/261207/mm.md` — change record for per-node `VmCowPages` locking
- `docs/perf/261207/cow-per-node-lock.md` — performance report and raw CSV samples

## Test plan

- `prebuilt/clang/llvm-23/bin/clang-tidy` on all touched C++ headers and sources: `0` diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS` (both `lockdep_enable=false` and `lockdep_enable=true`).
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "cowclone.bench csv samples=25" "ktest sel=VmoSnapshot.*" "ktest sel=PageReclaim.*" "ktest sel=PageQueues.*"`: `0` failures.
