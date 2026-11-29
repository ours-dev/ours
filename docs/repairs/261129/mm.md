# mm outstanding repairs

## 1. AllocationRun::begin() acquires thread->get_resource_lock() even when Gaf::ThisNode ignores placement policy

**Severity**
Medium: adds an unnecessary spin-lock + IRQ-disable + atomic Arc refcount bump/drop on every node-less `Gaf::ThisNode` frame allocation.

**Symptom**
Calling `alloc_frames(flags | Gaf::ThisNode)` enters `AllocationRun::begin(bootmem::ANY_NODE)` -> `resolve_home()` -> `thread_policy()` in `kernel/mm/pmm.cpp`, acquiring `thread->get_resource_lock()` with `IrqSave` and copying `ustl::Arc<AllocPolicy>` even though `AllocRequest::resolve()` immediately discards the policy whenever `Gaf::ThisNode` is set.

**Cause**
`resolve_home()` only receives `NodeId const nid` and does not inspect `m_flags`. For any allocation without an explicit node ID, it unconditionally calls `thread_policy()`, which locks `thread->get_resource_lock()`, clones the `Arc<AllocPolicy>`, and later drops it at the end of `AllocationRun`, even when `m_flags & Gaf::ThisNode` guarantees the policy will never be consulted.

**Change**
Before changing code, benchmark `alloc_frames(ALLOC_KERNEL | Gaf::ThisNode)` latency and `thread->get_resource_lock()` contention under `benches/` and present the data and options to the user. Candidate fix: skip `thread_policy()` inside `AllocationRun::begin()` (or pass `m_flags` into `resolve_home()`) when `!!(m_flags & Gaf::ThisNode)`.

**Reference**
Linux `__alloc_pages_noprof()` skipping `get_task_policy()` when `__GFP_THISNODE` is set (`mm/page_alloc.c`).

**Acceptance**
Benchmark report recorded in `docs/perf/<YYMMDD>/pmm-this-node-policy.md`, `boot_check.py` passes both `dbg` and `rel`, and `ktest sel=PmNode.*` passes.

## 2. VmCowPages::take_pages_locked() triggers redundant per-page RangeOp::Unmap inside cow_page()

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

## 3. AllocPolicy::nth_node() scans the entire NodeMask without stopping after finding the nth node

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
