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
