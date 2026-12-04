# mm changes

## Walk existing ancestor pages instead of every window offset in `VmCowPages` clone and teardown (2026-12-04)

**Files**
- `kernel/mm/include/ours/mm/vm_cow_pages.hpp` — declare `is_shadowed_below_locked(u64 leaf_offset, VmCowPages const *ancestor)`
- `kernel/mm/vm_cow_pages.cpp` — implement `is_shadowed_below_locked()` with `m_pages.is_empty()` short-circuit, rewrite `release_viewed_pages_locked()` to walk hidden ancestor `VmPageList` ranges top-down via `remove_in_range()` (stack-bounded with zero heap allocation), and rewrite `create_clone_locked()`'s share-count pass to walk hidden ancestor `VmPageList` ranges via `for_each_in_range()`
- `benches/kernel/mm/cow_clone_bench.cpp` — add `cowclone.bench` measuring `sparse-16m-clone`, `sparse-16m-destroy`, `sparse-64m-destroy`, and `dense-256-destroy`
- `benches/kernel/mm/BUILD.gn` — register `cow-clone-bench` kernel source_set
- `benches/kernel/BUILD.gn` — link `mm:cow-clone-bench` into `//benches/kernel:commands`
- `docs/perf/261204/cow-sparse-walk.md` — performance report with baseline and stage-1 CSV samples in `docs/perf/261204/cow-sparse-walk/`
- `docs/repairs/260930/mm.md` — delete resolved repair item 1 (last remaining item in the file)

**Symptom**
Creating or destroying a clone leaf over a large sparse window held the shared `HierarchyState` mutex for milliseconds (`sparse-64m-destroy`: 1,530 us for only 16 committed pages) because both `create_clone_locked()` and `release_viewed_pages_locked()` probed every 4 KiB offset in `[0, m_parent_limit)`.

**Cause**
Both functions looped page-by-page from `0` to `m_parent_limit` calling `find_content()`, doing $O(\text{window\_pages} \times \text{depth})$ B-tree lookups even when almost all offsets in the window were empty holes.

**Change**
Replaced both per-offset loops with ancestor `VmPageList` range walks that touch only pages actually stored in each hidden ancestor's visible window. In `release_viewed_pages_locked()`, ancestors are processed strictly top-down (furthest ancestor first, down to `m_parent`) using a 32-entry stack buffer with a zero-allocation top-down batch fallback for deeper chains, so freeing a last-viewer page from a nearer hidden ancestor never unshadows a page in a higher ancestor before the higher ancestor is inspected:

```cpp
// kernel/mm/vm_cow_pages.cpp
window.node->m_pages.remove_in_range(
    first, last, [&](PgOff const idx, VmPageOrMarker &slot) {
        if (!slot.is_page()) {
            return;
        }
        auto const leaf_offset = (static_cast<u64>(idx) << PAGE_SHIFT) - window.start;
        if (is_shadowed_below_locked(leaf_offset, window.node)) {
            return;
        }
        auto *const page = slot.page();
        auto &vmm = page->as<page::VmmBody>();
        if (vmm.share_count > 0) {
            vmm.drop_share();
            return;
        }
        auto *const taken = slot.release_page();
        DEBUG_ASSERT(taken == page, "the page left a slot other than the one it was found in");
        free_page(taken);
    });
```

**Reference**
Zircon `VmCowPages::ReleaseOwnedPagesRangeLocked()` (`zircon/kernel/vm/vm_cow_pages.cc`), which iterates each ancestor's `VmPageList` within the visible window rather than stepping through every page offset.

**Verification**
- `scripts/format_cpp.py --check` on all 3 touched C++ files, `scripts/format_gn.py` on both touched `BUILD.gn` files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on `vm_cow_pages.cpp` and `cow_clone_bench.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=VmoSnapshot.*" "ktest sel=LargePage.*" "ktest sel=PageReclaim.*"`: all passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 0.2s)`
  - `dbg PASS (5.8s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.8s)`
- `cowclone.bench csv samples=25` (full report in `docs/perf/261204/cow-sparse-walk.md`):
  - `sparse-16m-clone`: 456.0 us -> 11.0 us (41.45x faster, -97.6%)
  - `sparse-16m-destroy`: 427.0 us -> 13.0 us (32.85x faster, -97.0%)
  - `sparse-64m-destroy`: 1530 us -> 12.0 us (127.50x faster, -99.2%)
  - `dense-256-destroy`: 37.0 us -> 35.0 us (1.06x, -5.4%)

**Deliberately not done**
Did not maintain an interval tree of shadowed sub-ranges across intermediate ancestors; `is_shadowed_below_locked()` short-circuits on `node->m_pages.is_empty()` in O(1) and only runs for pages that actually exist in a hidden ancestor's window, keeping the code small and allocation-free.

**How it was found**
Repair item 1 in `docs/repairs/260930/mm.md` (`release_viewed_pages_locked()`) and matching per-offset loop in `create_clone_locked()`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must `release_viewed_pages_locked()` visit hidden ancestors strictly top-down (furthest ancestor first) instead of bottom-up?
2. Why does `release_viewed_pages_locked()` use `VmPageList::remove_in_range()` instead of `for_each_in_range()` plus `stop_viewing_locked()`?
3. Why does `is_shadowed_below_locked()` stop at `node == ancestor` instead of calling `find_content()` all the way to the root?

## Shard `PageQueues` per CPU to eliminate SMP fault lock contention (2026-12-04)

**Files**
- `kernel/mm/include/ours/mm/pm_frame.hpp` — add `u8 list_shard_plus_one` to `page::VmmBody` inside existing padding before `logical_queue` (zero size increase, `sizeof(VmmBody) == 32`)
- `kernel/mm/include/ours/mm/page_queues.hpp` — replace the single global `m_lock`/`m_queues`/`m_sizes` with cache-line-aligned `std::array<Shard, NUM_SHARDS>` (`NUM_SHARDS = min(MAX_CPU, 64)`), each guarded by `sync::SpinLock`, lower `RECONCILE_BATCH_SIZE` to `64`, make `m_lrugen` atomic alongside `m_mrugen`, guard aging metadata under `m_aging_lock`, and add round-robin reclaim/zero-dedup cursors
- `kernel/mm/page_queues.cpp` — route newly filed pages to the local CPU's shard (`Cpu::id() % NUM_SHARDS`), keep moves/owner updates/removals on the page's recorded shard under a single shard lock (`IrqSave`), update `count()`/`generation_count()`/`age_of()`/`oldest_reclaimable()`/`oldest_zero_fork()`/`rotate_reclaimable_queues()` to scan shards with empty-shard fast-skip and release-acquire `m_lrugen`/`m_mrugen` ordering
- `docs/perf/261204/page-queues-sharded.md` — performance report with baseline and stage-1 CSV samples in `docs/perf/261204/page-queues-sharded/`

**Symptom**
Concurrent fresh page faults on disjoint VMOs (`aspacefault.bench` `smp-fault-split-pt`) ran at 52,601 ns/fault with 20,136 ns stddev — nearly 10x slower than pre-committed resident faults (`smp-fault-resident-pt`: 5,351 ns/fault) — even after upgrading `VmAspace::m_lock` to `sync::RwLock` and adding Split PT Lock.

**Cause**
Every newly allocated anonymous zero-fork page called `PageQueues::set_anonymous_zero_fork()`, which acquired a single node-wide sleepable `sync::Mutex m_lock`. Under 4-CPU concurrency, threads contending for that mutex during a ~20 ns intrusive list `push_back()` repeatedly fell into the mutex slow path, parked, and incurred ~30–60 us scheduler wakeups and reschedule IPIs.

**Change**
Sharded `PageQueues` into `NUM_SHARDS` cache-line-aligned per-CPU shards, each protected by a short `sync::SpinLock` (`IrqSave`). A newly filed page (`list_shard_plus_one == 0`) enters `m_shards[Cpu::id() % NUM_SHARDS]`, and its recorded shard stays immutable until `remove()` (both transitions happen exclusively under the owning `VmCowPages::m_lock`), so moves, owner updates, and removals never need two shard locks. Full-ring rotations drain each non-empty shard's oldest slot in bounded batches of 64 pages and store `m_lrugen` before `m_mrugen` with release ordering so `oldest_reclaimable()` never misclassifies a freshly wrapped generation:

```cpp
// kernel/mm/page_queues.cpp
usize shard_idx = 0;
if (vmm.list_shard_plus_one != 0) {
    shard_idx = static_cast<usize>(vmm.list_shard_plus_one - 1);
} else {
    shard_idx = current_shard_index();
}
auto &shard = m_shards[shard_idx];
Guard<sync::SpinLock, IrqSave> guard{shard.lock};
```

**Reference**
None, this project's own design (per-CPU sharded intrusive queues instead of deferred Linux `folio_batch`/pagevecs because `ours` `PageFrame` descriptors have no per-page reference count to keep raw pointers alive across concurrent `VmCowPages` teardown).

**Verification**
- `scripts/format_cpp.py --check` on all 3 touched C++ files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on `page_queues.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review`: `PageQueues.*`, `PageReclaim.*`, `PageSource.*`, `Pager.*`, `VmoSnapshot.*`, `LargePage.*`, and `RwLockStress.*` all passed (`0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 0.3s)`
  - `dbg PASS (6.1s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.5s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 5.0s)`
- `aspacefault.bench csv samples=25` and `pagequeues.bench csv samples=25` (full report in `docs/perf/261204/page-queues-sharded.md`):
  - `smp-fault-split-pt`: 52,601 ns -> 5,839 ns (9.01x faster, -88.9%, stddev 20,136 -> 614.0 ns)
  - `smp-fault-disjoint-vmos`: 40,855 ns -> 6,023 ns (6.78x faster, -85.3%)
  - `single-absent-64`: 9,906 ns -> 6,640 ns (1.49x faster, -33.0%)
  - `rotate-fold-2048`: 176,000 ns -> 119,000 ns (1.48x faster, -32.4%)

**Deliberately not done**
Did not use deferred per-CPU pagevecs (`folio_batch`) because `PageFrame` has no per-page refcount to pin deferred pointers against concurrent VMO destruction on another CPU, and did not migrate pages between shards on `set_*()` transitions so every operation touches at most one shard lock.

**How it was found**
`smp-fault-split-pt` vs `smp-fault-resident-pt` comparison in `docs/perf/261130/page-fault-ptlock.md` isolated the 10x SMP fresh-page fault gap directly to `PageQueues::m_lock`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is `VmmBody::list_shard_plus_one` safe to read before taking any shard lock in `set_queue_backlink()`, `set_owner()`, and `remove()`?
2. Why did we choose per-CPU sharded queues rather than a Linux-style deferred `folio_batch` / pagevec buffer in this kernel?
3. Why must `rotate_reclaimable_queues()` store `m_lrugen` before `m_mrugen` with release ordering, and why does `oldest_reclaimable()` re-check `m_lrugen` inside `shard.lock`?

## Include `PmZone` per-CPU cached frames in `approx_free_frame_count()` with slack-guarded pressure checks (2026-12-04)

**Files**
- `kernel/mm/include/ours/mm/pm_zone.hpp` — add `MAX_PCPU_FRAMES_PER_CPU`, `pcpu_ready()`, and `num_pcpu_cached_frames()`
- `kernel/mm/pm_zone.cpp` — implement `PmZone::num_pcpu_cached_frames()` and reuse it in `PmZone::count_free_frames()`
- `kernel/mm/pmm.cpp` — include `zone.num_pcpu_cached_frames()` in `approx_free_frame_count()` and guard `FreeMemoryGate::check_signal()` with a buddy-only slack check so normal allocations and frees never scan per-CPU caches unless free memory is near a pressure boundary

**Symptom**
`MemoryPressure.TheGateTheSignalAndTheWatchdog` failed two checks (`memory_pressure_test.cpp:315` and `:515`): freeing a small batch (`32` frames) or returning `128` frames above the Critical level did not trigger the upper-bound pressure signal or transition the watchdog back from `Critical` to `Warning`.

**Cause**
When `PmZone` per-CPU frame caching (`7edd55ac1`) was enabled, freed low-order frames remained inside the local CPU's `PcpuCache` (up to `PCPU_ORDER0_HIGH = 64` frames per order) without advancing `PmZone::m_free_frames`, which counts only buddy-resident frames. Because `approx_free_frame_count()` summed only `zone.num_free_frames()`, freed frames parked in per-CPU caches were invisible to `FreeMemoryGate` and `MemoryWatchdog`.

**Change**
Included `zone.num_pcpu_cached_frames()` in `approx_free_frame_count()`, and added a zero-overhead buddy-only slack fast path to `FreeMemoryGate::check_signal()` so hot-path allocations and frees scan per-CPU caches only when `buddy` is below `lower` or within `slack = num_zones * MAX_CPU * MAX_PCPU_FRAMES_PER_CPU` of `upper`:

```cpp
// kernel/mm/pmm.cpp
usize buddy = 0;
usize slack = 0;
PmZone::for_each([&buddy, &slack](PmZone const &zone) {
    buddy += zone.num_free_frames();
    if (zone.pcpu_ready()) {
        slack += MAX_CPU * PmZone::MAX_PCPU_FRAMES_PER_CPU;
    }
});
if (buddy >= lower && (upper == ~usize{0} || (upper >= slack && buddy <= upper - slack))) {
    return;
}
```

**Reference**
Linux zone vmstat drift thresholding (`mm/vmstat.c`: `calculate_pressure_threshold()` / `zone_page_state_snapshot()`).

**Verification**
- `scripts/format_cpp.py --check` on `pm_zone.hpp`, `pm_zone.cpp`, and `pmm.cpp`, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` on `pm_zone.cpp` and `pmm.cpp`, and `scripts/lint_docs.py`: 0 diagnostics.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "ktest sel=MemoryPressure.*" "ktest sel=PageReclaim.*" "ktest sel=PmZone.*"`: all passed (`MemoryPressure.*` 3/3, `PageReclaim.*` 1/1, `PmZone.*` 1/1, `0 failed`).
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`:
  - `build ok (out/mm-oop-review, 0.2s)`
  - `dbg PASS (5.7s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.9s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.8s)`

**Deliberately not done**
Did not update a shared global free-frame atomic on every per-CPU push/pop, which would re-introduce cross-CPU cache-line bouncing on the PCP fast path.

**How it was found**
Running `ktest sel=MemoryPressure.*` during the `PageQueues` sharding verification suite caught both missed upper-bound signals in `MemoryPressure.TheGateTheSignalAndTheWatchdog`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is `buddy <= buddy + pcpu_cached <= buddy + slack` sufficient for `FreeMemoryGate::check_signal()` to skip scanning per-CPU caches without ever missing a pressure-boundary crossing?
2. Why was `PmZone::m_free_frames` kept as a buddy-only counter rather than incremented/decremented on every per-CPU cache push/pop?
3. Why does `PmZone::MAX_PCPU_FRAMES_PER_CPU` add `1 << MAX_PCPU_CACHE_ORDER` on top of `PCPU_ORDER0_HIGH * NUM_PCPU_ORDERS`?

## Add diagnostic MM benchmarks for SMP TLB shootdowns, VMO I/O, PageQueues 4K harvest, and PMM contiguous runs (2026-12-04)

**Files**
- `benches/kernel/mm/tlb_shootdown_bench.cpp` — add `tlbshootdown.bench` covering SMP `unmap` range scaling (`1`..`1024` pages), multi-mapping COW `create_clone`, local vs SMP COW `remap_locked`, and VMA `Anywhere`/`Commit` mapping placement
- `benches/kernel/mm/vmo_io_bench.cpp` — add `vmoio.bench` covering sparse untouched anonymous VMO reads, resident and reclaimable `vmo->read`/`write` throughput, SMP resident VMO reads, and 1024-page `commit_range` vs `~VmCowPages` teardown
- `benches/kernel/mm/pmm_pcpu_bench.cpp` — extend `pmm.bench` with `bulk-order0-64` and `alloc_frames_contiguous` cases (`contig-16-zero`, `contig-17-zero`, `contig-1-align2m-zero`)
- `benches/kernel/mm/page_queues_bench.cpp` — extend `pagequeues.bench` with 4-CPU active-aspace 4 KiB harvest cases (`harvest-4k-anon-512`, `harvest-4k-reclaim-512`, `harvest-4k-idle-512`)
- `benches/kernel/mm/BUILD.gn` — add `tlb-shootdown-bench` and `vmo-io-bench` targets
- `benches/kernel/BUILD.gn` — link `mm:tlb-shootdown-bench` and `mm:vmo-io-bench` into `//benches/kernel:commands`

**Symptom**
Existing `benches/kernel/mm/` commands covered demand faults, fault-around, COW clone/destroy, slab allocation, basic order-0 PMM pairs, and 2 MiB leaf harvesting, leaving SMP TLB shootdown scaling, multi-mapping shootdowns, `VmMapping::remap_locked()`, VMO bulk `read()`/`write()` and untouched-hole reads, 4 KiB anonymous vs reclaimable harvest shootdowns, and `alloc_frames_contiguous()` surplus-tail handling unmeasured.

**Cause**
Without dedicated console benchmarks that pin helper threads into the same `VmAspace` across all online CPUs or isolate VMO I/O and contiguous allocation shapes, the costs of page-by-page `invlpg` loops, per-mapping shootdown IPIs, `std::memcpy` byte loops under `-ffreestanding`, sparse-hole frame commitment on `vmo->read()`, and contiguous tail zeroing/freeing could not be ranked empirically before choosing optimization targets.

**Change**
Added `tlbshootdown.bench` and `vmoio.bench` and extended `pmm.bench` and `pagequeues.bench` with `csv` output compatible with `scripts/perf_stats.py`:

```cpp
// benches/kernel/mm/tlb_shootdown_bench.cpp
ActiveAspaceGroup group;
if (auto const status = group.start(aspace.as_ptr_mut()); status != Status::Ok) {
    auto _ = aspace->destroy();
    return status;
}
```

```cpp
// benches/kernel/mm/vmo_io_bench.cpp
auto const start = time::SteadyClock::now();
auto const status = vmo->read(buf.data(), 0, buf.size());
```

**Reference**
None, this project's own benchmark suite for empirical ranking of MM optimization candidates (`docs/repairs/261002/x86-mm.md`, `docs/repairs/261030/mm.md`, `docs/repairs/261031/mm.md`, `docs/repairs/261116/mm.md`).

**Verification**
- `python3 scripts/format_cpp.py --check` on all 4 `.cpp` files, `python3 scripts/format_gn.py --check` on both `BUILD.gn` files, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review` on all 4 `.cpp` files, and `python3 scripts/lint_docs.py --changed docs/changes/261204/mm.md`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
  - `dbg PASS (5.9s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.1s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.8s)`
- Baseline run under QEMU (`python3 scripts/kshell_run.py --out out/mm-oop-review --command-timeout 120 "log verb=level level=info" "tlbshootdown.bench csv samples=25" "vmoio.bench csv samples=25" "pmm.bench csv samples=25" "pagequeues.bench csv samples=25"`):
  - `tlbshootdown.bench` medians: `smp-unmap-1` `42000 ns`, `smp-unmap-64` `41000 ns`, `smp-unmap-256` `77000 ns`, `smp-unmap-1024` `232000 ns`; `smp-clone-1map` `70000 ns`, `smp-clone-4map` `178000 ns`, `smp-clone-8map` `302000 ns`; `local-cow-remap-64` `20718 ns/fault` vs `smp-cow-remap-64` `82625 ns/fault`.
  - `vmoio.bench` medians: `read-sparse-256` `4004000 ns` (`256` committed pages per read), `read-resident-256` `3326000 ns`, `write-resident-256` `3333000 ns`, `commit-1024` `2683000 ns`, `destroy-1024` `1222000 ns`.
  - `pmm.bench` medians: `single-order0-pair` `1256 ns/pair`, `bulk-order0-64` `932.0 ns/pair`, `contig-16-zero` `23203 ns/call`, `contig-17-zero` `44843 ns/call`, `contig-1-align2m-zero` `803937 ns/call`.
  - `pagequeues.bench` medians: `harvest-4k-anon-512` `106000 ns/harvest`, `harvest-4k-reclaim-512` `112000 ns/harvest`, `harvest-4k-idle-512` `17000 ns/harvest`.

**Deliberately not done**
No kernel MM or libc production paths were modified in this commit; per the repository's performance workflow, baseline measurements land first so each optimization candidate can be selected and evaluated item by item with the user.

**How it was found**
Comparing an initial `dbg.1` run at the default `Trace` log floor (`destroy-1024` `29.13 ms`, `single-order0-pair` `30.98 us/pair`) against `log verb=level level=info` (`destroy-1024` `1.22 ms`, `single-order0-pair` `1.26 us/pair`) exposed `log::trace()` serial I/O in `mm::free_frames(PmFrame *)` (`kernel/mm/pmm.cpp:975`); comparing `read-resident-256` (`3.33 ms` for `1 MiB`) against `commit-1024` (`2.68 ms` for `4 MiB`) exposed the byte-by-byte loop in `ours::libc::memcpy()` (`system/lib/libc/src/string_impl.cpp:22`).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must benchmark runs on the `dbg.1` image raise `logz4`'s runtime floor from `Trace` to `Info` before timing `mm::free_frames(PmFrame *)`?
2. Why does `ActiveAspaceGroup` keep peer threads spinning with interrupts enabled after `attach_aspace()` rather than disabling interrupts?
3. Why did `vmo->read()` of `1 MiB` resident memory take longer than allocating and zeroing `4 MiB` in `commit_range()`?
