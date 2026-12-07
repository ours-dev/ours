# rmap-page-harvest: invert page-aging harvest to source-backed VmCowPages reverse mappings

**Date**: 2026-12-07

## Delivered

- `56e25bbe` — `fix(benches): map reclaimable pages with MapOptions::Resident in pagequeues.bench`: switch `bench_harvest_4k()` from `MapOptions::Commit` to `MapOptions::Resident` so `PageSource`-backed pages stay `PageKind::Reclaimable`, assert `PageQueues::count(PageKind::Reclaimable) >= 512`, and add `harvest-4k-reclaim-sparse-4`.
- `1c3280e2` — `perf(mm): invert page-aging harvest to source-backed VmCowPages rmap` (Stage 1): track live source-backed `VmCowPages` in `SOURCE_COW_LIST`, fast-exit `PageQueues::harvest_accessed()` when `count(PageKind::Reclaimable) == 0`, clip harvest walks to `VmPageList::populated_span()`, harvest across `m_representative` and `m_views` into `VmObject::m_mappings` with one `TlbShootdownBatch` per `VmCowPages`, and delete `VmAspace::harvest_accessed()` and `VmAspace::harvest_all_user_accessed()`.
- Stage 2 commit on `baseline/20260824` — `perf(x86-mm): flush exact cleared-leaf virtual runs on page harvest`: add `page_tables::HarvestRuns` and `try_harvest_single_pt()`, record exact cleared virtual runs into `TlbShootdownBatch` outside `PageTable::m_lock`, add host and in-kernel tests, remove `docs/repairs/261030/mm.md` item 2, and publish `docs/perf/261207/page-harvest.md`.

## Verification

- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review`: `0` diagnostics across all touched C++ headers and sources in both stages.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
  - `dbg PASS (5.6s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, including HarvestAccessed.RecordsExactClearedRunsCoalescesAndFlagsOverflow)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pagequeues.bench csv samples=25" "ktest sel=PageQueues.*" "ktest sel=PageReclaim.*" "ktest sel=TlbShootdown.*"`:
  - `PageQueues.FilesPagesByKindAndAgesThem` (`1/1 PASS`, including `check_rmap_harvest_skips_anonymous_and_tracks_views()`)
  - `PageReclaim.GivesPagesBackOldestFirstAndAsksAgain` (`1/1 PASS`)
  - `TlbShootdown.*` (`3/3 PASS`)
- `pagequeues.bench` (`n = 25`, `docs/perf/261207/page-harvest.md`):
  - `harvest-4k-anon-512`: `105,000 ns -> 8,000 ns` (**`13.12x`**, `-92.4%`)
  - `harvest-2m-leaf`: `8,750 ns/leaf -> 875 ns/leaf` (**`10.00x`**, `-90.0%`)
  - `harvest-4k-reclaim-sparse-4`: `77,000 ns` (Stage 1) / `62,000 ns` (baseline) -> `54,000 ns` (`-29.9%` vs Stage 1, `-12.9%` vs baseline, targeted `invlpg` instead of `%cr3` reload)
  - `harvest-4k-reclaim-512`: `111,000 ns -> 126,000 ns` (`within noise`, `p90` `174.8 us -> 148.0 us` vs Stage 1)

## Deviations from the design

Also added `X86PageTableImpl::try_harvest_single_pt()` in Stage 2 alongside `HarvestRuns`, matching `try_protect_single_pt()` and `try_unmap_single_pt()`, so user mappings fitting inside one 2 MiB leaf page table harvest under only that leaf PT's lock without acquiring `PageTable::m_lock`.

## Found along the way

- Fixed `benches/kernel/mm/page_queues_bench.cpp` (`56e25bbe`), where `MapOptions::Commit` on a read-only mapping of a `PageSource`-backed VMO called `Cursor::require_owned_page()` -> `file_dirty_locked()` and converted all `512` `PageKind::Reclaimable` pages to `PageKind::Anonymous` before measurement started.

## Not done

- Hardware-counter measurement of peer-CPU TLB-refill stall savings from keeping anonymous translations hot across periodic aging rotations requires bare-metal PMU counters (not emulated by QEMU TCG).
- Reclaimer lock/eviction batching remains tracked separately in `docs/repairs/261030/mm.md` item 2 (formerly item 3).
