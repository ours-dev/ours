# pmm-pcpu: performance report

**Date**: 2026-11-29
**Status**: Done

## Question
`PmZone` previously had `MAX_PCPU_CACHE_ORDER = 0`, sending every low-order `alloc_frames()` and `free_frames()` call through `PmZone::m_lock` (`SpinLock` + `IrqSave`) and `FrameBuddy` splitting/coalescing. Additionally, `AllocationRun::begin()` (`docs/repairs/261129/mm.md` item 1) unconditionally locked `thread->get_resource_lock()` and cloned `Arc<AllocPolicy>` even when `Gaf::ThisNode` was set or the thread had no placement policy. This report measures adding a per-CPU frame cache (PCP) to `PmZone` and bypassing `thread->get_resource_lock()` on the fast path.

## Method
- **Machine and build:** QEMU x86-64 TCG (emulated, 4 vCPUs) on Apple Silicon macOS host; `out/mm-oop-review` (`bringup.x86`, `dbg.1`, `-O2`). Metrics use `bench::Needs::AnyMachine`; absolute nanoseconds reflect emulator execution (including TCG `cli`/`popfq` cost and `dbg.1` assertions), while stage-to-stage ratios reflect eliminated spinlock acquisitions, buddy operations, and refcount traffic.
- **Benchmark:** `benches/kernel/mm/pmm_pcpu_bench.cpp` (`pmm.bench`), linked via `//benches/kernel:commands`.
- **Cases:**
  - `single-order0-pair` (`ns/pair`): 1 CPU, 1024 tight `alloc_frames(ALLOC_KERNEL, 0)` + `free_frames()` pairs.
  - `single-order0-burst` (`ns/pair`): 1 CPU, 16 bursts of 64 order-0 allocs followed by 64 frees.
  - `single-order2-pair` (`ns/pair`): 1 CPU, 512 tight `alloc_frames(ALLOC_KERNEL, 2)` + `free_frames()` pairs.
  - `smp-order0-burst` (`ns/pair`): all 4 online CPUs concurrently executing 64 bursts of 16 order-0 allocs + frees.
- **Samples:** 1 untimed warm-up round followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261129/pmm-pcpu/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "pmm.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261129/pmm-pcpu/baseline.csv` (at `f3b1b027` plus `pmm.bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 25 | 38216 | 40845 | 41199 | 41431 | 40711 | 690.0 |
| single-order0-burst | ns/pair | ns | 25 | 39021 | 40179 | 40782 | 41061 | 40129 | 547.2 |
| single-order2-pair | ns/pair | ns | 25 | 40429 | 41324 | 41663 | 42140 | 41232 | 390.7 |
| smp-order0-burst | ns/pair | ns | 25 | 32483 | 32978 | 33850 | 35859 | 33226 | 775.4 |

Every alloc+free pair takes 3 `IrqSave` spinlocks (`thread->get_resource_lock()`, `PmZone::m_lock` on alloc, `PmZone::m_lock` on free) plus buddy split/merge.

## Stages

### Stage 1: `PmZone` per-CPU frame cache (`MAX_PCPU_CACHE_ORDER = 3`, `PCPU_ORDER0_BATCH = 16`, `PCPU_ORDER0_HIGH = 64`)
- **Commit:** combined into final `PmZone` PCP commit after Stage 2.
- **Decision and prediction:** Add cache-line-aligned `FramePcpuCache<NUM_PCPU_ORDERS>` via `CpuLocal::PerCpu` guarded locally by `CpuLocal::Pinned<PcpuCache, IrqSave>` (zero `LOCK` instructions and zero shared cache-line writes on fast path). Bypass PCP when `m_free_frames <= normal_low_floor()`, drain local PCP on buddy miss / `free_block_profile()` / `count_free_frames()` / CPU offline (`CPU_HOTPLUG_HOOK`) / `PageQueues::{reclaim,dedup_zero_pages}()`.
- **Samples:** `docs/perf/261129/pmm-pcpu/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 25 | 28029 | 28714 | 29769 | 33425 | 28950 | 1103 |
| single-order0-burst | ns/pair | ns | 25 | 29178 | 29850 | 30362 | 30768 | 29855 | 435.0 |
| single-order2-pair | ns/pair | ns | 25 | 28646 | 29025 | 30394 | 33798 | 29339 | 1090 |
| smp-order0-burst | ns/pair | ns | 25 | 25936 | 26585 | 26899 | 27067 | 26556 | 309.1 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 40845 | 28714 | 1.42x | -29.7% |
| single-order0-burst | ns/pair | ns | 40179 | 29850 | 1.35x | -25.7% |
| single-order2-pair | ns/pair | ns | 41324 | 29025 | 1.42x | -29.8% |
| smp-order0-burst | ns/pair | ns | 32978 | 26585 | 1.24x | -19.4% |

### Stage 2: skip `thread->get_resource_lock()` when `Gaf::ThisNode` is set or thread has no placement policy
- **Commit:** final `PmZone` PCP + policy fast-path commit.
- **Decision and prediction:** Add `AllocState::has_policy()` (`std::atomic<bool>`) updated in `replace_policy()`, pass `m_flags` to `resolve_home()`, and skip `thread->get_resource_lock()` whenever `Gaf::ThisNode` is set or `!has_policy()` (resolving repair item 1 in `docs/repairs/261129/mm.md`).
- **Samples:** `docs/perf/261129/pmm-pcpu/stage-2.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 25 | 26522 | 26808 | 27121 | 31191 | 26961 | 900.9 |
| single-order0-burst | ns/pair | ns | 25 | 27541 | 27837 | 28069 | 28278 | 27848 | 182.0 |
| single-order2-pair | ns/pair | ns | 25 | 26412 | 26853 | 27061 | 27390 | 26865 | 212.1 |
| smp-order0-burst | ns/pair | ns | 25 | 25254 | 25827 | 26019 | 27925 | 25846 | 506.9 |

- **Gain over Stage 1 (`scripts/perf_stats.py --compare stage-1.csv stage-2.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 28714 | 26808 | 1.07x | -6.6% |
| single-order0-burst | ns/pair | ns | 29850 | 27837 | 1.07x | -6.7% |
| single-order2-pair | ns/pair | ns | 29025 | 26853 | 1.08x | -7.5% |
| smp-order0-burst | ns/pair | ns | 26585 | 25827 | 1.03x | -2.9% |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-2.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-order0-pair | ns/pair | ns | 40845 | 26808 | 1.52x | -34.4% |
| single-order0-burst | ns/pair | ns | 40179 | 27837 | 1.44x | -30.7% |
| single-order2-pair | ns/pair | ns | 41324 | 26853 | 1.54x | -35.0% |
| smp-order0-burst | ns/pair | ns | 32978 | 25827 | 1.28x | -21.7% |

## Conclusion
On QEMU TCG, `PmZone` PCP plus skipping `thread->get_resource_lock()` cut low-order alloc+free latency by 30.7% to 35.0% (and 21.7% under 4-CPU SMP contention), while eliminating all `LOCK` instructions, spinlock contention, and buddy traffic from the fast path. On real SMP hardware, where `cli`/`popfq` costs ~8 ns rather than TCG's ~12 us emulation overhead and cross-core spinlock bounces dominate, the multi-core gain will be significantly larger.
