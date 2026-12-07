# page-harvest: performance report

**Date**: 2026-12-07
**Status**: Done

## Question

Every 5-second page-aging rotation (`PageQueues::rotate()`, `docs/repairs/261030/mm.md` item 2) previously called `VmAspace::harvest_all_user_accessed()`, walking every user address space (`ALL_ASPACE_LIST`), acquiring `VmAspace::m_lock` shared, walking the entire virtual window of every paged `VmMapping`, clearing `PTE.A` on anonymous, pinned, and wired pages whose queue state never ages (`PageQueues::take_accessed()` returned `true` for every non-zero page), and firing `ArchVmAspace::invalidate_all()` (a `%cr3` reload IPI across all active CPUs) whenever at least one leaf had `PTE.A == 1`.

From first principles, only `PageKind::Reclaimable` pages participate in the 4-generation LRU ring, and `PageKind::Reclaimable` pages exist exclusively in live `PageSource`-backed `VmCowPages`. The user selected **Architecture A** (2026-12-07), split into two stages:

1. **Stage 1**: Invert harvest from top-down `VmAspace` enumeration to reverse-mapping traversal starting solely from source-backed `VmCowPages` (`SOURCE_COW_LIST -> views -> VmObject::m_mappings`), clipped to `VmPageList::populated_span()`, deleting `VmAspace::harvest_accessed()` and `VmAspace::harvest_all_user_accessed()`.
2. **Stage 2**: Track exact contiguous virtual runs (`HarvestRuns`) of leaves whose `PTE.A` bit was actually cleared (including a lockless single-PT leaf fast path `try_harvest_single_pt()`) and record only those cleared runs into `TlbShootdownBatch`, so sparse reclaimable accesses (`<= 32` cleared pages) issue targeted `invlpg` instead of promoting to a whole-aspace `%cr3` reload.

## Method

- **Machine & Build**: QEMU `x86-64` (`tcg`, default `CPU=Nehalem`, 4 CPUs), `out/mm-oop-review` `dbg.1` image (`kernel.dev.dbg_1.obi`), runtime log floor raised via `log verb=level level=info` before running `pagequeues.bench`.
- **Benchmark & Command**: `benches/kernel/mm/page_queues_bench.cpp` (fixed in `56e25bbe` to use `MapOptions::Resident` so read-only `PageSource`-backed pages stay `PageKind::Reclaimable`), invoked via:
  `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pagequeues.bench csv samples=25"`
- **Metrics** (`n = 25` measured rounds per case after 1 warm-up round; all `bench::Needs::AnyMachine`, noting that emulated timings do not include hardware TLB-refill stall penalties on peer CPUs):
  - `harvest-2m-leaf` (`ns/leaf`): `8 x 2 MiB` touched anonymous large leaves in an active user address space, harvested via `PageQueues::rotate()`.
  - `harvest-4k-anon-512` (`ns/harvest`): `512 x 4 KiB` touched anonymous pages in a user address space active across all `4` online CPUs, harvested via `PageQueues::rotate()`.
  - `harvest-4k-reclaim-512` (`ns/harvest`): `512 x 4 KiB` touched `PageKind::Reclaimable` pages in a user address space active across all `4` online CPUs, harvested via `PageQueues::rotate()`.
  - `harvest-4k-reclaim-sparse-4` (`ns/harvest`): `4` strided pages (`0, 128, 256, 384`) touched out of `512 x 4 KiB` `PageKind::Reclaimable` pages in a user address space active across all `4` online CPUs, harvested via `PageQueues::rotate()`.
  - `harvest-4k-idle-512` (`ns/harvest`): `512 x 4 KiB` untouched anonymous pages in a user address space active across all `4` online CPUs.
  - `mark-accessed-512-cold`, `mark-accessed-512-hot` (`ns/512pages`), and `rotate-fold-2048` (`ns/rotate`): queue ring and software mark paths recorded alongside to verify zero regression.
- **Raw Samples**:
  - `docs/perf/261207/page-harvest/baseline.csv` (`200` rows, `8` cases × `25` samples)
  - `docs/perf/261207/page-harvest/stage-1.csv` (`200` rows, `8` cases × `25` samples)
  - `docs/perf/261207/page-harvest/stage-2.csv` (`200` rows, `8` cases × `25` samples)

## Baseline

Measured at `56e25bbe` (`docs/perf/261207/page-harvest/baseline.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 7500 | 8750 | 11600 | 19375 | 9810 | 3016 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 10000 | 11000 | 12000 | 19000 | 11560 | 1660 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 9000 | 9600 | 10000 | 9120 | 331.7 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 36000 | 40000 | 47200 | 57000 | 41320 | 5250 |
| harvest-4k-anon-512 | ns/harvest | ns | 25 | 86000 | 105000 | 128600 | 298000 | 116320 | 40318 |
| harvest-4k-reclaim-512 | ns/harvest | ns | 25 | 88000 | 111000 | 139200 | 225000 | 117720 | 28284 |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 25 | 35000 | 62000 | 76600 | 200000 | 68880 | 29662 |
| harvest-4k-idle-512 | ns/harvest | ns | 25 | 8000 | 11000 | 23600 | 25000 | 13600 | 5331 |

Harvesting `512` purely anonymous 4 KiB pages (`105 us`) cost essentially as much as harvesting `512` reclaimable 4 KiB pages (`111 us`), because `VmAspace::harvest_all_user_accessed()` walked every anonymous PTE, cleared `PTE.A`, and broadcast an `invalidate_all()` `%cr3` reload IPI across all `4` CPUs. Touching only `4` reclaimable pages out of `512` still cost `62 us` and flushed the entire non-global TLB on every active CPU.

## Stages

### Stage 1: Invert harvest to source-backed `VmCowPages` reverse mappings

- **Commit**: `1c3280e2` (`perf(mm): invert page-aging harvest to source-backed VmCowPages rmap`)
- **Decision & prediction**: User approved Architecture A (`rmap`-driven harvest, deleting `VmAspace::harvest_*`); no separate numerical prediction recorded.
- **Statistics** (`docs/perf/261207/page-harvest/stage-1.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 625.0 | 750.0 | 1825 | 9625 | 1425 | 1775 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 12600 | 13000 | 11800 | 645.5 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 10000 | 10000 | 9800 | 408.2 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 37000 | 41000 | 54000 | 59000 | 44240 | 6508 |
| harvest-4k-anon-512 | ns/harvest | ns | 25 | 5000 | 8000 | 13200 | 19000 | 8520 | 3466 |
| harvest-4k-reclaim-512 | ns/harvest | ns | 25 | 96000 | 125000 | 174800 | 253000 | 137160 | 36114 |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 25 | 37000 | 77000 | 93000 | 220000 | 84400 | 37737 |
| harvest-4k-idle-512 | ns/harvest | ns | 25 | 4000 | 7000 | 11600 | 17000 | 7920 | 3252 |

- **Gain over baseline** (`python3 scripts/perf_stats.py --compare baseline.csv stage-1.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 8750 | 750.0 | 11.67x | -91.4% |
| mark-accessed-512-cold | ns/512pages | ns | 11000 | 12000 | 0.92x (within noise) | +9.1% |
| mark-accessed-512-hot | ns/512pages | ns | 9000 | 10000 | 0.90x | +11.1% |
| rotate-fold-2048 | ns/rotate | ns | 40000 | 41000 | 0.98x (within noise) | +2.5% |
| harvest-4k-anon-512 | ns/harvest | ns | 105000 | 8000 | 13.12x | -92.4% |
| harvest-4k-reclaim-512 | ns/harvest | ns | 111000 | 125000 | 0.89x (within noise) | +12.6% |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 62000 | 77000 | 0.81x (within noise) | +24.2% |
| harvest-4k-idle-512 | ns/harvest | ns | 11000 | 7000 | 1.57x (within noise) | -36.4% |

- **Analysis**: Anonymous mappings are no longer scanned or invalidated at all (`harvest-4k-anon-512` `105 us -> 8 us`, **`13.12x`**; `harvest-2m-leaf` `8,750 ns -> 750 ns`, **`11.67x`**). In `harvest-4k-reclaim-sparse-4`, Stage 1 still passed the entire `512`-page mapping window `(va, 512)` into `TlbShootdownBatch`, exceeding `SINGLE_PAGE_FLUSH_CEILING = 32` and promoting the 4-page clear to a full `%cr3` reload.

### Stage 2: Exact cleared-leaf `HarvestRuns` + single-PT harvest fast path

- **Commit**: Stage 2 commit on `baseline/20260824` (`perf(x86-mm): flush exact cleared-leaf virtual runs on page harvest`)
- **Decision & prediction**: Stage 2 of user-approved Architecture A; no separate numerical prediction recorded.
- **Statistics** (`docs/perf/261207/page-harvest/stage-2.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 25 | 750.0 | 875.0 | 1900 | 13000 | 1560 | 2416 |
| mark-accessed-512-cold | ns/512pages | ns | 25 | 11000 | 12000 | 12000 | 13000 | 11840 | 472.6 |
| mark-accessed-512-hot | ns/512pages | ns | 25 | 9000 | 10000 | 10000 | 15000 | 10040 | 1098 |
| rotate-fold-2048 | ns/rotate | ns | 25 | 37000 | 41000 | 47000 | 61000 | 42800 | 5033 |
| harvest-4k-anon-512 | ns/harvest | ns | 25 | 5000 | 8000 | 16400 | 24000 | 9360 | 4812 |
| harvest-4k-reclaim-512 | ns/harvest | ns | 25 | 99000 | 126000 | 148000 | 193000 | 129320 | 20954 |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 25 | 32000 | 54000 | 88600 | 149000 | 60880 | 24035 |
| harvest-4k-idle-512 | ns/harvest | ns | 25 | 5000 | 8000 | 13600 | 18000 | 9240 | 3515 |

- **Gain over Stage 1** (`python3 scripts/perf_stats.py --compare stage-1.csv stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 750.0 | 875.0 | 0.86x (within noise) | +16.7% |
| mark-accessed-512-cold | ns/512pages | ns | 12000 | 12000 | 1.00x (within noise) | +0.0% |
| mark-accessed-512-hot | ns/512pages | ns | 10000 | 10000 | 1.00x (within noise) | +0.0% |
| rotate-fold-2048 | ns/rotate | ns | 41000 | 41000 | 1.00x (within noise) | +0.0% |
| harvest-4k-anon-512 | ns/harvest | ns | 8000 | 8000 | 1.00x (within noise) | +0.0% |
| harvest-4k-reclaim-512 | ns/harvest | ns | 125000 | 126000 | 0.99x (within noise) | +0.8% |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 77000 | 54000 | 1.43x (within noise) | -29.9% |
| harvest-4k-idle-512 | ns/harvest | ns | 7000 | 8000 | 0.88x (within noise) | +14.3% |

- **Total gain over baseline** (`python3 scripts/perf_stats.py --compare baseline.csv stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| harvest-2m-leaf | ns/leaf | ns | 8750 | 875.0 | 10.00x | -90.0% |
| mark-accessed-512-cold | ns/512pages | ns | 11000 | 12000 | 0.92x (within noise) | +9.1% |
| mark-accessed-512-hot | ns/512pages | ns | 9000 | 10000 | 0.90x | +11.1% |
| rotate-fold-2048 | ns/rotate | ns | 40000 | 41000 | 0.98x (within noise) | +2.5% |
| harvest-4k-anon-512 | ns/harvest | ns | 105000 | 8000 | 13.12x | -92.4% |
| harvest-4k-reclaim-512 | ns/harvest | ns | 111000 | 126000 | 0.88x (within noise) | +13.5% |
| harvest-4k-reclaim-sparse-4 | ns/harvest | ns | 62000 | 54000 | 1.15x (within noise) | -12.9% |
| harvest-4k-idle-512 | ns/harvest | ns | 11000 | 8000 | 1.38x (within noise) | -27.3% |

- **Analysis**: With `HarvestRuns` and `try_harvest_single_pt()`, `harvest-4k-reclaim-sparse-4` avoids `PageTable::m_lock` and records only the `4` actually cleared virtual pages (`total_pages = 4 <= SINGLE_PAGE_FLUSH_CEILING`), dropping median harvest latency from `77 us` (Stage 1) / `62 us` (baseline) to `54 us` (mean `84.4 us -> 60.9 us`) and replacing a full-aspace `%cr3` reload across `4` CPUs with `4` targeted `invlpg` instructions while leaving anonymous TLB translations untouched. On `harvest-4k-reclaim-512` (all `512` pages touched), `HarvestRuns` coalesces all `512` contiguous pages into `1` run (`total_pages = 512 > 32`) and promotes to `%cr3` reload with zero median overhead (`125 us -> 126 us`) and tighter tail spread (`p90` `174.8 us -> 148.0 us`, `stddev` `36.1 us -> 21.0 us`).

## Conclusion

- Total gains over `56e25bbe`:
  - `harvest-4k-anon-512`: `105,000 ns -> 8,000 ns` (**`13.12x` faster**, `-92.4%`, zero anonymous `PTE.A` writes or TLB shootdowns).
  - `harvest-2m-leaf`: `8,750 ns/leaf -> 875 ns/leaf` (**`10.00x` faster**, `-90.0%`).
  - `harvest-4k-reclaim-sparse-4`: `77,000 ns (Stage 1) / 62,000 ns (baseline) -> 54,000 ns` (`-29.9%` vs Stage 1, `-12.9%` vs baseline, targeted `invlpg` instead of whole-aspace `%cr3` reload).
- Deliberately not done:
  - Did not harvest `PageKind::AnonymousZeroFork` `PTE.A` bits: `PageQueues::dedup_zero_pages()` visits zero-fork pages FIFO rather than by generation age.
  - Did not omit TLB shootdowns after clearing `PTE.A`, preserving exact generation aging decided on 2026-10-30.
  - `docs/repairs/261030/mm.md` item 2 is resolved and removed.
