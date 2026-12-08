# benches changes

## Map pre-supplied reclaimable pages with MapOptions::Resident in pagequeues.bench (2026-12-07)

**Files**
- `benches/kernel/mm/page_queues_bench.cpp` — switch `bench_harvest_4k()` from `MapOptions::Commit` to `MapOptions::Resident`, assert that `PageQueues::count(PageKind::Reclaimable)` stays populated for reclaimable runs, and add `harvest-4k-reclaim-sparse-4` (`4` strided pages touched out of `512` reclaimable pages)

**Symptom**
`harvest-4k-reclaim-512` in `pagequeues.bench` silently converted all `512` supplied `PageKind::Reclaimable` pages into `PageKind::Anonymous` during setup, so when `PageQueues::harvest_accessed()` was updated to skip anonymous pages and harvest only `PageKind::Reclaimable` pages, `harvest-4k-reclaim-512` falsely took the `count(PageKind::Reclaimable) == 0` fast-exit path (`8,000 ns` instead of measuring a real `512`-page reclaimable harvest).

**Cause**
`bench_harvest_4k()` mapped its already-resident `512`-page VMO with `mm::MapOptions::Commit` even though the mapping was read-only (`MmuFlags::Readable | MmuFlags::User`). In `VmMapping::map_paged()`, `MapOptions::Commit` requests owned writable pages via `VmCowPages::Cursor::require_owned_page()`, which calls `VmCowPages::file_dirty_locked()` on every page of a `PageSource`-backed VMO (`vm_cow_pages.cpp:1531`), re-filing all `512` pages from the reclaimable generation ring into `PageKind::Anonymous` before the measured loop began. Under the old top-down `VmAspace` harvest (`take_accessed()` accepting every page regardless of `PageKind`), `harvest-4k-reclaim-512` still walked and flushed all `512` anonymous pages, masking the setup defect.

**Change**
Replace `mm::MapOptions::Commit` with `mm::MapOptions::Resident` (which installs PTEs via `Cursor::maybe_pages()` without dirtying `PageSource`-backed pages), assert `queues.count(PageQueues::PageKind::Reclaimable) >= NUM_HARVEST_4K_PAGES` after mapping, and parameterize `touch_pages_ro()` with a page stride so `pagequeues.bench` also measures sparse reclaimable harvesting (`harvest-4k-reclaim-sparse-4`, touching `4` strided pages out of `512` across `4` active CPUs):

Before:
```cpp
        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        auto mapped =
            aspace->root_vma()->map_vmo(VirtAddr::Anywhere, BYTES, 0, ro, mm::VmaFlags::PermMask,
                                        vmo, mm::MapOptions::Commit, "harvest-4k");
```

After:
```cpp
        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        auto mapped =
            aspace->root_vma()->map_vmo(VirtAddr::Anywhere, BYTES, 0, ro, mm::VmaFlags::PermMask,
                                        vmo, mm::MapOptions::Resident, "harvest-4k");
        ...
        auto &queues = mm::find_node(0)->page_queues();
        DEBUG_ASSERT(!reclaimable ||
                     queues.count(mm::PageQueues::PageKind::Reclaimable) >= NUM_HARVEST_4K_PAGES);
```

**Reference**
Zircon `VmMapping::MapRange()` (`zircon/kernel/vm/vm_mapping.cc`), which populates PTEs only for existing committed pages (`commit = false`) so read-only pager-backed mappings stay clean in the pager queues.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$' benches/kernel/mm/page_queues_bench.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.7s)`, `rel PASS (4.7s)`, `host-tests PASS (186/186)`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pagequeues.bench csv samples=25"`: `DEBUG_ASSERT` on `PageKind::Reclaimable` count passes; baseline medians (`n = 25`): `harvest-4k-anon-512` `105,000 ns`, `harvest-4k-reclaim-512` `111,000 ns`, `harvest-4k-reclaim-sparse-4` `62,000 ns`, `harvest-4k-idle-512` `11,000 ns`.

**Deliberately not done**
Did not alter `VmMapping::map_paged()`'s `MapOptions::Commit` semantics: `MapOptions::Commit` is explicitly documented in `kernel-design` (`references/mm.md`) as requesting owned pages, whereas `MapOptions::Resident` maps existing pages without taking write ownership.

**How it was found**
Inspected `benches/kernel/mm/page_queues_bench.cpp` and `VmMapping::map_paged()` (`vm_mapping.cpp:332`) after observing `harvest-4k-reclaim-512` unexpectedly drop from `109,000 ns` to `8,000 ns` during Stage 1 testing of `rmap-page-harvest`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does `MapOptions::Commit` on a read-only mapping (`MmuFlags::Readable | MmuFlags::User`) of a `PageSource`-backed VMO still move every resident page from `PageKind::Reclaimable` to `PageKind::Anonymous`?
2. Why did the old top-down `VmAspace` harvest benchmark report `~109 us` on `harvest-4k-reclaim-512` despite all `512` pages having already been dirtied to `PageKind::Anonymous`?
3. Why does `harvest-4k-reclaim-sparse-4` run one unmeasured `queues.rotate()` after the initial `512`-page touch before starting the `4`-page strided benchmark loop?

## Add demand-read sparse fault benchmark case to vmoio.bench (2026-12-07)

**Files**
- `benches/kernel/mm/vmo_io_bench.cpp` — add `fault-read-sparse-256` (`256` demand-read user page faults across a fresh `1 MiB` lazy anonymous VMO) and `fault-read-sparse-256-pages` (`vmo->committed_pages()` count)
- `.agents/tasks/vmo-sparse-zero-read/PLAN.md` — record the two-stage sparse zero-read optimization plan

**Symptom**
`vmoio.bench` measured kernel `vmo->read()` across an untouched `1 MiB` (`256`-page) anonymous VMO (`read-sparse-256`), but had no case measuring user demand-read page faults (`VmFault::Cause::Absent | VmFault::Cause::User`) and their physical page commitment across an untouched anonymous mapping.

**Cause**
`aspacefault.bench` only issues write faults (`VmFault::Cause::Absent | VmFault::Cause::Write | VmFault::Cause::User`), so read-fault `ZERO_PAGE` sharing had no baseline latency or committed-page-count benchmark.

**Change**
Added `bench_fault_read_sparse()` to `benches/kernel/mm/vmo_io_bench.cpp`, mapping a fresh `256`-page lazy anonymous VMO per round, resolving `256` `VmFault::Cause::Absent | VmFault::Cause::User` faults via `VmAspace::soft_fault()`, and recording both elapsed time (`fault-read-sparse-256`) and `vmo->committed_pages(0, IO_BYTES)` (`fault-read-sparse-256-pages`).

**Reference**
None, this project's own benchmark suite.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$' benches/kernel/mm/vmo_io_bench.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.7s)`, `rel PASS (4.9s)`, `host-tests PASS (186/186)`.
- `vmoio.bench csv samples=25` baseline medians: `read-sparse-256` `1,221,000 ns` (`256` pages committed), `fault-read-sparse-256` `1,129,000 ns` (`256` pages committed).

**Deliberately not done**
None

**How it was found**
Baseline measurement for `vmo-sparse-zero-read`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does `fault-read-sparse-256` map the anonymous VMO with `MmuFlags::Readable | MmuFlags::Writable | MmuFlags::User` while faulting with `VmFault::Cause::Absent | VmFault::Cause::User` (no `Write` bit)?
2. Why must `vmo->committed_pages(0, IO_BYTES)` be sampled *before* `unmap()` and `vmo` teardown at the end of each round?
3. What separates `fault-read-sparse-256` from `aspacefault.bench`'s `single-absent-64`?

## Add page reclaim and zero-page dedup cases to pagequeues.bench (2026-12-07)

**Files**
- `benches/kernel/mm/page_queues_bench.cpp` — add `reclaim-4k-unmapped-64`, `reclaim-4k-mapped-64`, `dedup-zero-unmapped-64`, and `dedup-zero-mapped-64`
- `.agents/tasks/page-reclaim-batch/PLAN.md` — record Option A plan and test matrix for owner-batched page reclaim and zero-page deduplication

**Symptom**
`pagequeues.bench` measured `rotate()`, `mark_accessed()`, and `harvest_accessed()`, but did not measure `PageQueues::reclaim()` or `PageQueues::dedup_zero_pages()` (`docs/repairs/261030/mm.md` item 2), leaving per-page shard/owner lock acquisition, double 4 KiB zero scanning, and per-page cross-CPU TLB shootdown overhead unmeasured.

**Cause**
Earlier `PageQueues` benchmarks targeted the 5-second aging thread rather than the synchronous/asynchronous memory-reclaimer eviction and zero-page deduplication paths.

**Change**
Add `bench_reclaim_4k()` (`reclaim-4k-unmapped-64`, `reclaim-4k-mapped-64`) and `bench_dedup_zero_4k()` (`dedup-zero-unmapped-64`, `dedup-zero-mapped-64`) to `page_queues_bench.cpp`, pausing background `MemoryReclaimer`, draining boot-time queue entries once before measurement, attaching all online CPUs via `HarvestPeerGroup` for mapped cases, and verifying `freed == 64 && vmo->committed_pages() == 0` on every round:

```cpp
            auto const start = time::SteadyClock::now();
            auto const freed = queues.dedup_zero_pages(NUM_RECLAIM_PAGES);
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (freed != NUM_RECLAIM_PAGES || vmo->committed_pages(0, BYTES) != 0) {
                status = Status::InternalError;
                break;
            }
```

**Reference**
None, this project's own benchmark coverage for `PageQueues::reclaim()` and `PageQueues::dedup_zero_pages()`.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review benches/kernel/mm/page_queues_bench.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS`, `rel PASS`, `host-tests PASS`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pagequeues.bench csv samples=25"`: emits `25` baseline samples per case cleanly.

**Deliberately not done**
Optimization of `PageQueues::reclaim()` and `PageQueues::dedup_zero_pages()` lands in separate commits so `baseline.csv` is recorded against the unmodified eviction and zero-dedup paths.

**How it was found**
Audit of `docs/repairs/261030/mm.md` item 2 and `kernel/mm/page_queues.cpp` / `kernel/mm/vm_cow_pages.cpp`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must `bench_dedup_zero_4k()` drain `queues.dedup_zero_pages(~usize{0})` once during setup before timing `queues.dedup_zero_pages(64)`?
2. Why does `bench_dedup_zero_4k(true, ...)` populate pages via user-space zero writes (`touch_pages_rw_zero()`) rather than `vmo->commit_range()` + `MapOptions::Resident`?
3. Why does `bench_reclaim_4k()` hold `MemoryReclaimer::Pause` across the benchmark?

## Add SMP shared-tree clone contention cases to cowclone.bench (2026-12-07)

**Files**
- `benches/kernel/mm/cow_clone_bench.cpp` — add `PinnedWorkerTeam` and six 1-CPU / 4-CPU shared-tree cases (`single-clone-private-read-256`, `smp-clone-private-read-256`, `single-clone-shared-fault-64`, `smp-clone-shared-fault-64`, `single-clone-lifecycle`, `smp-clone-lifecycle`)
- `.agents/tasks/lockdep-cutover/PLAN.md` — record two-step `system/lib/lockdep` reshape and kernel lock migration plan
- `.agents/tasks/cow-per-node-lock/PLAN.md` — record shared-tree benchmark and per-node `VmCowPages` locking plan
- `docs/perf/261207/cow-per-node-lock/baseline.csv` — record 25-sample baseline under `VmCowPages::HierarchyState`

**Symptom**
`cowclone.bench` previously measured only single-CPU clone creation and leaf destruction (`sparse-16m-clone`, `sparse-16m-destroy`, `sparse-64m-destroy`, `dense-256-destroy`), leaving multi-CPU contention on `VmCowPages::HierarchyState::m_lock` unmeasured across sibling private reads, concurrent COW page faults, and concurrent clone/destroy lifecycles on a shared COW tree.

**Cause**
Every `VmCowPages` node in a COW clone tree currently aliases `m_lock` to one heap-allocated `HierarchyState::m_lock` (`sync::Mutex`). Even when four CPUs read disjoint leaf pages that have already been COW-forked into each leaf's own `VmPageList`, fault independent clones mapped into separate `VmAspace` instances, or clone and destroy independent branches of a common ancestor VMO, all four CPUs contend on that single `sync::Mutex` and pay repeated wait-queue sleep/wakeup ping-pong on per-fault acquisitions.

**Change**
Add `PinnedWorkerTeam` (pinning the calling leader thread to `cpus[0]` and one persistent helper thread to each remaining online CPU so timed rounds have zero per-round thread-spawn overhead and zero CPU oversubscription) and three paired 1-CPU / SMP workloads to `benches/kernel/mm/cow_clone_bench.cpp`:

```cpp
        auto const res = team.run_round(
            [](usize const worker_id, void *const raw) -> Status {
                auto *const c = static_cast<SharedFaultContext *>(raw);
                return fault_shared_then_cow(*c->aspaces[worker_id], c->bases[worker_id]);
            },
            &ctx);
```

- `{single,smp}-clone-private-read-256`: 1 CPU vs 4 CPUs reading `256` already-forked private leaf pages (`8` repeats per round) on sibling clones of one shared `origin`.
- `{single,smp}-clone-shared-fault-64`: 1 CPU vs 4 CPUs resolving `4` 16-page fault-around read faults followed by `64` `Write | User` COW protection faults across fresh clones mapped into per-worker `VmAspace` instances.
- `{single,smp}-clone-lifecycle`: 1 CPU vs 4 CPUs executing `4` `create_clone() + reset()` pairs on distinct derived branches of one `16 MiB` (`16`-page) base VMO.

**Reference**
None, this project's own benchmark coverage for `VmCowPages` hierarchy locking.

**Verification**
- `python3 scripts/format_cpp.py --check benches/kernel/mm/cow_clone_bench.cpp`: clean.
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$' benches/kernel/mm/cow_clone_bench.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (6.3s)`, `rel PASS (5.3s)`, `host-tests PASS (186/186)`.
- `cowclone.bench csv samples=25` baseline medians (`4` online CPUs, inverse aggregate throughput for SMP cases):
  - `single-clone-private-read-256`: `658,375 ns/256pages` vs `smp-clone-private-read-256`: `776,187 ns/256pages` (`0.85x` scaling; 4 CPUs slower than 1 CPU).
  - `single-clone-shared-fault-64`: `413,000 ns/64pages` vs `smp-clone-shared-fault-64`: `1,606,000 ns/64pages` (`0.26x` scaling; `3.89x` throughput degradation from `272` contested `Mutex` acquisitions per round).
  - `single-clone-lifecycle`: `10,000 ns/pair` vs `smp-clone-lifecycle`: `13,000 ns/pair` (`0.77x` scaling).

**Deliberately not done**
Per-node `VmCowPages` locking and `system/lib/lockdep` cutover land in their own subsequent commits so `baseline.csv` captures the unmodified `HierarchyState` contention behavior.

**How it was found**
User inline review comment on `kernel/mm/include/ours/mm/vm_cow_pages.hpp:426-427`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does `PinnedWorkerTeam` pin the leader thread to `cpus[0]` and spawn `num_cpus - 1` peer threads instead of spawning `num_cpus` worker threads while the leader spins on completion?
2. Why does `smp-clone-shared-fault-64` degrade normalized throughput by `3.89x` (`1,606,000 ns` vs `413,000 ns` on 1 CPU), whereas `smp-clone-private-read-256` degrades by `1.18x` (`776,187 ns` vs `658,375 ns`)?
3. Why does `smp-clone-lifecycle` clone from per-worker derived `branches[i]` of a shared `base` VMO rather than having all 4 workers call `base->create_clone()` directly on the same leaf node?
