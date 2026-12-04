# libc-string: performance report

**Date**: 2026-12-04
**Status**: Done

## Question

Diagnostic memory-management benchmarks (`vmoio.bench` and `tlbshootdown.bench`, commit `3019ad67`) revealed that runtime-sized `memcpy`, `memmove`, and `memset` dominated VMO read/write, local copy-on-write page faults, and small metadata initialization across the kernel (`docs/repairs/261005/libc.md`, item 1): reading `1 MiB` (`256` already-committed pages) via `vmo->read()` took `3,326 us` (`~13.0 us/page`), slower than allocating and page-zeroing `4 MiB` (`1,024` pages) in `commit_range()` (`2,683 us`). Because every target toolchain builds with `-ffreestanding` (implying `-fno-builtin`) and `system/lib/libc/src/string_impl.cpp` builds with `-fno-builtin`, every runtime-sized `std::memcpy`, `std::memmove`, and `std::memset` fell back to `ours::libc`'s byte-at-a-time loops (`4,096` byte loads, stores, and loop branches per `4 KiB` page).

Given two implementation paths — (1) wiring the repository's boot-time `code_patching` library through `physboot` so x86 kernels run `< 32B` register fast paths plus boot-patched `rep movsq`/`rep stosq` vs ERMS `rep movsb`/`rep stosb` alongside an 8-byte word-wide portable `ours::libc` fallback for `phys`, userspace, RISC-V, and host tests, or (2) shipping static x86 `rep movsq`/`rep stosq` without boot-time patching — the user chose Option 1 so CPU-dependent instruction selection goes through `code_patching`.

## Method

- **Machine and build**: QEMU `x86_64` (`tcg` software emulation on Apple Silicon host, `4` vCPUs, `512 MiB` RAM), `out/mm-oop-review` (`dbg.1` kernel image), with runtime serial log floor raised to `info` (`log verb=level level=info`) before measurement so `KERNEL_DEBUG_LEVEL=1` trace logging in `mm::free_frames()` does not inject UART port-I/O latency.
- **CPU models tested**:
  - Default `CPU=Nehalem` (`CPUID.7:EBX[9]` ERMS = `0`): `physboot` logs `[info] physboot: applied 0 of 2 code patch(es)`, leaving `x86_memcpy_large` (`rep movsq` + overlapping 8-byte tail) and `x86_memset_large` (`rep stosq` + overlapping 8-byte tail) in place.
  - `CPU=Haswell` (`CPUID.7:EBX[9]` ERMS = `1`): `physboot` logs `[info] physboot: applied 2 of 2 code patch(es)`, patching `x86_memcpy_large` and `x86_memset_large` in place before sealing RX kernel mappings to `rep movsb` and `rep stosb`.
- **Commands**: `vmoio.bench csv samples=25` and `tlbshootdown.bench csv samples=25` via `scripts/kshell_run.py` (`25` samples per case, `3` warmup iterations inside `bench::Run`).
- **Hardware vs emulator caveat**: All metrics in `vmoio.bench` and `tlbshootdown.bench` run with `needs_hardware = false` (`machine: emulated` reported in log). Under QEMU TCG, guest virtual time advances with translated instruction blocks rather than superscalar microarchitectural cache-line coalescing; in particular, QEMU TCG emulates `rep movsb` as a literal `1`-byte loop (`4,096` iterations per page) even when the emulated CPUID advertises `ERMS`, whereas real Ivy Bridge/Haswell+ hardware executes ERMS `rep movsb` via `32B`/`64B` cache-line microcode stores. Bare-metal ERMS throughput therefore requires hardware measurement (`bench::Run` hardware note).
- **Raw sample files**:
  - `docs/perf/261204/libc-string/baseline.csv` — commit `3019ad67` (`Nehalem`, byte-at-a-time `string_impl.cpp`)
  - `docs/perf/261204/libc-string/stage1-word.csv` — commit `e114dc63` (`Nehalem`, 8-byte word-wide 32B-unrolled `string_impl.cpp`)
  - `docs/perf/261204/libc-string/stage2-x86-movsq.csv` — Stage 2 on `CPU=Nehalem` (unpatched `rep movsq`/`rep stosq` + `< 32B` register fast paths)
  - `docs/perf/261204/libc-string/stage2-x86-erms.csv` — Stage 2 on `CPU=Haswell` (boot-patched `rep movsb`/`rep stosb` + `< 32B` register fast paths under TCG)

## Baseline

Raw samples: `docs/perf/261204/libc-string/baseline.csv` (`python3 scripts/perf_stats.py docs/perf/261204/libc-string/baseline.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| smp-unmap-1 | ns/unmap | ns | 25 | 25000 | 42000 | 52600 | 83000 | 41920 | 12858 |
| smp-unmap-16 | ns/unmap | ns | 25 | 24000 | 40000 | 96600 | 147000 | 49920 | 30477 |
| smp-unmap-64 | ns/unmap | ns | 25 | 29000 | 41000 | 59000 | 185000 | 49480 | 30146 |
| smp-unmap-256 | ns/unmap | ns | 25 | 64000 | 77000 | 90800 | 103000 | 77520 | 9653 |
| smp-unmap-1024 | ns/unmap | ns | 25 | 205000 | 232000 | 271600 | 455000 | 243000 | 48945 |
| smp-clone-1map | ns/clone | ns | 25 | 54000 | 70000 | 101200 | 124000 | 76560 | 16776 |
| smp-clone-4map | ns/clone | ns | 25 | 146000 | 178000 | 210400 | 311000 | 184880 | 33826 |
| smp-clone-8map | ns/clone | ns | 25 | 266000 | 302000 | 457000 | 969000 | 353280 | 148826 |
| local-cow-remap-64 | ns/fault | ns | 25 | 19125 | 20718 | 22302 | 26156 | 20946 | 1508 |
| smp-cow-remap-64 | ns/fault | ns | 25 | 75703 | 82625 | 86709 | 88640 | 82578 | 3720 |
| vma-map-anywhere-16 | ns/pair | ns | 25 | 9250 | 9500 | 10246 | 10562 | 9661 | 394.6 |
| vma-map-anywhere-512 | ns/pair | ns | 25 | 16843 | 17875 | 18787 | 19750 | 17849 | 777.5 |
| vma-map-commit-64 | ns/map | ns | 25 | 20000 | 21000 | 29600 | 31000 | 23280 | 3657 |
| read-sparse-256 | ns/256pages | ns | 25 | 3830000 | 4004000 | 4175800 | 4213000 | 4015280 | 119277 |
| read-sparse-256-pages | pages | count | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| read-resident-256 | ns/256pages | ns | 25 | 3207000 | 3326000 | 3472800 | 3522000 | 3344960 | 95242 |
| write-resident-256 | ns/256pages | ns | 25 | 3201000 | 3333000 | 3472000 | 3516000 | 3347880 | 94384 |
| read-reclaimable-256 | ns/256pages | ns | 25 | 3223000 | 3356000 | 3503600 | 3512000 | 3366480 | 95178 |
| smp-read-resident-256 | ns/256pages | ns | 25 | 914375 | 927250 | 942737 | 952750 | 929405 | 9608 |
| commit-1024 | ns/1024pages | ns | 25 | 2613000 | 2683000 | 2809600 | 2858000 | 2712480 | 73476 |
| destroy-1024 | ns/1024pages | ns | 25 | 1185000 | 1222000 | 1294400 | 1316000 | 1235600 | 39679 |

In the baseline, `commit-1024` (`1,024` pages = `4 MiB`) takes `2,683 us` (`~2.62 us/page`) because `arch_zero_page()` already uses an assembly zeroing loop, whereas `read-resident-256` and `write-resident-256` (`256` pages = `1 MiB`) take `3,326 us` and `3,333 us` (`~13.0 us/page`) because `VmObjectPaged` copies each `4 KiB` chunk with `std::memcpy`, hitting the byte loop in `string_impl.cpp`. That same `~13 us/page` byte-copy tax accounts for over `60%` of `local-cow-remap-64` (`20.72 us/fault`), while `std::memset` zeroing inside slab/object setup accounts for half of `vma-map-anywhere-16` (`9.50 us/pair`).

## Stages

### Stage 1: Widen generic `ours::libc` string routines to 8-byte words

- **Commit**: `e114dc63` (`perf(libc): widen generic memcpy, memmove, and memset to 8-byte words`)
- **Decision and prediction**: Chosen as Step 1 of Option 1 so `phys`, userspace, RISC-V, and host builds share a fast portable implementation. No separate numerical prediction was recorded for this mechanical step (`None`).
- **Stage 1 statistics** (`docs/perf/261204/libc-string/stage1-word.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 25 | 1082000 | 1134000 | 1232600 | 1285000 | 1160120 | 58925 |
| read-sparse-256-pages | pages | count | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| read-resident-256 | ns/256pages | ns | 25 | 496000 | 510000 | 562400 | 685000 | 523080 | 39406 |
| write-resident-256 | ns/256pages | ns | 25 | 495000 | 499000 | 548400 | 592000 | 511040 | 24999 |
| read-reclaimable-256 | ns/256pages | ns | 25 | 502000 | 517000 | 558600 | 601000 | 523640 | 26605 |
| smp-read-resident-256 | ns/256pages | ns | 25 | 158562 | 162062 | 179675 | 186750 | 166057 | 8182 |
| commit-1024 | ns/1024pages | ns | 25 | 2692000 | 2753000 | 2823400 | 2884000 | 2760360 | 58362 |
| destroy-1024 | ns/1024pages | ns | 25 | 1171000 | 1195000 | 1305200 | 1322000 | 1217960 | 49940 |
| smp-unmap-1 | ns/unmap | ns | 25 | 20000 | 38000 | 66200 | 81000 | 42640 | 16464 |
| smp-unmap-16 | ns/unmap | ns | 25 | 21000 | 38000 | 51400 | 159000 | 42160 | 26542 |
| smp-unmap-64 | ns/unmap | ns | 25 | 29000 | 41000 | 59000 | 200000 | 48720 | 32850 |
| smp-unmap-256 | ns/unmap | ns | 25 | 64000 | 76000 | 84200 | 89000 | 76720 | 6580 |
| smp-unmap-1024 | ns/unmap | ns | 25 | 208000 | 229000 | 244800 | 291000 | 231680 | 16051 |
| smp-clone-1map | ns/clone | ns | 25 | 55000 | 67000 | 82400 | 102000 | 70840 | 10792 |
| smp-clone-4map | ns/clone | ns | 25 | 143000 | 173000 | 195800 | 509000 | 195240 | 83267 |
| smp-clone-8map | ns/clone | ns | 25 | 254000 | 304000 | 406200 | 727000 | 328920 | 96752 |
| local-cow-remap-64 | ns/fault | ns | 25 | 7546 | 7640 | 8240 | 9015 | 7871 | 393.7 |
| smp-cow-remap-64 | ns/fault | ns | 25 | 59140 | 66843 | 72053 | 79781 | 66471 | 5438 |
| vma-map-anywhere-16 | ns/pair | ns | 25 | 4609 | 4718 | 5084 | 5515 | 4810 | 235.1 |
| vma-map-anywhere-512 | ns/pair | ns | 25 | 12218 | 12375 | 12884 | 13828 | 12508 | 433.5 |
| vma-map-commit-64 | ns/map | ns | 25 | 15000 | 18000 | 23200 | 26000 | 18800 | 3000 |

- **Gain over baseline** (`python3 scripts/perf_stats.py --compare docs/perf/261204/libc-string/baseline.csv docs/perf/261204/libc-string/stage1-word.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| smp-unmap-1 | ns/unmap | ns | 42000 | 38000 | 1.11x (within noise) | -9.5% |
| smp-unmap-16 | ns/unmap | ns | 40000 | 38000 | 1.05x (within noise) | -5.0% |
| smp-unmap-64 | ns/unmap | ns | 41000 | 41000 | 1.00x (within noise) | +0.0% |
| smp-unmap-256 | ns/unmap | ns | 77000 | 76000 | 1.01x (within noise) | -1.3% |
| smp-unmap-1024 | ns/unmap | ns | 232000 | 229000 | 1.01x (within noise) | -1.3% |
| smp-clone-1map | ns/clone | ns | 70000 | 67000 | 1.04x (within noise) | -4.3% |
| smp-clone-4map | ns/clone | ns | 178000 | 173000 | 1.03x (within noise) | -2.8% |
| smp-clone-8map | ns/clone | ns | 302000 | 304000 | 0.99x (within noise) | +0.7% |
| local-cow-remap-64 | ns/fault | ns | 20718 | 7640 | 2.71x | -63.1% |
| smp-cow-remap-64 | ns/fault | ns | 82625 | 66843 | 1.24x | -19.1% |
| vma-map-anywhere-16 | ns/pair | ns | 9500 | 4718 | 2.01x | -50.3% |
| vma-map-anywhere-512 | ns/pair | ns | 17875 | 12375 | 1.44x | -30.8% |
| vma-map-commit-64 | ns/map | ns | 21000 | 18000 | 1.17x (within noise) | -14.3% |
| read-sparse-256 | ns/256pages | ns | 4004000 | 1134000 | 3.53x | -71.7% |
| read-sparse-256-pages | pages | count | 256.0 | 256.0 | 1.00x (within noise) | +0.0% |
| read-resident-256 | ns/256pages | ns | 3326000 | 510000 | 6.52x | -84.7% |
| write-resident-256 | ns/256pages | ns | 3333000 | 499000 | 6.68x | -85.0% |
| read-reclaimable-256 | ns/256pages | ns | 3356000 | 517000 | 6.49x | -84.6% |
| smp-read-resident-256 | ns/256pages | ns | 927250 | 162062 | 5.72x | -82.5% |
| commit-1024 | ns/1024pages | ns | 2683000 | 2753000 | 0.97x (within noise) | +2.6% |
| destroy-1024 | ns/1024pages | ns | 1222000 | 1195000 | 1.02x (within noise) | -2.2% |

### Stage 2: Boot-patched x86 strong `memcpy`, `memmove`, and `memset` overrides

- **Commits**: `2587c816` (`feat(phys): apply kernel code-patching metadata in physboot`) plus this commit (`perf(x86,libc): add boot-patched x86 memcpy and memset strong overrides`)
- **Decision and prediction**: User chose Option 1 — implement x86 kernel overrides with boot-time `code_patching` (`rep movsq`/`rep stosq` default on non-ERMS CPUs, patched to `rep movsb`/`rep stosb` when `CPUID` advertises `ERMS`, with `< 32B` overlapping register fast paths so short copies/zeros skip `rep` startup). No prior numerical prediction (`None`).
- **Stage 2a statistics (`CPU=Nehalem`, unpatched `rep movsq`/`rep stosq`)** (`docs/perf/261204/libc-string/stage2-x86-movsq.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 25 | 1182000 | 1351000 | 1477800 | 1653000 | 1352640 | 118208 |
| read-sparse-256-pages | pages | count | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| read-resident-256 | ns/256pages | ns | 25 | 580000 | 603000 | 670200 | 698000 | 615200 | 32402 |
| write-resident-256 | ns/256pages | ns | 25 | 580000 | 594000 | 649400 | 657000 | 604440 | 25244 |
| read-reclaimable-256 | ns/256pages | ns | 25 | 583000 | 617000 | 701800 | 880000 | 633440 | 74657 |
| smp-read-resident-256 | ns/256pages | ns | 25 | 218562 | 228687 | 249150 | 254687 | 232730 | 11154 |
| commit-1024 | ns/1024pages | ns | 25 | 2815000 | 2901000 | 3139200 | 3250000 | 2957680 | 128199 |
| destroy-1024 | ns/1024pages | ns | 25 | 1265000 | 1291000 | 1458600 | 1585000 | 1333720 | 85589 |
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

- **Stage 2a gain over baseline** (`python3 scripts/perf_stats.py --compare docs/perf/261204/libc-string/baseline.csv docs/perf/261204/libc-string/stage2-x86-movsq.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| smp-unmap-1 | ns/unmap | ns | 42000 | 45000 | 0.93x (within noise) | +7.1% |
| smp-unmap-16 | ns/unmap | ns | 40000 | 39000 | 1.03x (within noise) | -2.5% |
| smp-unmap-64 | ns/unmap | ns | 41000 | 43000 | 0.95x (within noise) | +4.9% |
| smp-unmap-256 | ns/unmap | ns | 77000 | 92000 | 0.84x (within noise) | +19.5% |
| smp-unmap-1024 | ns/unmap | ns | 232000 | 243000 | 0.95x (within noise) | +4.7% |
| smp-clone-1map | ns/clone | ns | 70000 | 68000 | 1.03x (within noise) | -2.9% |
| smp-clone-4map | ns/clone | ns | 178000 | 174000 | 1.02x (within noise) | -2.2% |
| smp-clone-8map | ns/clone | ns | 302000 | 321000 | 0.94x (within noise) | +6.3% |
| local-cow-remap-64 | ns/fault | ns | 20718 | 8281 | 2.50x | -60.0% |
| smp-cow-remap-64 | ns/fault | ns | 82625 | 69859 | 1.18x | -15.5% |
| vma-map-anywhere-16 | ns/pair | ns | 9500 | 4843 | 1.96x | -49.0% |
| vma-map-anywhere-512 | ns/pair | ns | 17875 | 12500 | 1.43x | -30.1% |
| vma-map-commit-64 | ns/map | ns | 21000 | 17000 | 1.24x (within noise) | -19.0% |
| read-sparse-256 | ns/256pages | ns | 4004000 | 1351000 | 2.96x | -66.3% |
| read-sparse-256-pages | pages | count | 256.0 | 256.0 | 1.00x (within noise) | +0.0% |
| read-resident-256 | ns/256pages | ns | 3326000 | 603000 | 5.52x | -81.9% |
| write-resident-256 | ns/256pages | ns | 3333000 | 594000 | 5.61x | -82.2% |
| read-reclaimable-256 | ns/256pages | ns | 3356000 | 617000 | 5.44x | -81.6% |
| smp-read-resident-256 | ns/256pages | ns | 927250 | 228687 | 4.05x | -75.3% |
| commit-1024 | ns/1024pages | ns | 2683000 | 2901000 | 0.92x (within noise) | +8.1% |
| destroy-1024 | ns/1024pages | ns | 1222000 | 1291000 | 0.95x (within noise) | +5.6% |

- **Stage 2a gain over Stage 1** (`python3 scripts/perf_stats.py --compare docs/perf/261204/libc-string/stage1-word.csv docs/perf/261204/libc-string/stage2-x86-movsq.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 1134000 | 1351000 | 0.84x | +19.1% |
| read-sparse-256-pages | pages | count | 256.0 | 256.0 | 1.00x (within noise) | +0.0% |
| read-resident-256 | ns/256pages | ns | 510000 | 603000 | 0.85x | +18.2% |
| write-resident-256 | ns/256pages | ns | 499000 | 594000 | 0.84x | +19.0% |
| read-reclaimable-256 | ns/256pages | ns | 517000 | 617000 | 0.84x | +19.3% |
| smp-read-resident-256 | ns/256pages | ns | 162062 | 228687 | 0.71x | +41.1% |
| commit-1024 | ns/1024pages | ns | 2753000 | 2901000 | 0.95x (within noise) | +5.4% |
| destroy-1024 | ns/1024pages | ns | 1195000 | 1291000 | 0.93x (within noise) | +8.0% |
| smp-unmap-1 | ns/unmap | ns | 38000 | 45000 | 0.84x (within noise) | +18.4% |
| smp-unmap-16 | ns/unmap | ns | 38000 | 39000 | 0.97x (within noise) | +2.6% |
| smp-unmap-64 | ns/unmap | ns | 41000 | 43000 | 0.95x (within noise) | +4.9% |
| smp-unmap-256 | ns/unmap | ns | 76000 | 92000 | 0.83x (within noise) | +21.1% |
| smp-unmap-1024 | ns/unmap | ns | 229000 | 243000 | 0.94x (within noise) | +6.1% |
| smp-clone-1map | ns/clone | ns | 67000 | 68000 | 0.99x (within noise) | +1.5% |
| smp-clone-4map | ns/clone | ns | 173000 | 174000 | 0.99x (within noise) | +0.6% |
| smp-clone-8map | ns/clone | ns | 304000 | 321000 | 0.95x (within noise) | +5.6% |
| local-cow-remap-64 | ns/fault | ns | 7640 | 8281 | 0.92x (within noise) | +8.4% |
| smp-cow-remap-64 | ns/fault | ns | 66843 | 69859 | 0.96x (within noise) | +4.5% |
| vma-map-anywhere-16 | ns/pair | ns | 4718 | 4843 | 0.97x (within noise) | +2.6% |
| vma-map-anywhere-512 | ns/pair | ns | 12375 | 12500 | 0.99x (within noise) | +1.0% |
| vma-map-commit-64 | ns/map | ns | 18000 | 17000 | 1.06x (within noise) | -5.6% |

- **Stage 2b statistics (`CPU=Haswell`, ERMS-patched `rep movsb`/`rep stosb` under QEMU TCG)** (`docs/perf/261204/libc-string/stage2-x86-erms.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 25 | 4455000 | 4616000 | 4758400 | 5019000 | 4615600 | 122164 |
| read-sparse-256-pages | pages | count | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| read-resident-256 | ns/256pages | ns | 25 | 3855000 | 3979000 | 4017600 | 4076000 | 3958720 | 61540 |
| write-resident-256 | ns/256pages | ns | 25 | 3853000 | 3924000 | 4019600 | 4068000 | 3942520 | 60706 |
| read-reclaimable-256 | ns/256pages | ns | 25 | 3867000 | 3961000 | 4031400 | 4062000 | 3952720 | 60451 |
| smp-read-resident-256 | ns/256pages | ns | 25 | 1386250 | 1403125 | 1423600 | 1443250 | 1407942 | 14881 |
| commit-1024 | ns/1024pages | ns | 25 | 2664000 | 2748000 | 2876600 | 3182000 | 2769440 | 110241 |
| destroy-1024 | ns/1024pages | ns | 25 | 1195000 | 1262000 | 1333000 | 1382000 | 1264200 | 53581 |
| smp-unmap-1 | ns/unmap | ns | 25 | 14000 | 34000 | 61800 | 93000 | 38640 | 17170 |
| smp-unmap-16 | ns/unmap | ns | 25 | 23000 | 42000 | 65800 | 99000 | 46600 | 17861 |
| smp-unmap-64 | ns/unmap | ns | 25 | 25000 | 39000 | 53600 | 63000 | 40840 | 9590 |
| smp-unmap-256 | ns/unmap | ns | 25 | 60000 | 75000 | 89000 | 128000 | 76480 | 14975 |
| smp-unmap-1024 | ns/unmap | ns | 25 | 207000 | 221000 | 242200 | 278000 | 225600 | 15256 |
| smp-clone-1map | ns/clone | ns | 25 | 51000 | 66000 | 80200 | 166000 | 70480 | 21977 |
| smp-clone-4map | ns/clone | ns | 25 | 133000 | 165000 | 182200 | 509000 | 179440 | 73747 |
| smp-clone-8map | ns/clone | ns | 25 | 257000 | 308000 | 413800 | 628000 | 329080 | 94613 |
| local-cow-remap-64 | ns/fault | ns | 25 | 21046 | 22500 | 23609 | 24406 | 22433 | 927.9 |
| smp-cow-remap-64 | ns/fault | ns | 25 | 77390 | 83953 | 88249 | 90046 | 83763 | 3328 |
| vma-map-anywhere-16 | ns/pair | ns | 25 | 4718 | 4875 | 5350 | 5593 | 4958 | 229.0 |
| vma-map-anywhere-512 | ns/pair | ns | 25 | 12156 | 12531 | 13015 | 14046 | 12611 | 442.5 |
| vma-map-commit-64 | ns/map | ns | 25 | 15000 | 19000 | 22600 | 26000 | 18880 | 2906 |

- **Stage 2b vs Stage 2a (`CPU=Haswell` ERMS vs `CPU=Nehalem` `rep movsq` under QEMU TCG)** (`python3 scripts/perf_stats.py --compare docs/perf/261204/libc-string/stage2-x86-movsq.csv docs/perf/261204/libc-string/stage2-x86-erms.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 1351000 | 4616000 | 0.29x | +241.7% |
| read-sparse-256-pages | pages | count | 256.0 | 256.0 | 1.00x (within noise) | +0.0% |
| read-resident-256 | ns/256pages | ns | 603000 | 3979000 | 0.15x | +559.9% |
| write-resident-256 | ns/256pages | ns | 594000 | 3924000 | 0.15x | +560.6% |
| read-reclaimable-256 | ns/256pages | ns | 617000 | 3961000 | 0.16x | +542.0% |
| smp-read-resident-256 | ns/256pages | ns | 228687 | 1403125 | 0.16x | +513.6% |
| commit-1024 | ns/1024pages | ns | 2901000 | 2748000 | 1.06x (within noise) | -5.3% |
| destroy-1024 | ns/1024pages | ns | 1291000 | 1262000 | 1.02x (within noise) | -2.2% |
| smp-unmap-1 | ns/unmap | ns | 45000 | 34000 | 1.32x (within noise) | -24.4% |
| smp-unmap-16 | ns/unmap | ns | 39000 | 42000 | 0.93x (within noise) | +7.7% |
| smp-unmap-64 | ns/unmap | ns | 43000 | 39000 | 1.10x (within noise) | -9.3% |
| smp-unmap-256 | ns/unmap | ns | 92000 | 75000 | 1.23x (within noise) | -18.5% |
| smp-unmap-1024 | ns/unmap | ns | 243000 | 221000 | 1.10x (within noise) | -9.1% |
| smp-clone-1map | ns/clone | ns | 68000 | 66000 | 1.03x (within noise) | -2.9% |
| smp-clone-4map | ns/clone | ns | 174000 | 165000 | 1.05x (within noise) | -5.2% |
| smp-clone-8map | ns/clone | ns | 321000 | 308000 | 1.04x (within noise) | -4.0% |
| local-cow-remap-64 | ns/fault | ns | 8281 | 22500 | 0.37x | +171.7% |
| smp-cow-remap-64 | ns/fault | ns | 69859 | 83953 | 0.83x | +20.2% |
| vma-map-anywhere-16 | ns/pair | ns | 4843 | 4875 | 0.99x (within noise) | +0.7% |
| vma-map-anywhere-512 | ns/pair | ns | 12500 | 12531 | 1.00x (within noise) | +0.2% |
| vma-map-commit-64 | ns/map | ns | 17000 | 19000 | 0.89x (within noise) | +11.8% |

- **Why Stage 2a and Stage 2b differ under TCG vs real hardware**:
  - Under QEMU TCG (`machine: emulated`), `rep movsq` translates into a `1`-quadword-per-branch JIT loop (`512` iterations per `4 KiB`), whereas Stage 1's `4 x 8`-byte unrolled C++ loop updates pointers and branches once per `32` bytes (`128` iterations per `4 KiB`), giving Stage 1 a `~15%` edge under pure JIT translation (`510 us` vs `603 us`), while `< 32B` operations (`vma-map-anywhere-16` at `4,843 ns` vs `4,718 ns`) match within noise.
  - When `CPU=Haswell` is requested under QEMU TCG, QEMU sets `CPUID.7:EBX[9]` (`ERMS`) so `physboot` patches the kernel to `rep movsb`/`rep stosb`, **proving the boot patch took effect in the running instruction stream**: `4 KiB` copies jump by `6.6x` (`603 us` -> `3,979 us`) because TCG emulates `rep movsb` one byte per iteration (`4,096` iterations vs `512` for `rep movsq`), while `< 32B` paths (`vma-map-anywhere-16` at `4,875 ns`, `vma-map-anywhere-512` at `12,531 ns`) stay unchanged (`0.99x`/`1.00x`) because `< 32B` executes the unpatched overlapping-register fast path. On real Ivy Bridge/Haswell+ or KVM hardware, microcode coalesces ERMS `rep movsb` into cache-line stores rather than `4,096` byte stores; on the repository's default QEMU CPU (`Nehalem`), `ERMS` is absent and the fast `rep movsq`/`rep stosq` sequence runs (`5.52x`–`5.61x` faster than baseline).

## Conclusion

- **Total gain on the default build (`CPU=Nehalem`)**:
  - `read-resident-256`: `3,326 us` -> `603 us` (**`5.52x`**, `-81.9%`) in the x86 kernel (`510 us`, **`6.52x`** in generic `ours::libc` for `phys`/userspace/RISC-V).
  - `write-resident-256`: `3,333 us` -> `594 us` (**`5.61x`**, `-82.2%`).
  - `read-reclaimable-256`: `3,356 us` -> `617 us` (**`5.44x`**, `-81.6%`).
  - `smp-read-resident-256`: `927 us` -> `229 us` (**`4.05x`**, `-75.3%`).
  - `local-cow-remap-64`: `20,718 ns/fault` -> `8,281 ns/fault` (**`2.50x`**, `-60.0%`).
  - `vma-map-anywhere-16`: `9,500 ns/pair` -> `4,843 ns/pair` (**`1.96x`**, `-49.0%`).
- **What was deliberately not done**: SSE/AVX vector copy/zeroing in the kernel (forbidden by `-mno-sse`), and FSRM (`CPUID.7:EDX[4]`) patching of the `< 32B` fast path (overlapping general-purpose register loads/stores execute in `2`–`4` instructions without `rep` microcode startup on every x86-64 core).
- **What the numbers say about the next bottleneck**: With the page-copy tax reduced from `~13 us` to `~2.3 us`, `local-cow-remap-64` is down to `8.28 us/fault`, exposing the `~61.6 us` SMP gap between `local-cow-remap-64` (`8.28 us`) and `smp-cow-remap-64` (`69.86 us`), alongside the unbounded `invlpg` loop in `smp-unmap-1024` (`243 us`) and per-mapping IPIs in `smp-clone-8map` (`321 us`). The next performance bottleneck is SMP TLB shootdown batching/thresholding and in-place PTE replacement in `VmMapping::remap_locked()`.
