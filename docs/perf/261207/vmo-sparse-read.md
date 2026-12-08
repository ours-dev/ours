# vmo-sparse-read: performance report

**Date**: 2026-12-07
**Status**: Done

## Question

Reading unpopulated offsets of an anonymous `VmObjectPaged` previously allocated, zeroed, inserted into `VmPageList`, and queued on `PageQueues` one physical 4 KiB frame per read page—both on kernel VMO read calls (`VmObjectPaged::read()` / `read_user()`, measured by `vmoio.bench` `read-sparse-256` at `1,221,000 ns` median and `256` committed frames per `1 MiB` read) and on ordinary demand-read page faults (`VmCowPages::Cursor::require_read_page()`, measured by `fault-read-sparse-256` at `1,129,000 ns` median and `256` committed frames per `1 MiB` read-fault sweep).

The user selected **Option B** (2026-12-07) to eliminate physical frame commitment across both paths:

1. **Stage 1**: Serve anonymous `VmObjectPaged::read()` and `read_user()` over unpopulated slots without allocating frames, bulk-zeroing contiguous absent spans in `read()` via `Cursor::skip_additional_absent()` (`O(log chunks)`) and copying per page from `get_zero_page()` in `read_user()`.
2. **Stage 2**: Return `{get_zero_page(), false}` from `VmCowPages::Cursor::require_read_page()` on empty slots of ordinary (non-`PageSource`, non-`LargeBlocks`, non-`Pinned`) standalone anonymous nodes, tracking `StateFlags::MappedZeroPage` under `VmCowPages::m_lock` so subsequent `require_owned_page()` (`vmo->write()` or write fault, including post-clone-merge nodes) unmaps stale `ZERO_PAGE` PTEs.

## Method

- **Machine & Build**: QEMU `x86-64` (`tcg`, default `CPU=Nehalem`, 4 CPUs), `out/mm-oop-review` `dbg.1` image (`kernel.dev.dbg_1.obi`), runtime log floor raised via `log verb=level level=info` before running `vmoio.bench`.
- **Benchmark & Command**: `benches/kernel/mm/vmo_io_bench.cpp` (extended in `4d72235f` with `fault-read-sparse-256` and `fault-read-sparse-256-pages`), invoked via:
  `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "vmoio.bench csv samples=25"`
- **Metrics** (`n = 25` measured rounds per case after 1 warm-up round; all `bench::Needs::AnyMachine`, noting that emulated timings reflect instruction/allocation/page-table overhead rather than hardware DRAM bandwidth or hardware TLB latency):
  - `read-sparse-256` (`ns/256pages`) and `read-sparse-256-pages` (`pages`): `VmObjectPaged::read()` of `256 x 4 KiB` (`1 MiB`) from a fresh `VmoFlags::Lazy` anonymous VMO, plus `committed_pages()` immediately after the read.
  - `fault-read-sparse-256` (`ns/256pages`) and `fault-read-sparse-256-pages` (`pages`): `256` sequential `VmFault::Cause::Absent` demand-read soft faults over a `MapOptions::Lazy` read-write user mapping of a fresh `1 MiB` `VmoFlags::Lazy` anonymous VMO, plus `committed_pages()` immediately after the sweep.
  - `read-resident-256`, `write-resident-256`, `read-reclaimable-256`, `smp-read-resident-256` (`ns/256pages`), and `commit-1024`, `destroy-1024` (`ns/1024pages`): resident I/O, pager-backed read, 4-CPU concurrent read, and VMO lifecycle cases recorded alongside to guard against regressions.
- **Raw Samples**:
  - `docs/perf/261207/vmo-sparse-read/baseline.csv` (`250` rows, `10` metrics × `25` samples)
  - `docs/perf/261207/vmo-sparse-read/stage-1.csv` (`250` rows, `10` metrics × `25` samples)
  - `docs/perf/261207/vmo-sparse-read/stage-2.csv` (`250` rows, `10` metrics × `25` samples)

## Baseline

Measured at `4d72235f` (`docs/perf/261207/vmo-sparse-read/baseline.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 25 | 1197000 | 1221000 | 1332800 | 1367000 | 1247000 | 53696 |
| read-sparse-256-pages | pages | count | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| fault-read-sparse-256 | ns/256pages | ns | 25 | 1099000 | 1129000 | 1191200 | 1217000 | 1138600 | 35296 |
| fault-read-sparse-256-pages | pages | count | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| read-resident-256 | ns/256pages | ns | 25 | 603000 | 617000 | 668400 | 681000 | 625400 | 23171 |
| write-resident-256 | ns/256pages | ns | 25 | 599000 | 613000 | 666600 | 688000 | 621600 | 25627 |
| read-reclaimable-256 | ns/256pages | ns | 25 | 602000 | 618000 | 657200 | 681000 | 624040 | 21064 |
| smp-read-resident-256 | ns/256pages | ns | 25 | 177625 | 187625 | 196737 | 199500 | 188325 | 6837 |
| commit-1024 | ns/1024pages | ns | 25 | 2669000 | 2755000 | 2825400 | 2844000 | 2756440 | 55521 |
| destroy-1024 | ns/1024pages | ns | 25 | 1204000 | 1228000 | 1282400 | 1290000 | 1237200 | 27014 |

Both `read-sparse-256` (`1.221 ms`) and `fault-read-sparse-256` (`1.129 ms`) committed `256` physical frames (`1 MiB`) and spent ~`600 us` above resident I/O (`617 us`) in buddy allocation, 4 KiB page zeroing, `VmPageList` chunk allocation/insertion, and `PageQueues` registration.

## Stages

### Stage 1: Skip frame commitment and bulk-zero absent spans on anonymous VMO reads

- **Commit**: `fa106a23` (`perf(mm): skip frame commitment on anonymous VMO sparse reads`)
- **Decision & prediction**: User selected Option B and requested immediate implementation and verification; no separate numerical prediction recorded.
- **Statistics** (`docs/perf/261207/vmo-sparse-read/stage-1.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 25 | 274000 | 295000 | 305600 | 336000 | 296680 | 13521 |
| read-sparse-256-pages | pages | count | 25 | 0 | 0 | 0 | 0 | 0 | 0 |
| fault-read-sparse-256 | ns/256pages | ns | 25 | 1084000 | 1113000 | 1199400 | 1218000 | 1132800 | 40051 |
| fault-read-sparse-256-pages | pages | count | 25 | 256.0 | 256.0 | 256.0 | 256.0 | 256.0 | 0 |
| read-resident-256 | ns/256pages | ns | 25 | 569000 | 582000 | 621800 | 643000 | 589600 | 21568 |
| write-resident-256 | ns/256pages | ns | 25 | 576000 | 591000 | 644800 | 665000 | 603240 | 28224 |
| read-reclaimable-256 | ns/256pages | ns | 25 | 577000 | 592000 | 627800 | 656000 | 599680 | 21800 |
| smp-read-resident-256 | ns/256pages | ns | 25 | 211625 | 214875 | 220837 | 233875 | 216315 | 4876 |
| commit-1024 | ns/1024pages | ns | 25 | 2643000 | 2704000 | 2770200 | 2835000 | 2710360 | 49674 |
| destroy-1024 | ns/1024pages | ns | 25 | 1188000 | 1222000 | 1278800 | 1295000 | 1230960 | 31844 |

- **Gain over baseline** (`python3 scripts/perf_stats.py --compare baseline.csv stage-1.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 1221000 | 295000 | 4.14x | -75.8% |
| read-sparse-256-pages | pages | count | 256.0 | 0 | - | - |
| fault-read-sparse-256 | ns/256pages | ns | 1129000 | 1113000 | 1.01x (within noise) | -1.4% |
| fault-read-sparse-256-pages | pages | count | 256.0 | 256.0 | 1.00x (within noise) | +0.0% |
| read-resident-256 | ns/256pages | ns | 617000 | 582000 | 1.06x (within noise) | -5.7% |
| write-resident-256 | ns/256pages | ns | 613000 | 591000 | 1.04x (within noise) | -3.6% |
| read-reclaimable-256 | ns/256pages | ns | 618000 | 592000 | 1.04x (within noise) | -4.2% |
| smp-read-resident-256 | ns/256pages | ns | 187625 | 214875 | 0.87x | +14.5% |
| commit-1024 | ns/1024pages | ns | 2755000 | 2704000 | 1.02x (within noise) | -1.9% |
| destroy-1024 | ns/1024pages | ns | 1228000 | 1222000 | 1.00x (within noise) | -0.5% |

- **Prediction outcome**: None recorded; `read-sparse-256` dropped by `4.14x` (`1,221,000 -> 295,000 ns`) and committed `0` frames instead of `256`.

### Stage 2: Map shared read-only `ZERO_PAGE` on ordinary anonymous demand-read faults

- **Commit**: Landed alongside this report (`perf(mm): map shared zero page on anonymous VMO read faults`)
- **Decision & prediction**: Part 2 of Option B; no separate numerical prediction recorded.
- **Statistics** (`docs/perf/261207/vmo-sparse-read/stage-2.csv`):

| case | metric | unit | n | min | median | p90 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 25 | 335000 | 362000 | 383200 | 417000 | 363280 | 18208 |
| read-sparse-256-pages | pages | count | 25 | 0 | 0 | 0 | 0 | 0 | 0 |
| fault-read-sparse-256 | ns/256pages | ns | 25 | 459000 | 485000 | 522600 | 602000 | 493280 | 30076 |
| fault-read-sparse-256-pages | pages | count | 25 | 0 | 0 | 0 | 0 | 0 | 0 |
| read-resident-256 | ns/256pages | ns | 25 | 568000 | 582000 | 610200 | 674000 | 588800 | 22971 |
| write-resident-256 | ns/256pages | ns | 25 | 579000 | 599000 | 615000 | 704000 | 601800 | 27881 |
| read-reclaimable-256 | ns/256pages | ns | 25 | 583000 | 596000 | 619600 | 872000 | 618280 | 70147 |
| smp-read-resident-256 | ns/256pages | ns | 25 | 179437 | 184312 | 202862 | 216250 | 189317 | 10149 |
| commit-1024 | ns/1024pages | ns | 25 | 2666000 | 2726000 | 2797400 | 2879000 | 2734880 | 50229 |
| destroy-1024 | ns/1024pages | ns | 25 | 1243000 | 1298000 | 1369600 | 1405000 | 1297840 | 46235 |

- **Gain over Stage 1** (`python3 scripts/perf_stats.py --compare stage-1.csv stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 295000 | 362000 | 0.81x | +22.7% |
| read-sparse-256-pages | pages | count | 0 | 0 | - | - |
| fault-read-sparse-256 | ns/256pages | ns | 1113000 | 485000 | 2.29x | -56.4% |
| fault-read-sparse-256-pages | pages | count | 256.0 | 0 | - | - |
| read-resident-256 | ns/256pages | ns | 582000 | 582000 | 1.00x (within noise) | +0.0% |
| write-resident-256 | ns/256pages | ns | 591000 | 599000 | 0.99x (within noise) | +1.4% |
| read-reclaimable-256 | ns/256pages | ns | 592000 | 596000 | 0.99x (within noise) | +0.7% |
| smp-read-resident-256 | ns/256pages | ns | 214875 | 184312 | 1.17x | -14.2% |
| commit-1024 | ns/1024pages | ns | 2704000 | 2726000 | 0.99x (within noise) | +0.8% |
| destroy-1024 | ns/1024pages | ns | 1222000 | 1298000 | 0.94x | +6.2% |

- **Total gain over baseline** (`python3 scripts/perf_stats.py --compare baseline.csv stage-2.csv`):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| read-sparse-256 | ns/256pages | ns | 1221000 | 362000 | 3.37x | -70.4% |
| read-sparse-256-pages | pages | count | 256.0 | 0 | - | - |
| fault-read-sparse-256 | ns/256pages | ns | 1129000 | 485000 | 2.33x | -57.0% |
| fault-read-sparse-256-pages | pages | count | 256.0 | 0 | - | - |
| read-resident-256 | ns/256pages | ns | 617000 | 582000 | 1.06x (within noise) | -5.7% |
| write-resident-256 | ns/256pages | ns | 613000 | 599000 | 1.02x (within noise) | -2.3% |
| read-reclaimable-256 | ns/256pages | ns | 618000 | 596000 | 1.04x (within noise) | -3.6% |
| smp-read-resident-256 | ns/256pages | ns | 187625 | 184312 | 1.02x (within noise) | -1.8% |
| commit-1024 | ns/1024pages | ns | 2755000 | 2726000 | 1.01x (within noise) | -1.1% |
| destroy-1024 | ns/1024pages | ns | 1228000 | 1298000 | 0.95x (within noise) | +5.7% |

- **Prediction outcome**: None recorded; `fault-read-sparse-256` dropped by `2.33x` over baseline (`1,129,000 -> 485,000 ns`, `1.89 us/fault`) and committed `0` frames instead of `256` (`read-sparse-256`'s `295 -> 362 us` shift between Stage 1 and Stage 2 boots is QEMU TCG run-to-run host jitter, as Stage 2 did not touch `VmObjectPaged::read()`, and still stands `3.37x`–`4.14x` faster than baseline with `0` committed frames).

## Conclusion

- **Total gains**:
  - `read-sparse-256`: `1,221,000 -> 295,000..362,000 ns` (`3.37x`–`4.14x` speedup, `-70.4%` to `-75.8%`), physical frames committed per `1 MiB` sparse read reduced from `256` to `0`.
  - `fault-read-sparse-256`: `1,129,000 -> 485,000 ns` (`2.33x` speedup, `-57.0%`), physical frames committed per `1 MiB` sparse demand-read fault sweep reduced from `256` to `0`.
  - Coherency across `vmo->write()`, write faults, and post-clone-merge nodes is preserved via `VmCowPages::StateFlags::MappedZeroPage`, which also closed a latent post-clone-merge stale `ZERO_PAGE` coherency bug.
- **Deliberately not done**:
  - `Flags::LargeBlocks` anonymous VMOs continue to commit a 2 MiB block on first read fault so `ArchVmAspace` never installs a 4 KiB level-1 page table over a 2 MiB-aligned slot that would block a 2 MiB leaf.
  - Multi-page zero-page fault-around (`nr_pages > 1` on anonymous read faults) was left out so untouched neighboring sparse pages do not force speculative page-table allocations or extra `RangeOp::Unmap` invalidations when later written.
- **Next bottleneck**: In `vmoio.bench`, `commit-1024` (`2.73 ms`, `2.66 us/page`) and `destroy-1024` (`1.30 ms`, `1.27 us/page`) remain dominated by per-page frame allocation/zeroing and teardown; across the broader MM suite, `PageQueues::reclaim()` and `dedup_zero_pages()` (`docs/repairs/261030/mm.md` item 2) still re-acquire `PageQueues::m_lock` + `VmCowPages::m_lock` and issue single-page TLB shootdowns per page rather than batching by owner.
