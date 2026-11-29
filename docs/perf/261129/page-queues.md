# page-queues: performance report

**Date**: 2026-11-29
**Status**: Done

## Question
`PageQueues` previously guarded all list and descriptor mutations with a single `IrqSave` `SpinLock` (`m_lock`). That caused two coupled pathologies: (1) `PageQueues::take_accessed()` (repair item 1 in `docs/repairs/261129/mm.md`) ran inside `PageTable::m_lock` and called `mark_accessed()` 512 times per 2 MiB leaf, taking and releasing `m_lock` (and calling `phys_to_frame()`) 512 times per leaf; and (2) `advance_lru_locked()` walked every page in the oldest generation under the IRQ-disabled spinlock to rewrite `vmm.queue`. The user requested a first-principles redesign that preserves per-generation count extensibility and eliminates the spinlock ceiling.

## Method
- **Machine and build:** QEMU x86-64 TCG (emulated) on Apple Silicon macOS host; `out/mm-oop-review` (`bringup.x86`, `dbg.1`, `-O2`). Because lock traffic, atomic updates, and list walks are executed directly by the emulator, all metrics use `bench::Needs::AnyMachine`; absolute nanosecond figures are emulator timings, while stage-to-stage ratios reflect the algorithmic and locking work eliminated.
- **Benchmark:** `benches/kernel/mm/page_queues_bench.cpp` (`pagequeues.bench`), linked via `//benches/kernel:commands`.
- **Cases:**
  - `harvest-2m-leaf` (`ns/leaf`): 8 x 2 MiB `VmoFlags::LargePages` leaves mapped in a scratch user `VmAspace`, touched once per round so hardware Accessed bits are set, then harvested via `PageQueues::rotate()` (exercising `PageQueues::take_accessed(pa, 2_mb)`).
  - `mark-accessed-512-cold` (`ns/512pages`): 512 `PageSource`-backed reclaimable pages aged >= 2 generations, each passed to `PageQueues::mark_accessed()`.
  - `mark-accessed-512-hot` (`ns/512pages`): the same 512 reclaimable pages already in the newest generation, passed to `PageQueues::mark_accessed()` again.
  - `rotate-fold-2048` (`ns/rotate`): 2048 unmapped reclaimable pages seated in the oldest generation slot; each measured `PageQueues::rotate()` folds all 2048 pages forward.
- **Samples:** 1 untimed warm-up round followed by 25 measured rounds per case. Raw CSV files live in `docs/perf/261129/page-queues/`.
- **Command:** `python3 scripts/kshell_run.py --out out/mm-oop-review "pagequeues.bench csv samples=25"`

## Baseline
Raw samples: `docs/perf/261129/page-queues/baseline.csv` (at `b23a475d` plus `pagequeues.bench`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 677000 | 705000 | 832850 | 1016875 | 731630 | 76725 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 2222000 | 2253000 | 2318800 | 2351000 | 2267800 | 43105 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 686000 | 701000 | 727800 | 747000 | 707440 | 16266 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 106000 | 114000 | 125600 | 128000 | 115840 | 7087 |

Every 2 MiB leaf harvest spends 705 us (median) taking and releasing `m_lock` 512 times inside `PageTable::m_lock`. Even a hot `mark_accessed()` pass over 512 already-MRU pages costs 701 us, and promoting 512 aged pages costs 2253 us due to per-page spinlock acquisition plus intrusive unlink and push-back. `rotate-fold-2048` takes 114 us, but holds an IRQ-disabled spinlock continuously across all 2048 pages (scaling unboundedly with slot population).

## Stages

### Stage 1: sleepable Mutex, lock-free `mark_accessed`/`take_accessed`, and batched per-page reconcile (batch = 64)
- **Commit:** combined into final `PageQueues` redesign commit after Stage 3.
- **Decision and prediction:** Split `page::VmmBody` into physical `u8 list_queue` (guarded by sleepable `sync::Mutex m_lock`) and lock-free `u64 logical_queue` (encoding `PageKind` plus monotonic 60-bit generation via `std::atomic_ref<u64>`, still within `PmFrame`'s 64-byte budget). `mark_accessed()`, `take_accessed()`, and `kind_of()` take zero locks; `take_accessed()` walks contiguous descriptors directly via `&first[i]`. `rotate_reclaimable_queues()` serializes rotations under `m_aging_lock` and drains the oldest slot in 64-page batches under `m_lock`.
- **Samples:** `docs/perf/261129/page-queues/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 20125 | 22500 | 26200 | 30000 | 22990 | 2431 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 15200 | 40000 | 13720 | 5661 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 10600 | 12000 | 9880 | 832.7 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 3843000 | 4040000 | 4105200 | 4151000 | 4017560 | 82684 |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-1.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 705000 | 22500 | 31.33x | -96.8% |
| mark-accessed-512-cold | ns/512pages | ns | 2253000 | 12000 | 187.75x | -99.5% |
| mark-accessed-512-hot | ns/512pages | ns | 701000 | 10000 | 70.10x | -98.6% |
| rotate-fold-2048 | ns/rotate | ns | 114000 | 4040000 | 0.03x | +3443.9% |

- **Analysis:** Eliminating `m_lock` from `take_accessed()` and `mark_accessed()` delivered 31x to 188x speedups on the hot paths. However, measuring immediately exposed a 35x regression on `rotate-fold-2048` (114 us to 4040 us) because per-page `page.unlink()` + `push_back()` touched list links and `AutoUnlink` zeroing 2048 times instead of splicing cold runs in O(1).

### Stage 2: O(1) range `splice()` for cold runs during aging fold (batch = 64)
- **Commit:** combined into final `PageQueues` redesign commit after Stage 3.
- **Decision and prediction:** Inside each batch of `rotate_reclaimable_queues()`, keep consecutive unaccessed pages (`logical_gen <= m_lrugen`) in `source`, stamp `vmm.list_queue = next_slot`, and move the entire cold run into `target_next` with one O(1) `List::splice(end, source, first, last, count)` call; use single-element `splice` for accessed pages.
- **Samples:** `docs/perf/261129/page-queues/stage-2.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 19250 | 23750 | 28825 | 36875 | 24550 | 3713 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 15000 | 15000 | 12920 | 1552 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 12000 | 12000 | 10240 | 1012 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 307000 | 324000 | 336600 | 344000 | 324120 | 9968 |

- **Gain over Stage 1 (`scripts/perf_stats.py --compare stage-1.csv stage-2.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 22500 | 23750 | 0.95x (within noise) | +5.6% |
| mark-accessed-512-cold | ns/512pages | ns | 12000 | 12000 | 1.00x (within noise) | +0.0% |
| mark-accessed-512-hot | ns/512pages | ns | 10000 | 10000 | 1.00x (within noise) | +0.0% |
| rotate-fold-2048 | ns/rotate | ns | 4040000 | 324000 | 12.47x | -92.0% |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-2.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 705000 | 23750 | 29.68x | -96.6% |
| mark-accessed-512-cold | ns/512pages | ns | 2253000 | 12000 | 187.75x | -99.5% |
| mark-accessed-512-hot | ns/512pages | ns | 701000 | 10000 | 70.10x | -98.6% |
| rotate-fold-2048 | ns/rotate | ns | 114000 | 324000 | 0.35x | +184.2% |

- **Analysis:** O(1) range splicing cut `rotate-fold-2048` by 12.47x (4040 us to 324 us). The remaining 210 us over baseline came from acquiring/releasing `sync::Mutex` and updating `m_sizes` atomics 32 times (once per 64-page batch).

### Stage 3: increase `RECONCILE_BATCH_SIZE` to 256 and use `splice()` in `oldest_reclaimable()`
- **Commit:** final `PageQueues` redesign commit.
- **Decision and prediction:** Raise `RECONCILE_BATCH_SIZE` from 64 to 256 (cutting 2048-page fold batches from 32 to 8, while capping each preemptible IRQ-enabled `Mutex` hold to ~21 us) and replace `unlink() + push_back()` with `List::splice()` in `oldest_reclaimable()`.
- **Samples:** `docs/perf/261129/page-queues/stage-3.csv`:

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 20000 | 23750 | 30250 | 55875 | 25540 | 7114 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 12600 | 16000 | 12040 | 1060 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 10000 | 10000 | 9720 | 458.3 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 158000 | 170000 | 181200 | 189000 | 170640 | 8573 |

- **Gain over Stage 2 (`scripts/perf_stats.py --compare stage-2.csv stage-3.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 23750 | 23750 | 1.00x (within noise) | +0.0% |
| mark-accessed-512-cold | ns/512pages | ns | 12000 | 12000 | 1.00x (within noise) | +0.0% |
| mark-accessed-512-hot | ns/512pages | ns | 10000 | 10000 | 1.00x (within noise) | +0.0% |
| rotate-fold-2048 | ns/rotate | ns | 324000 | 170000 | 1.91x | -47.5% |

- **Gain over baseline (`scripts/perf_stats.py --compare baseline.csv stage-3.csv`):**

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 705000 | 23750 | 29.68x | -96.6% |
| mark-accessed-512-cold | ns/512pages | ns | 2253000 | 12000 | 187.75x | -99.5% |
| mark-accessed-512-hot | ns/512pages | ns | 701000 | 10000 | 70.10x | -98.6% |
| rotate-fold-2048 | ns/rotate | ns | 114000 | 170000 | 0.67x | +49.1% |

## Conclusion
Total gain over baseline: `harvest-2m-leaf` is 29.68x faster (-96.6%), `mark-accessed-512-cold` is 187.75x faster (-99.5%), and `mark-accessed-512-hot` is 70.10x faster (-98.6%). `rotate-fold-2048` wall time is 170 us vs 114 us baseline (+56 us across 8 preemptible batches), in exchange for eliminating the IRQ-disabled spinlock entirely, capping every `Mutex` hold at 256 pages (~21 us), keeping per-generation `m_sizes` counts intact, and decoupling `PageTable::m_lock` from `PageQueues::m_lock`.
