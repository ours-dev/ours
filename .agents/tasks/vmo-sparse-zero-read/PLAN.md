# vmo-sparse-zero-read: avoid frame allocation on anonymous VMO sparse reads and read faults

**Date**: 2026-12-07
**Status**: Accepted

## Request

Execute Option B (approved 2026-12-07): eliminate physical frame allocation, zeroing, and radix-tree insertion when reading unpopulated holes of anonymous `VmObjectPaged` objects—both through kernel `vmo->read()` / `vmo->read_user()` (`copy_page_by_page()`) and through demand-read page faults (`VmCowPages::Cursor::require_read_page()` mapping the shared read-only `ZERO_PAGE` for ordinary non-`LargeBlocks` anonymous VMOs while keeping `vmo->write()` coherent across existing `ZERO_PAGE` mappings).

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Anonymous VMO hole read behavior | (A) Non-committing `vmo->read()` / `read_user()` only; (B) Non-committing `vmo->read()` / `read_user()` plus read-only `ZERO_PAGE` on ordinary anonymous demand-read faults | Option B | None | Option B (2026-12-07) |

## Steps

1. **Benchmark extension & baseline**:
   - Add `fault-read-sparse-256` (`256` demand-read faults on a `1 MiB` lazy anonymous VMO, reporting latency and committed page count) to `benches/kernel/mm/vmo_io_bench.cpp`, verify, commit, and collect `docs/perf/261207/vmo-sparse-read/baseline.csv` (`25` samples).
2. **Stage 1 — Non-committing `VmObjectPaged::read()` and `read_user()` over anonymous holes**:
   - Add `VmCowPages::has_page_source()` and `VmCowPages::Cursor::skip_additional_absent()` (`O(log chunks)` skip over empty/zero slots on standalone nodes).
   - Update `VmObjectPaged::copy_page_by_page()` to serve anonymous reads via `cursor.maybe_page()`, bulk-zeroing contiguous absent spans in `read()` and copying from `get_zero_page()` per page in `read_user()` without allocating frames.
   - Add mixed hole/resident/unaligned tests, verify with `clang-tidy`, `boot_check.py`, `vmoio.bench`, `UserCopy.*`, `VmoSnapshot.*`, and `PageSource.*`, and commit.
3. **Stage 2 — Map read-only `ZERO_PAGE` on ordinary anonymous VMO demand-read faults**:
   - Add `VmCowPages::StateFlags::MappedZeroPage` (under `m_lock`) and return `{get_zero_page(), false}` from `Cursor::require_read_page()` on empty slots of non-`PageSource`, non-`LargeBlocks`, non-`Pinned` anonymous nodes.
   - Unmap stale `ZERO_PAGE` translations in `Cursor::require_owned_page()` when `MappedZeroPage` is set (also covering post-clone-merge nodes whose `m_parent` returned to `nullptr`).
   - Update `vmo_snapshot_test.cpp` and add coherency tests for `read fault -> vmo->write()`, `read fault -> write fault`, and `clone merge -> vmo->write()`, verify with `clang-tidy`, `boot_check.py`, `vmoio.bench`, `VmoSnapshot.*`, `LargePage.*`, `PageQueues.*`, and `PageReclaim.*`, write `docs/perf/261207/vmo-sparse-read.md` and `RESULT.md`, and commit.

## Files

- `.agents/tasks/vmo-sparse-zero-read/PLAN.md` — two-stage plan and test matrix
- `.agents/tasks/vmo-sparse-zero-read/RESULT.md` — delivery summary and performance results
- `benches/kernel/mm/vmo_io_bench.cpp` — add `fault-read-sparse-256` and `fault-read-sparse-256-pages`
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — `has_page_source()`, `StateFlags::MappedZeroPage`, and `Cursor::skip_additional_absent()`
- `kernel/mm/vm_cow_pages.cpp` — `skip_additional_absent()`, `ZERO_PAGE` return in `require_read_page()`, and `MappedZeroPage` unmap in `require_owned_page()`
- `kernel/mm/include/ours/mm/vm_object_paged.hpp` — update `read()` documentation and `copy_page_by_page()` signature
- `kernel/mm/vm_object_paged.cpp` — non-committing anonymous read path in `copy_page_by_page()`, `read()`, and `read_user()`
- `kernel/tests/vmo_snapshot_test.cpp` — update standalone hole read expectation and add sparse read, `vmo->write()` coherency, and clone-merge zero-page invalidation tests
- `docs/changes/261207/benches.md` — change record for `vmoio.bench` read-fault case
- `docs/changes/261207/mm.md` — change records for Stage 1 and Stage 2
- `docs/perf/261207/vmo-sparse-read.md` — performance report and raw CSV sample sets

## Test plan

- `prebuilt/clang/llvm-23/bin/clang-tidy` on all touched C++ headers and sources: `0` diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "vmoio.bench csv samples=25" "ktest sel=VmoSnapshot.*" "ktest sel=UserCopy.*" "ktest sel=LargePage.*" "ktest sel=PageSource.*" "ktest sel=PageQueues.*" "ktest sel=PageReclaim.*"`: `0` failures.
