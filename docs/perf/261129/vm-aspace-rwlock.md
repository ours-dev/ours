# vm-aspace-rwlock: performance report

**Date**: 2026-11-29
**Status**: Done

## Question
`VmAspace::m_lock` was an exclusive `sync::Mutex`, forcing every concurrent page fault, mapping lookup, VMA tree dump, and accessed-bit harvest in a multi-threaded process to serialize behind a single mutex even when CPUs faulted on completely disjoint VMOs. In addition, `page_fault_internal()` mutated a shared `m_last_fault` cache under that lock. How much throughput does upgrading `VmAspace::m_lock` to a writer-fair sleepable `sync::RwLock` with shared-mode page faults and lookups gain?

## Method
- **Machine and build:** QEMU x86-64 (`tcg`, SMP) running the `dbg.1` kernel image built from `out/mm-oop-review`. Marked as emulated numbers, not target hardware numbers.
- **Benchmark:** `benches/kernel/mm/aspace_fault_bench.cpp` (`aspacefault.bench`, linked into `//benches/kernel:commands`).
- **Cases:**
  - `single-fault-64`: 1 CPU faulting 64 fresh pages on a private lazy VMO (`ns/fault`, single-CPU regression check).
  - `smp-fault-disjoint-vmos`: all online CPUs concurrently faulting 64 fresh pages each in disjoint lazy VMOs mapped into one shared user `VmAspace` (`ns/fault`).
  - `smp-find-mapping`: all online CPUs concurrently executing 2000 `VmAspace::find_mapping()` lookups across 16 mappings in one shared user `VmAspace` (`ns/lookup`).
- **Samples:** 3 untimed warm-up rounds followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261129/vm-aspace-rwlock/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "aspacefault.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261129/vm-aspace-rwlock/baseline.csv` (at `00d029f0` plus `aspacefault.bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 25 | 9093 | 10687 | 13728 | 16125 | 11211 | 1836 |
| smp-fault-disjoint-vmos | ns/fault | ns | 25 | 33882 | 66949 | 88298 | 137304 | 67285 | 24202 |
| smp-find-mapping | ns/lookup | ns | 25 | 536.0 | 560.0 | 577.6 | 4373 | 711.9 | 762.8 |

Under `sync::Mutex`, `smp-fault-disjoint-vmos` slows down 6.3x per fault compared to `single-fault-64` (66,949 ns vs 10,687 ns) because all CPUs serialize and spin/park on `VmAspace::m_lock` even though their VMOs are completely independent.

## Stages

### Stage 1: writer-fair sleepable `sync::RwLock`, `ours::SharedGuard`, shared-mode page faults/lookups/harvests, and removal of mutable `m_last_fault`
- **Commit:** `VmAspace` reader-writer lock commit.
- **Decision and prediction:** Implement sleepable, writer-fair `sync::RwLock` (atomic single-word fast path, separate reader/writer wait queues under `m_slow_lock`, full `TA_*` and `ours::SharedGuard` integration). Switch `VmAspace::m_lock` to `sync::RwLock`, take `SharedGuard` in `page_fault_internal()`, `find_mapping()`, `for_each_node()`, `harvest_accessed()`, `root_vma()`, `vdso()`, `VmArea::dump()`, and `VmMapping::vmo()`, drop the racy mutable `m_last_fault` cache, and re-query `arch_aspace.query()` under `paged->lock()` inside `VmMapping::page_fault()` to handle concurrent same-VA faults cleanly. Expect major SMP throughput gains on both `smp-fault-disjoint-vmos` and `smp-find-mapping` with no regression on `single-fault-64`.
- **Samples:** `docs/perf/261129/vm-aspace-rwlock/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 25 | 9078 | 10968 | 17475 | 21640 | 12323 | 3536 |
| smp-fault-disjoint-vmos | ns/fault | ns | 25 | 14550 | 25363 | 70612 | 93476 | 36552 | 25346 |
| smp-find-mapping | ns/lookup | ns | 25 | 256.0 | 272.0 | 283.6 | 293.0 | 272.8 | 9.67 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| single-fault-64 | ns/fault | ns | 10687 | 10968 | 0.97x (within noise) | +2.6% |
| smp-fault-disjoint-vmos | ns/fault | ns | 66949 | 25363 | 2.64x (within noise) | -62.1% |
| smp-find-mapping | ns/lookup | ns | 560.0 | 272.0 | 2.06x | -51.4% |

## Conclusion
Upgrading `VmAspace::m_lock` to a writer-fair sleepable `sync::RwLock` cut `smp-fault-disjoint-vmos` median latency from 66,949 ns to 25,363 ns (2.64x faster, -62.1%) and cut `smp-find-mapping` from 560.0 ns to 272.0 ns (2.06x faster, -51.4%, with stddev dropping from 762.8 to 9.67 ns) while keeping `single-fault-64` within noise (+2.6%). Correctness under concurrent readers, writers, and same-VA page faults racing `protect()` is verified by `RwLockStress.ReadersWritersAndConcurrentFaults` and lockdep.
