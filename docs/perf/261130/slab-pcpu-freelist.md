# slab-pcpu-freelist: performance report

**Date**: 2026-11-30
**Status**: Done

## Question
`MemCache::allocate()` and `MemCache::free()` previously took `NodeCache::m_lock` (`SpinLock + IrqSave`) on every single object allocation and deallocation, serialized all CPUs on one NUMA-node lock, and kept `m_order` fixed at the minimum order covering one object (typically 1 page = 4 KiB, holding only 4 1024-byte objects per slab). How much single-CPU and SMP throughput does adding a per-CPU detached freelist (`MemCache::CpuCache` with frozen active slabs) and multi-page slabs (`SLAB_MAX_ORDER = 3`, matching `PmZone::MAX_PCPU_CACHE_ORDER`) gain?

## Method
- **Machine and build:** QEMU x86-64 (`tcg`, SMP) running the `dbg.1` kernel image built from `out/mm-oop-review`. Marked as emulated numbers, not target hardware numbers.
- **Benchmark:** `benches/kernel/mm/slab_bench.cpp` (`slab.bench`, linked into `//benches/kernel:commands`).
- **Cases:**
  - `single-64b-pair`: 1 CPU doing 4096 back-to-back 64-byte `kmalloc`/`kfree` pairs (`ns/pair`).
  - `single-64b-burst`: 1 CPU allocating a burst of 256 64-byte objects and freeing them (`ns/pair`).
  - `single-1024b-burst`: 1 CPU allocating a burst of 64 1024-byte objects and freeing them, exercising multi-page slab refill (`ns/pair`).
  - `smp-64b-burst`: all online CPUs concurrently running 256-object 64-byte alloc+free bursts (`ns/pair` across total pairs).
  - `smp-cross-cpu-free`: producer CPU allocates 256 64-byte objects and consumer CPU frees them remotely (`ns/pair`).
- **Samples:** 3 untimed warm-up rounds followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261130/slab-pcpu-freelist/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "slab.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261130/slab-pcpu-freelist/baseline.csv` (at `3a50e509c` plus `slab.bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-64b-pair | ns/pair | ns | 25 | 927.0 | 995.0 | 1010 | 1022 | 989.2 | 24.1 |
| single-64b-burst | ns/pair | ns | 25 | 907.0 | 958.0 | 973.6 | 1004 | 952.8 | 23.7 |
| single-1024b-burst | ns/pair | ns | 25 | 941.0 | 991.0 | 1015 | 1038 | 990.1 | 23.5 |
| smp-64b-burst | ns/pair | ns | 25 | 888.0 | 906.0 | 914.0 | 1001 | 908.0 | 20.6 |
| smp-cross-cpu-free | ns/pair | ns | 25 | 1115 | 1172 | 1205 | 1222 | 1176 | 23.8 |

Every `kmalloc`/`kfree` pair spent ~958–995 ns even single-threaded because it acquired `NodeCache::m_lock` twice (`SpinLock + IrqSave`) plus `AutoPreemptDisabler` and mutated shared slab partial lists. Under 4-CPU concurrency (`smp-64b-burst`), aggregate time per pair barely improved over single-CPU (906 ns vs 958 ns) because all CPUs serialized on the single `NodeCache::m_lock`.

## Stages

### Stage 1: per-CPU detached freelist (`MemCache::CpuCache`) and multi-page slabs (`SLAB_MAX_ORDER = 3`)
- **Commit:** `MemCache` per-CPU detached freelist and multi-page slabs commit.
- **Decision and prediction:** Add cache-line-aligned `MemCache::CpuCache` per CPU using `CpuLocal::Pinned<CpuCache, IrqSave>` with a frozen-slab invariant: when a `Slab` is active on a CPU, its entire `SlabBody::free_head` is detached into `CpuCache::m_freelist` while `SlabBody::num_inuse == SlabBody::num_objects`. Fast-path local allocate and same-slab local free touch only the local `CpuCache` with zero `NodeCache::m_lock` and zero cross-CPU atomics. Remote frees push onto `SlabBody::free_head` under `NodeCache::m_lock` and are harvested in O(1) by the owning CPU when its local freelist drains. Raise slab order up to `SLAB_MAX_ORDER = 3` (targeting at least 16 objects with at most 12.5% tail waste, keeping `size >= PAGE_SIZE` at `m_min_order`, with OOM fallback to `m_min_order`). Expect ~2–3x single-CPU speedup and ~5x SMP burst speedup.
- **Samples:** `docs/perf/261130/slab-pcpu-freelist/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-64b-pair | ns/pair | ns | 25 | 310.0 | 330.0 | 339.2 | 353.0 | 329.8 | 8.86 |
| single-64b-burst | ns/pair | ns | 25 | 311.0 | 335.0 | 345.8 | 351.0 | 333.5 | 11.0 |
| single-1024b-burst | ns/pair | ns | 25 | 462.0 | 495.0 | 522.6 | 534.0 | 497.4 | 18.5 |
| smp-64b-burst | ns/pair | ns | 25 | 143.0 | 157.0 | 162.6 | 167.0 | 155.9 | 6.38 |
| smp-cross-cpu-free | ns/pair | ns | 25 | 800.0 | 823.0 | 846.8 | 853.0 | 825.4 | 14.0 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-64b-pair | ns/pair | ns | 995.0 | 330.0 | 3.02x | -66.8% |
| single-64b-burst | ns/pair | ns | 958.0 | 335.0 | 2.86x | -65.0% |
| single-1024b-burst | ns/pair | ns | 991.0 | 495.0 | 2.00x | -50.1% |
| smp-64b-burst | ns/pair | ns | 906.0 | 157.0 | 5.77x | -82.7% |
| smp-cross-cpu-free | ns/pair | ns | 1172 | 823.0 | 1.42x | -29.8% |

## Conclusion
Adding a per-CPU detached freelist (`MemCache::CpuCache`) and multi-page slabs (`SLAB_MAX_ORDER = 3`) cut single-CPU 64-byte alloc/free latency by 3.02x (995.0 ns -> 330.0 ns, -66.8%), 1024-byte burst latency by 2.00x (991.0 ns -> 495.0 ns, -50.1%), 4-CPU SMP burst latency by 5.77x (906.0 ns -> 157.0 ns, -82.7%), and cross-CPU remote free latency by 1.42x (1172 ns -> 823.0 ns, -29.8%). Per-CPU partial slab stacks (multiple parked partial slabs per CPU before touching `NodeCache::m_lock`) were deliberately deferred so active-slab lifecycle and teardown stay simple; they remain an easy future extension if multi-slab working sets show partial-list contention.
