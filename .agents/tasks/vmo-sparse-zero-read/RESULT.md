# vmo-sparse-zero-read: zero-allocation anonymous VMO hole reads and read faults

**Date**: 2026-12-07

## Delivered

- `4d72235f` — `bench(mm): add demand-read sparse fault case to vmoio.bench` (`fault-read-sparse-256` and `fault-read-sparse-256-pages`, plus `.agents/tasks/vmo-sparse-zero-read/PLAN.md`).
- `fa106a23` — `perf(mm): skip frame commitment on anonymous VMO sparse reads` (Stage 1: `VmCowPages::has_page_source()`, `Cursor::skip_additional_absent()`, non-committing anonymous read path in `VmObjectPaged::copy_page_by_page()` with `ZeroCopyMode::Bulk` for `read()` and `ZeroCopyMode::PerPage` for `read_user()`, and mixed hole/resident unaligned read tests in `kernel/tests/user_copy_test.cpp`).
- Stage 2 commit (landed alongside this file) — `perf(mm): map shared zero page on anonymous VMO read faults` (`VmCowPages::StateFlags::MappedZeroPage`, `{get_zero_page(), false}` on empty slots of ordinary non-`PageSource`, non-`LargeBlocks`, non-`Pinned` anonymous nodes in `Cursor::require_read_page()`, `RangeOp::Unmap` invalidation on `MappedZeroPage` in `Cursor::require_owned_page()`, coherency tests in `kernel/tests/vmo_snapshot_test.cpp`, and `docs/perf/261207/vmo-sparse-read.md`).

## Verification

- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='(vm_cow_pages|vm_object_paged)\.hpp$' kernel/mm/vm_cow_pages.cpp kernel/mm/vm_object_paged.cpp kernel/tests/user_copy_test.cpp kernel/tests/vmo_snapshot_test.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
  - `dbg PASS (5.7s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.9s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "vmoio.bench csv samples=25" "ktest sel=VmoSnapshot.*" "ktest sel=LargePage.*" "ktest sel=UserCopy.*" "ktest sel=PageSource.*" "ktest sel=PageQueues.*" "ktest sel=PageReclaim.*"`:
  - `VmoSnapshot.*` (`1/1 PASS`), `LargePage.*` (`1/1 PASS`), `UserCopy.*` (`1/1 PASS`), `PageSource.*` (`1/1 PASS`), `PageQueues.*` (`1/1 PASS`), `PageReclaim.*` (`1/1 PASS`).
- `vmoio.bench` (`n = 25`, QEMU `x86-64` `tcg`, `docs/perf/261207/vmo-sparse-read.md`):
  - `read-sparse-256`: `1,221,000 ns -> 295,000 ns` (Stage 1, `4.14x`) / `362,000 ns` (Stage 2, `3.37x`), committed pages `256 -> 0`.
  - `fault-read-sparse-256`: `1,129,000 ns -> 485,000 ns` (`2.33x`), committed pages `256 -> 0`.
  - Hardware cache/TLB latency: not measured (QEMU TCG `bench::Needs::AnyMachine`).

## Deviations from the design

- Mixed hole/resident unaligned `read()` and `read_user()` coverage was placed in `kernel/tests/user_copy_test.cpp` (alongside the existing user-buffer VMO read/write tests) while the page-table `ZERO_PAGE` coherency tests were placed in `kernel/tests/vmo_snapshot_test.cpp`.

## Found along the way

- Fixed a latent `ZERO_PAGE` coherency bug across COW clone teardown merges: previously, if a cloned VMO (`m_parent != nullptr`) read-faulted an empty hole (installing `ZERO_PAGE` read-only), its sibling clone died and merged `m_parent` back to `nullptr`, and `vmo->write()` subsequently wrote into that hole, `Cursor::require_owned_page()` checked only `found.zero_marker || m_target->m_parent` and skipped `RangeOp::Unmap`, leaving existing mappings reading stale zeros from `ZERO_PAGE`. Recording `StateFlags::MappedZeroPage` whenever `require_read_page()` hands out `ZERO_PAGE` for an empty slot fixes both standalone and post-merge nodes.

## Not done

- Anonymous read fault-around (`nr_pages > 1` installing multiple `ZERO_PAGE` entries per read fault) was deliberately omitted so sparse reads do not force extra `RangeOp::Unmap` TLB shootdowns when neighboring empty pages are later written.
