# page-reclaim-batch: owner-batched page eviction and single-pass zero-page deduplication

**Date**: 2026-12-07

## Delivered

- `fa4712e4` — `bench(mm): add page reclaim and zero-dedup cases to pagequeues.bench` (`reclaim-4k-unmapped-64`, `reclaim-4k-mapped-64`, `dedup-zero-unmapped-64`, `dedup-zero-mapped-64`, and `.agents/tasks/page-reclaim-batch/PLAN.md`).
- `e0620420` — `perf(mm): batch page eviction and zero-page dedup by VmCowPages owner` (Stage 1: `PageQueues::RECLAIM_BATCH_SIZE = 32`, `oldest_reclaimable_batch()`, `oldest_zero_fork_batch()`, `PageQueues::remove_batch()`, `TlbShootdownBatch &` overloads on `operate_views_locked()` / `range_change_locked()`, `VmCowPages::reclaim_pages()`, `VmCowPages::dedup_zero_pages()`, and batch frame release via `free_frames(&free_list)`).
- Stage 2 commit (landed alongside this file) — `perf(mm): deduplicate zero pages with single-pass Unmap shootdown` (single-phase `Unmap` zero-page deduplication with `has_mappings_locked()`-gated rescan, multi-batch eviction and interleaved dirty/zero dedup tests in `kernel/tests/page_reclaim_test.cpp`, removal of resolved item 2 from `docs/repairs/261030/mm.md`, `kernel-design` reference update, and `docs/perf/261207/page-reclaim.md`).

## Verification

- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='(vm_object|vm_object_paged|vm_cow_pages|page_queues)\.hpp$' kernel/mm/vm_object_paged.cpp kernel/mm/vm_cow_pages.cpp kernel/mm/page_queues.cpp kernel/tests/page_reclaim_test.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
  - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.9s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed)`
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pagequeues.bench csv samples=25" "ktest sel=PageQueues.*" "ktest sel=PageReclaim.*" "ktest sel=VmoSnapshot.*"`:
  - `PageQueues.*` (`1/1 PASS`), `PageReclaim.*` (`1/1 PASS`), `VmoSnapshot.*` (`1/1 PASS`).
- `pagequeues.bench` (`n = 25`, QEMU `x86-64` `tcg`, `docs/perf/261207/page-reclaim.md`):
  - `reclaim-4k-mapped-64`: `1,983,000 -> 137,000 ns` (`14.47x` speedup, `-93.1%`).
  - `reclaim-4k-unmapped-64`: `188,000 -> 63,000 ns` (`2.98x` speedup, `-66.5%`).
  - `dedup-zero-mapped-64`: `4,095,000 -> 364,000 ns` (`11.25x` speedup, `-91.1%`).
  - `dedup-zero-unmapped-64`: `371,000 -> 163,000 ns` (`2.28x` speedup, `-56.1%`).
  - Hardware TLB-refill latency on peer CPUs: not measured (QEMU TCG `bench::Needs::AnyMachine`).

## Deviations from the design

None

## Found along the way

- `VmObject::lock()` was marked non-`const` even though `m_lock` is a `sync::Mutex &` reference, preventing `const` methods on `VmObjectPaged` and `VmCowPages` from asserting `lock().assert_held()`; marked `VmObject::lock()` `const` to match `VmAspace::get_lock() const`.

## Not done

- Non-blocking `try_lock()` owner skipping during background reclaim (Option C) was left out to preserve deterministic eviction progress under Critical and OutOfMemory watermarks.
