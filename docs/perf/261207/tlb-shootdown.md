# tlb-shootdown: performance report

**Date**: 2026-12-07
**Status**: Done

## Question

After eliminating the byte-at-a-time `memcpy`/`memset` tax (`docs/perf/261204/libc-string.md`, commit `1baf0620`), `tlbshootdown.bench` exposed three remaining SMP virtual-memory bottlenecks (`docs/repairs/261002/x86-mm.md` item 3 and `docs/repairs/261025/arch-paging.md` items 2–3):

1. `ArchVmAspace::invalidate(va, n)` looped `arch::x86_invlpg` over all `n` pages inside every active CPU's interrupt handler with no page-count ceiling (`smp-unmap-1024`: `243 us` vs `45 us` for `smp-unmap-1`), and entered `IpiService::sync_exec()` even when `m_active_cpus` was empty.
2. `VmMapping::remap_locked()` replaced a single 4 KiB translation via `unmap(va, 1)` followed by `map(va, pa, 1, ErrorIfExisting)` (two leaf PT lock holds, a transient unmapped hole, and an unconditional shootdown even when the frame was unchanged and permissions only widened), pushing `smp-cow-remap-64` to `69.9 us/fault`.
3. `VmCowPages::range_change_locked()` / `VmObject::range_change_locked()` issued one synchronous shootdown IPI round per mapping (`smp-clone-1map`: `68 us` -> `smp-clone-4map`: `174 us` -> `smp-clone-8map`: `321 us`).

The user selected Option A (two stages: Stage 1 single-aspace `32`-page flush ceiling, empty-target fast exit, and atomic single-PT `remap`; Stage 2 stack-allocated `TlbShootdownBatch` across multi-mapping/slice VMO range changes).

## Method

- **Machine and build**: QEMU `x86_64` (`tcg` software emulation on Apple Silicon host, `CPU=Nehalem`, `4` vCPUs, `512 MiB` RAM), `out/mm-oop-review` (`dbg.1` kernel image), with runtime serial log floor raised to `info` (`log verb=level level=info`) before measurement.
- **Command**: `tlbshootdown.bench csv samples=25` via `scripts/kshell_run.py` (`25` measured samples per case after `3` warmup iterations).
- **What each metric measures**:
  - `smp-unmap-{1,16,64,256,1024}` (`ns/unmap`): time to `unmap()` `N` committed RW pages from a user `VmAspace` actively loaded in `%cr3` on all `4` online CPUs.
  - `smp-clone-{1,4,8}map` (`ns/clone`): time to `create_clone()` a `64`-page committed RW VMO mapped `1`, `4`, or `8` times into an active `4`-CPU user `VmAspace`.
  - `local-cow-remap-64` / `smp-cow-remap-64` (`ns/fault`): per-fault latency across `64` copy-on-write write faults (`pa != existing`) with `1` active CPU vs all `4` online CPUs active in the `VmAspace`.
  - `vma-map-anywhere-{16,512}` (`ns/pair`) and `vma-map-commit-64` (`ns/map`): non-SMP VMA placement and map/unmap controls (`m_active_cpus` empty).
- **Hardware vs emulator caveat**: `tlbshootdown.bench` runs under `bench::Needs::AnyMachine` (`machine: emulated`). IPI round-trip reduction (`8 -> 1` in `smp-clone-8map`) and eliminating `1,024` per-CPU `invlpg` calls in `smp-unmap-1024` reflect structural operation counts, whereas exact hardware TLB refill cost after a `%cr3` reload requires bare-metal measurement (`bench/run.hpp`).
- **Raw sample files**:
  - `docs/perf/261207/tlb-shootdown/baseline.csv` — commit `1baf0620` (`325` rows, `13` cases x `25` samples)
  - `docs/perf/261207/tlb-shootdown/stage-1.csv` — commit `2eb50def` (`325` rows)
  - `docs/perf/261207/tlb-shootdown/stage-2.csv` — Stage 2 (`325` rows)

## Baseline

Raw samples: `docs/perf/261207/tlb-shootdown/baseline.csv` (`python3 scripts/perf_stats.py docs/perf/261207/tlb-shootdown/baseline.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| smp-unmap-1 | ns/unmap | ns | 25 | 31000 | 45000 | 69000 | 109000 | 49400 | 18113 |
| smp-unmap-16 | ns/unmap | ns | 25 | 22000 | 39000 | 54600 | 69000 | 42520 | 11591 |
| smp-unmap-64 | ns/unmap | ns | 25 | 32000 | 43000 | 71800 | 174000 | 55360 | 33048 |
| smp-unmap-256 | ns/unmap | ns | 25 | 67000 | 92000 | 126200 | 186000 | 95160 | 27053 |
| smp-unmap-1024 | ns/unmap | ns | 25 | 210000 | 243000 | 315600 | 325000 | 251040 | 34942 |
| smp-clone-1map | ns/clone | ns | 25 | 51000 | 68000 | 93800 | 119000 | 72840 | 17663 |
| smp-clone-4map | ns/clone | ns | 25 | 136000 | 174000 | 232400 | 462000 | 188520 | 63973 |
| smp-clone-8map | ns/clone | ns | 25 | 264000 | 321000 | 340000 | 682000 | 340760 | 101895 |
| local-cow-remap-64 | ns/fault | ns | 25 | 7734 | 8281 | 9284 | 13531 | 8565 | 1141 |
| smp-cow-remap-64 | ns/fault | ns | 25 | 59265 | 69859 | 74884 | 82953 | 68735 | 5611 |
| vma-map-anywhere-16 | ns/pair | ns | 25 | 4703 | 4843 | 5278 | 5875 | 4965 | 295.3 |
| vma-map-anywhere-512 | ns/pair | ns | 25 | 12218 | 12500 | 13740 | 14578 | 12764 | 679.2 |
| vma-map-commit-64 | ns/map | ns | 25 | 15000 | 17000 | 21000 | 22000 | 18200 | 2160 |

One synchronous 4-CPU IPI round costs `~36`–`45 us` (`smp-unmap-1..16`). Past `64` pages, per-page `invlpg` loops dominate `smp-unmap-256` (`92 us`) and `smp-unmap-1024` (`243 us`). Across multiple mappings, `smp-clone-{1,4,8}map` grows by `~35`–`40 us` per additional mapping (`68 us` -> `174 us` -> `321 us`). In `smp-cow-remap-64`, each COW write fault costs `69.9 us`, `~25`–`30 us` above a single IPI round plus the `8.3 us` local COW copy/map work.

## Stages

### Stage 1: User-aspace `32`-page flush ceiling, empty-target fast exit, and atomic single-PT `remap`

- **Commit**: `2eb50def` (`perf(x86,mm): add user TLB flush ceiling and atomic single-page PTE remap`)
- **Decision and prediction**: User selected Option A and opted to proceed directly to implementation without recording an advance numerical prediction (`None`).
- **Stage 1 statistics** (`docs/perf/261207/tlb-shootdown/stage-1.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| smp-unmap-1 | ns/unmap | ns | 25 | 19000 | 37000 | 47400 | 66000 | 36160 | 10086 |
| smp-unmap-16 | ns/unmap | ns | 25 | 24000 | 36000 | 61600 | 135000 | 43560 | 22944 |
| smp-unmap-64 | ns/unmap | ns | 25 | 25000 | 39000 | 47000 | 65000 | 38200 | 9292 |
| smp-unmap-256 | ns/unmap | ns | 25 | 26000 | 41000 | 50200 | 58000 | 39960 | 9071 |
| smp-unmap-1024 | ns/unmap | ns | 25 | 35000 | 50000 | 61600 | 65000 | 49440 | 9074 |
| smp-clone-1map | ns/clone | ns | 25 | 53000 | 71000 | 90600 | 237000 | 78320 | 34730 |
| smp-clone-4map | ns/clone | ns | 25 | 123000 | 157000 | 176000 | 301000 | 164440 | 39050 |
| smp-clone-8map | ns/clone | ns | 25 | 201000 | 283000 | 321000 | 532000 | 289080 | 59370 |
| local-cow-remap-64 | ns/fault | ns | 25 | 7437 | 7906 | 8347 | 8781 | 7925 | 351.7 |
| smp-cow-remap-64 | ns/fault | ns | 25 | 36515 | 39031 | 41393 | 43156 | 39072 | 1852 |
| vma-map-anywhere-16 | ns/pair | ns | 25 | 4687 | 4937 | 5046 | 5625 | 4950 | 167.9 |
| vma-map-anywhere-512 | ns/pair | ns | 25 | 12468 | 12671 | 13609 | 14078 | 12827 | 454.8 |
| vma-map-commit-64 | ns/map | ns | 25 | 15000 | 17000 | 20600 | 22000 | 17680 | 1842 |

- **Stage 1 gain over baseline** (`python3 scripts/perf_stats.py --compare docs/perf/261207/tlb-shootdown/baseline.csv docs/perf/261207/tlb-shootdown/stage-1.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| smp-unmap-1 | ns/unmap | ns | 45000 | 37000 | 1.22x (within noise) | -17.8% |
| smp-unmap-16 | ns/unmap | ns | 39000 | 36000 | 1.08x (within noise) | -7.7% |
| smp-unmap-64 | ns/unmap | ns | 43000 | 39000 | 1.10x (within noise) | -9.3% |
| smp-unmap-256 | ns/unmap | ns | 92000 | 41000 | 2.24x | -55.4% |
| smp-unmap-1024 | ns/unmap | ns | 243000 | 50000 | 4.86x | -79.4% |
| smp-clone-1map | ns/clone | ns | 68000 | 71000 | 0.96x (within noise) | +4.4% |
| smp-clone-4map | ns/clone | ns | 174000 | 157000 | 1.11x (within noise) | -9.8% |
| smp-clone-8map | ns/clone | ns | 321000 | 283000 | 1.13x (within noise) | -11.8% |
| local-cow-remap-64 | ns/fault | ns | 8281 | 7906 | 1.05x (within noise) | -4.5% |
| smp-cow-remap-64 | ns/fault | ns | 69859 | 39031 | 1.79x | -44.1% |
| vma-map-anywhere-16 | ns/pair | ns | 4843 | 4937 | 0.98x (within noise) | +1.9% |
| vma-map-anywhere-512 | ns/pair | ns | 12500 | 12671 | 0.99x (within noise) | +1.4% |
| vma-map-commit-64 | ns/map | ns | 17000 | 17000 | 1.00x (within noise) | +0.0% |

### Stage 2: Multi-mapping `TlbShootdownBatch` across VMO range changes

- **Commit**: This commit (`perf(x86,mm): batch TLB shootdowns across multi-mapping VMO range changes`)
- **Decision and prediction**: Stage 2 of Option A (`None`).
- **Stage 2 statistics** (`docs/perf/261207/tlb-shootdown/stage-2.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| smp-unmap-1 | ns/unmap | ns | 25 | 19000 | 36000 | 53600 | 69000 | 36920 | 13310 |
| smp-unmap-16 | ns/unmap | ns | 25 | 19000 | 38000 | 72400 | 516000 | 61440 | 96932 |
| smp-unmap-64 | ns/unmap | ns | 25 | 25000 | 39000 | 54800 | 74000 | 41320 | 11721 |
| smp-unmap-256 | ns/unmap | ns | 25 | 26000 | 40000 | 54200 | 72000 | 42000 | 11726 |
| smp-unmap-1024 | ns/unmap | ns | 25 | 35000 | 49000 | 69400 | 92000 | 53520 | 14397 |
| smp-clone-1map | ns/clone | ns | 25 | 49000 | 63000 | 80200 | 96000 | 65080 | 12636 |
| smp-clone-4map | ns/clone | ns | 25 | 55000 | 70000 | 83000 | 148000 | 72040 | 18537 |
| smp-clone-8map | ns/clone | ns | 25 | 55000 | 72000 | 87800 | 94000 | 73000 | 11336 |
| local-cow-remap-64 | ns/fault | ns | 25 | 7640 | 7859 | 8290 | 8500 | 7926 | 243.4 |
| smp-cow-remap-64 | ns/fault | ns | 25 | 34234 | 38359 | 41612 | 42156 | 38481 | 2162 |
| vma-map-anywhere-16 | ns/pair | ns | 25 | 4656 | 4937 | 5181 | 5625 | 4972 | 202.7 |
| vma-map-anywhere-512 | ns/pair | ns | 25 | 12187 | 12500 | 13121 | 13562 | 12636 | 365.0 |
| vma-map-commit-64 | ns/map | ns | 25 | 15000 | 17000 | 20000 | 23000 | 17480 | 1851 |

- **Stage 2 gain over Stage 1** (`python3 scripts/perf_stats.py --compare docs/perf/261207/tlb-shootdown/stage-1.csv docs/perf/261207/tlb-shootdown/stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| smp-unmap-1 | ns/unmap | ns | 37000 | 36000 | 1.03x (within noise) | -2.7% |
| smp-unmap-16 | ns/unmap | ns | 36000 | 38000 | 0.95x (within noise) | +5.6% |
| smp-unmap-64 | ns/unmap | ns | 39000 | 39000 | 1.00x (within noise) | +0.0% |
| smp-unmap-256 | ns/unmap | ns | 41000 | 40000 | 1.02x (within noise) | -2.4% |
| smp-unmap-1024 | ns/unmap | ns | 50000 | 49000 | 1.02x (within noise) | -2.0% |
| smp-clone-1map | ns/clone | ns | 71000 | 63000 | 1.13x (within noise) | -11.3% |
| smp-clone-4map | ns/clone | ns | 157000 | 70000 | 2.24x | -55.4% |
| smp-clone-8map | ns/clone | ns | 283000 | 72000 | 3.93x | -74.6% |
| local-cow-remap-64 | ns/fault | ns | 7906 | 7859 | 1.01x (within noise) | -0.6% |
| smp-cow-remap-64 | ns/fault | ns | 39031 | 38359 | 1.02x (within noise) | -1.7% |
| vma-map-anywhere-16 | ns/pair | ns | 4937 | 4937 | 1.00x (within noise) | +0.0% |
| vma-map-anywhere-512 | ns/pair | ns | 12671 | 12500 | 1.01x (within noise) | -1.3% |
| vma-map-commit-64 | ns/map | ns | 17000 | 17000 | 1.00x (within noise) | +0.0% |

- **Stage 2 total gain over baseline** (`python3 scripts/perf_stats.py --compare docs/perf/261207/tlb-shootdown/baseline.csv docs/perf/261207/tlb-shootdown/stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| smp-unmap-1 | ns/unmap | ns | 45000 | 36000 | 1.25x (within noise) | -20.0% |
| smp-unmap-16 | ns/unmap | ns | 39000 | 38000 | 1.03x (within noise) | -2.6% |
| smp-unmap-64 | ns/unmap | ns | 43000 | 39000 | 1.10x (within noise) | -9.3% |
| smp-unmap-256 | ns/unmap | ns | 92000 | 40000 | 2.30x | -56.5% |
| smp-unmap-1024 | ns/unmap | ns | 243000 | 49000 | 4.96x | -79.8% |
| smp-clone-1map | ns/clone | ns | 68000 | 63000 | 1.08x (within noise) | -7.4% |
| smp-clone-4map | ns/clone | ns | 174000 | 70000 | 2.49x | -59.8% |
| smp-clone-8map | ns/clone | ns | 321000 | 72000 | 4.46x | -77.6% |
| local-cow-remap-64 | ns/fault | ns | 8281 | 7859 | 1.05x (within noise) | -5.1% |
| smp-cow-remap-64 | ns/fault | ns | 69859 | 38359 | 1.82x | -45.1% |
| vma-map-anywhere-16 | ns/pair | ns | 4843 | 4937 | 0.98x (within noise) | +1.9% |
| vma-map-anywhere-512 | ns/pair | ns | 12500 | 12500 | 1.00x (within noise) | +0.0% |
| vma-map-commit-64 | ns/map | ns | 17000 | 17000 | 1.00x (within noise) | +0.0% |

## Conclusion

- **Total gains over baseline (`1baf0620`)**:
  - `smp-unmap-1024`: `243 us` -> `49 us` (**`4.96x`**, `-79.8%`), flattening `1..1,024`-page user SMP unmaps to a single `~36`–`49 us` IPI round (`smp-unmap-256`: `92 us` -> `40 us`, **`2.30x`**).
  - `smp-clone-8map`: `321 us` -> `72 us` (**`4.46x`**, `-77.6%`), and `smp-clone-4map`: `174 us` -> `70 us` (**`2.49x`**, `-59.8%`), flattening `1..8`-mapping COW write-stripping to one combined shootdown (`63 us` -> `70 us` -> `72 us`).
  - `smp-cow-remap-64`: `69.86 us/fault` -> `38.36 us/fault` (**`1.82x`**, `-45.1%`, down to the single-IPI floor; **`2.15x`** vs the pre-`libc` diagnostic baseline of `82.63 us/fault`), while same-frame permission widening (`RemapFlush::LocalOnly`) eliminates the cross-CPU IPI altogether.
- **What was deliberately not done**:
  - Kernel Global flush ceilings (`CR4.PGE` toggle or `INVPCID`) and sub-ceiling `2 MiB` leaf-granularity counting remain tracked in `docs/repairs/261025/arch-paging.md` item 2.
  - PCID allocation across context switches remains tracked in `docs/repairs/261025/arch-paging.md` item 3.
- **What the numbers say about the next bottleneck**: With `libc` string copies and SMP TLB shootdowns resolved, the largest remaining MM inefficiencies from the `3019ad67` diagnostic suite are `mm::alloc_frames_contiguous()` (`803.9 us` for a `2 MiB`-aligned 1-page allocation due to zeroing and freeing `2^order - n` surplus frames one by one, `docs/repairs/261031/mm.md` item 1) and `PageQueues::take_accessed()` harvesting PTE Accessed bits on non-reclaimable anonymous 4K pages (`106 us` vs `17 us`, `docs/repairs/261030/mm.md` item 2).
