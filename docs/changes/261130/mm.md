# mm changes

## Add per-CPU detached freelist and multi-page slabs to `MemCache` (2026-11-30)

**Files**
- `kernel/mm/object_cache.cpp` — implement cache-line-aligned `MemCache::CpuCache` with frozen active slabs and detached per-CPU freelists (`SlabHandle::detach_freelist`, `return_freelist`, `harvest_active`, `park_active`, `CpuCache::on_mem_cache_free`), add `SLAB_MAX_ORDER = 3` multi-page slab sizing with `m_min_order` OOM fallback, and route local alloc/free through `CpuLocal::Pinned<CpuCache, IrqSave>` with zero `NodeCache::m_lock` on the fast path
- `benches/kernel/mm/slab_bench.cpp` — add `slab.bench` measuring `single-64b-pair`, `single-64b-burst`, `single-1024b-burst`, `smp-64b-burst`, and `smp-cross-cpu-free`
- `benches/kernel/mm/BUILD.gn` — register `slab-bench` kernel source_set
- `benches/kernel/BUILD.gn` — link `mm:slab-bench` into `//benches/kernel:commands`
- `docs/perf/261130/slab-pcpu-freelist.md` — performance report with baseline and stage-1 CSV samples
- `docs/perf/261130/slab-pcpu-freelist/baseline.csv` — baseline QEMU SMP samples (25 rounds)
- `docs/perf/261130/slab-pcpu-freelist/stage-1.csv` — stage-1 QEMU SMP samples (25 rounds)

**Symptom**
Every `MemCache::allocate()` and `MemCache::free()` acquired `NodeCache::m_lock` (`SpinLock + IrqSave`), causing 958–995 ns/pair single-CPU latency and complete serialization across 4 CPUs (`smp-64b-burst`: 906 ns/pair). Medium object caches (such as 512B and 1024B) also used single-page (`order = 0`) slabs holding only 4–8 objects per slab, thrashing PMM slab creation and destruction on short bursts.

**Cause**
`MemCache::CpuCache` was an empty placeholder and `NodeCache` owned every slab directly, forcing every allocation and free onto one per-node spinlock. In addition, `MemCache::compute_slab_order()` did not exist: `m_order` was hardcoded to `pmm::size_to_order(m_size)`, so every sub-page object class stayed at 1 page per slab regardless of how few objects fit.

**Change**
Implemented frozen active slabs with per-CPU detached freelists in `MemCache::CpuCache` and multi-page slab sizing up to `SLAB_MAX_ORDER = 3` (matching `PmZone::MAX_PCPU_CACHE_ORDER` so multi-page slabs stay on the PMM per-CPU frame cache). When a slab becomes a CPU's active slab, `SlabHandle::detach_freelist()` moves all free objects from `SlabBody::free_head` into `CpuCache::m_freelist` and marks `SlabBody::num_inuse = SlabBody::num_objects` (`m_active_slab` frozen). Local `allocate()` pops from `m_freelist` and local same-slab `free()` pushes back onto `m_freelist` under `CpuLocal::Pinned<CpuCache, IrqSave>` with zero locks and zero cross-CPU atomics. Remote frees push onto `SlabBody::free_head` under `NodeCache::m_lock` without unfreezing or destroying the active slab; when `m_freelist` runs empty, `NodeCache::harvest_active()` reclaims the entire remotely-freed list in O(1) before falling back to partial slabs or fresh allocation:

```cpp
// kernel/mm/object_cache.cpp
if (nid >= MAX_NODES) {
    if (auto *const fast = allocate_fast()) {
        return fast;
    }
    return allocate_local(flags);
}
```

**Reference**
Linux SLUB per-CPU freelist and frozen slabs (`mm/slub.c`: `kmem_cache_cpu`, `__slab_alloc()`, `deactivate_slab()`, `do_slab_free()`, `calculate_order()`).

**Verification**
- `scripts/format_cpp.py` on `kernel/mm/object_cache.cpp` and `benches/kernel/mm/slab_bench.cpp`, `scripts/format_gn.py` on both touched `BUILD.gn` files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on both C++ files, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=RwLockStress.*" "ktest sel=PageReclaim.*" "ktest sel=VmoSnapshot.*"`: all passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 2.0s)`
  - `dbg PASS (6.0s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.9s)`
- `slab.bench csv samples=25` (full report in `docs/perf/261130/slab-pcpu-freelist.md`):
  - `single-64b-pair`: 995.0 ns -> 330.0 ns (3.02x faster, -66.8%)
  - `single-64b-burst`: 958.0 ns -> 335.0 ns (2.86x faster, -65.0%)
  - `single-1024b-burst`: 991.0 ns -> 495.0 ns (2.00x faster, -50.1%)
  - `smp-64b-burst`: 906.0 ns -> 157.0 ns (5.77x faster, -82.7%)
  - `smp-cross-cpu-free`: 1172 ns -> 823.0 ns (1.42x faster, -29.8%)

**Deliberately not done**
Did not add per-CPU partial slab lists (`cpu_partial` stacks) or lock-free `cmpxchg_double` fast paths without IRQ disable; `CpuLocal::Pinned<CpuCache, IrqSave>` already delivers 3.02x single-CPU and 5.77x SMP speedups without architecture-specific 128-bit atomic CAS or extra cache teardown complexity.

**How it was found**
Structural review of `kernel/mm/object_cache.cpp` identifying the empty `CpuCache` placeholder and `order = 0` slab sizing.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must a frozen active slab set `SlabBody::num_inuse = SlabBody::num_objects` when detaching its freelist into `CpuCache`, and what race would occur on remote `free()` if `num_inuse` were left at the true count?
2. Why does `NodeCache::free()` never destroy a slab when `is_active()` is true even if every object has been remotely freed back onto `SlabBody::free_head`?
3. Why was `SLAB_MAX_ORDER` capped at `3` rather than higher orders, and why does `MemCache` still retain `m_min_order` for OOM fallback?

## Skip redundant frame zero-fill in `VmCowPages::cow_page()` via `ZeroFill::Skip` (2026-11-30)

**Files**
- `kernel/mm/include/ours/mm/page_request.hpp` — add `m_frame_zeroed` and `frame_was_zeroed()` to `AnonymousPageRequest` inside existing struct padding so held wait frames record whether they were zero-filled
- `kernel/mm/page_request.cpp` — record `m_frame_zeroed = !!(alloc_flags & Gaf::Zero)` when `AnonymousPageRequest::allocate()` acquires a frame
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — add explicit `enum class ZeroFill : u8 { Zero, Skip }` to `VmCowPages::alloc_pages()`
- `kernel/mm/vm_cow_pages.cpp` — omit `Gaf::Zero` in `alloc_pages()` when `ZeroFill::Skip` is requested, zero a held unzeroed `AnonymousPageRequest` frame if a retry now needs `ZeroFill::Zero`, pass `ZeroFill::Skip` in `cow_page()`, and pass `ZeroFill::Zero` in hole/zero-marker allocations
- `benches/kernel/mm/cow_take_pages_bench.cpp` — add `cow-fault-64` measuring 64 COW write faults on a mapped RW clone
- `docs/perf/261130/cow-skip-zero.md` — performance report with baseline and stage-1 CSV samples
- `docs/perf/261130/cow-skip-zero/baseline.csv` — baseline QEMU samples (25 rounds)
- `docs/perf/261130/cow-skip-zero/stage-1.csv` — stage-1 QEMU samples (25 rounds)
- `docs/repairs/260930/mm.md` — delete resolved repair item 1 (redundant zero-fill in `cow_page()`)

**Symptom**
Every copy-on-write fork in `VmCowPages::cow_page()` wrote all 4096 bytes of the newly allocated frame twice: once to zero-fill it in `PmZone::allocate()` and immediately again in `std::memcpy()` from the source page.

**Cause**
`VmCowPages::alloc_pages()` unconditionally ORed `Gaf::Zero` into `m_alloc_flags` regardless of whether the caller was materializing a zero hole or immediately overwriting the entire frame. In addition, `AnonymousPageRequest` did not record whether a frame obtained across a `ShouldWait` retry was already zeroed, which must be checked if the target slot changes from COW fork to zero-fill while the lock is dropped.

**Change**
Added an explicit `ZeroFill` parameter to `VmCowPages::alloc_pages()` and zero-state tracking to `AnonymousPageRequest` so `cow_page()` allocates unzeroed frames safely even across `ShouldWait` retries:

```cpp
// kernel/mm/vm_cow_pages.cpp
auto alloc_flags = m_alloc_flags;
if (zero_fill == ZeroFill::Zero) {
    alloc_flags |= Gaf::Zero;
} else {
    alloc_flags &= ~Gaf::Zero;
}
if (request && request->has_frame()) {
    DEBUG_ASSERT(order == 0, "a wait gets one frame, and a block never waits");
    auto const was_zeroed = request->frame_was_zeroed();
    frame = request->take_frame();
    if (zero_fill == ZeroFill::Zero && !was_zeroed) {
        std::memset(PhysMap::phys_to_virt<u8>(frame_to_phys(frame)), 0, PAGE_SIZE);
    }
}
```

**Reference**
Zircon `VmCowPages::AllocateCopyPage()` (`zircon/kernel/vm/vm_cow_pages.cc`), which allocates a PMM frame without `PMM_ALLOC_FLAG_ZERO` immediately before copying the source page.

**Verification**
- `scripts/format_cpp.py` on all 5 touched C++ files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on `page_request.cpp`, `vm_cow_pages.cpp`, and `cow_take_pages_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=VmoSnapshot.*" "ktest sel=PageReclaim.*"`: both passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 0.3s)`
  - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.2s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.8s)`
- `cowtakepages.bench csv samples=25` (full report in `docs/perf/261130/cow-skip-zero.md`):
  - `cow-fault-64`: 27,343 ns -> 26,078 ns (1.05x faster, -4.6%)
  - `take-64-4maps`: 1704 us -> 1655 us (1.03x faster, -2.9%)

**Deliberately not done**
Did not add lazy zeroing or a background zero-page scrubber in `PmZone`; omitting `Gaf::Zero` when the caller overwrites the full page eliminates the double write with no extra frame-state bookkeeping.

**How it was found**
Repair item 1 in `docs/repairs/260930/mm.md` and `kernel/mm/vm_cow_pages.cpp` review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. What security bug could occur across an OOM `ShouldWait` retry if `AnonymousPageRequest` did not track `m_frame_zeroed`?
2. Why does `VmCowPages::alloc_pages()` strip `Gaf::Zero` with `alloc_flags &= ~Gaf::Zero` when `ZeroFill::Skip` is passed, rather than simply omitting `|= Gaf::Zero`?
3. Why is the speedup of skipping a 4 KiB zero-fill proportionally larger on real DRAM hardware than in QEMU TCG?
