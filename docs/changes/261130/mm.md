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
