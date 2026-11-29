# mm outstanding repairs

## 1. VmCowPages::take_pages_locked() triggers redundant per-page RangeOp::Unmap inside cow_page()

**Severity**
Low: redundant page-table walks and TLB shootdowns per inherited page during `take_pages()` on a COW clone.

**Symptom**
In `kernel/mm/vm_cow_pages.cpp`, `VmCowPages::take_pages_locked()` calls `range_change_locked(offset, len, RangeOp::Unmap)` up front (line 997), then loops over inherited pages in `[offset, offset + len)` calling `cow_page()`, which unconditionally calls `range_change_locked(at, PAGE_SIZE, RangeOp::Unmap)` again for every copied page (line 1218) even though the entire range was already unmapped under the same held lock.

**Cause**
`cow_page()` serves both write-fault COW (where existing read-only mappings of the inherited page must be unmapped before returning the new private page) and `take_pages_locked()` (which has already unmapped `[offset, offset + len)` while holding `lock()`, preventing any concurrent fault from re-mapping any page in the range). Because `cow_page()` has no flag or split helper indicating the range is already unmapped, it repeats the mapping-list walk and arch unmap on every page.

**Change**
Before changing code, measure `take_pages()` latency on cloned multi-page VMOs with active mappings under `benches/` and confirm the gain with the user. Candidate fix: pass an enum parameter (for example `enum class CowUnmap : u8 { Required, AlreadyUnmapped }`) to `cow_page()` so `take_pages_locked()` skips redundant per-page `RangeOp::Unmap` while keeping `DEBUG_ASSERT` coverage on lock ownership.

**Reference**
Zircon `VmCowPages::TakePagesLocked()` (`zircon/kernel/vm/vm_cow_pages.cc`).

**Acceptance**
Benchmark report recorded in `docs/perf/<YYMMDD>/cow-take-pages-unmap.md`, `boot_check.py` passes both `dbg` and `rel`, and `ktest sel=VmoSnapshot.*` passes.

## 2. AllocPolicy::nth_node() scans the entire NodeMask without stopping after finding the nth node

**Severity**
Low: minor hot-path loop overhead on `AllocPolicy::Kind::Interleave` allocations, growing with `MAX_NODES`.

**Symptom**
In `kernel/mm/include/ours/mm/priv/alloc_policy.hpp`, `AllocPolicy::nth_node()` iterates every set bit in `nodes` via `nodes.for_each(...)` even after `seen == n` has already recorded `found`.

**Cause**
`NodeMask::for_each()` invokes a void-returning callback over every set bit in the bitmask without an early-exit return value, so `nth_node()` continues scanning remaining bits until the mask is exhausted.

**Change**
Before changing code, benchmark `AllocPolicy::place()` for `Kind::Interleave` on multi-node masks (host or kernel microbenchmark under `benches/`) and review options with the user. Candidate fix: add an early-stopping `find_nth_set(usize n)` helper on `NodeMask` / bitset (using word-level popcount + `ctz`, or early exit on callback return `false`) and use it from `AllocPolicy::nth_node()`.

**Reference**
Linux `interleave_nodes()` / `next_node_in()` (`mm/mempolicy.c`).

**Acceptance**
Benchmark report recorded in `docs/perf/<YYMMDD>/alloc-policy-interleave.md`, `boot_check.py` passes both `dbg` and `rel`, and `alloc-request-smoke` passes.
