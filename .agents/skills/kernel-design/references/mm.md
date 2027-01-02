# Memory management ADRs

Settled architectural decisions for PMM, `MemMap`, VMM, COW, reclaim,
`CpuLocal`, and the kernel heap. Lock hierarchy and context rules live in
[contexts-and-locking.md](contexts-and-locking.md).

## ADR-M1: Bring-up dependency order

- **Invariant:** `OBI -> temp allocator/mapper -> CpuTopology (MADT) -> NUMA
  (SRAT via CpuTopology) -> PmNode registration -> MemMap -> PmNode allocators
  -> CpuLocal -> ObjectCache/heap -> VMM`.
- **Why:** `init_vmm()` allocates `Arc<VmArea>` from the heap, which depends on
  `MemCache`, which requires `CpuLocal`.
- **Zones:** Every `PmZone` initializes its frame free lists once in its
  constructor before publication, never lazily on first allocation (avoids
  racy attach and keeps the per-CPU frame cache lock-free ahead of the zone
  lock).

## ADR-M2: Strong address types and byte-offset VMO interfaces (2026-11-03)

- **Decision:** `VirtAddr` and `PhysAddr` are distinct scoped enum types with
  no implicit integer or cross-domain conversions (`+`/`-` offset preserves
  domain; `addr - addr` yields byte offset). Top 16 `VirtAddr` values are
  reserved (`Invalid`, `Anywhere`) and excluded from kernel VA space.
- **VMO offsets:** `VmObjectPaged` operations take byte offsets (`usize`), not
  `VirtAddr` or page indices (a VMO has no virtual address, and physical VMOs
  need not be page-aligned).

## ADR-M3: `MemMap` build-time selection and sparse buddy addressing

- **Decision:** `MemMap` selects `SparseMemMap` or `VflatMemMap` at build
  time (`mm_vflat_memmap`) — never runtime dispatch (`pfn_to_frame` sits on
  every physical lookup). Keep the interface minimal (`pfn_to_page`,
  `page_to_pfn`, `pfn_valid`).
- **Buddy invariant:** Sparse sections allocate descriptor arrays separately;
  `FrameBuddy` computes partners from the given frame plus `(buddy_pfn - pfn)`
  with `MAX_FRAME_ORDER + PAGE_SHIFT <= SECTION_SHIFT` pinned by
  `static_assert`, never indexing a zone off one base array.

## ADR-M4: PMM unified allocation pipeline and per-CPU stock (2026-11-10, 2027-01-01)

- **Decision:** `mm::alloc_frames()` / `free_frames()` in `pmm.cpp` form the
  single cross-node pipeline via a stack-local `AllocationRun`: home/policy
  resolution once, global gate admission (`ShouldWait` when `Gaf::CanWait`
  must drop locks before waiting), `PmNode` -> `PmZone` transfer, zeroing
  outside the zone lock, and one `observe_pressure()` on exit outside all zone
  locks.
- **Public ABI shape:** Primitive parameters (`Gaf`, order/count, optional
  `home = ANY_NODE`); no compound request structs in public `pmm.hpp`.
  `Gaf::ThisNode` follows Linux `__GFP_THISNODE` (hard home intersection,
  ignores thread policy). `AllocPolicy` (`Preferred` / `Bind` / `Interleave`)
  applies only when no explicit node or `ThisNode` is passed.
- **Zone stock (`FramePcpuCache`):** A zone's stock is buddy + per-CPU caches.
  On buddy refusal, `PmNode` tries local cache or drains caches (all CPUs via
  IPI if `CanBlock`, local CPU otherwise) before failing. `PmZone::with_stock()`
  owns buddy mutations and wakes `FrameWaiters` on Low-floor crossings.
- **Confined requests:** `Gaf::ThisNode`, restricted zone ranges, or `Bind`
  policies (`is_confined()`) bypass the global Low delay gate and test Min
  directly, since global reclaim cannot guarantee progress for a confined zone.
- **Upward decoupling:** PMM never calls the watchdog or reclaimer directly;
  they register events (`set_free_memory_signal`, `set_reclaim_signal`) and
  nodes publish depleted zones in an atomic bitmask (`take_short_zones()`).
- **Planned requirements (keep scaffolding):** swap/eviction, large pages,
  contiguous/constrained allocation, `MigrateType`, `Movable`/`Dynamic` zones.
- **Design:** `.agents/tasks/pmm-redesign/DESIGN.md`.

## ADR-M5: Two separate heaps (`kmalloc` vs `vmalloc`, 2026-12-31)

- **Decision:** `new`, `heap::kmalloc()`, and `heap::allocate_raw()` are one
  non-sleeping physmap heap (slab up to a page, buddy blocks up to max order,
  `nullptr` above). `heap::vmalloc()` is an explicit, potentially-sleeping
  virtual allocator returning an owning `heap::VmBuffer`.
- **Why:** Never fall back from `kmalloc` to `vmalloc` by size; callers must
  always know from the call site whether allocation can sleep.

## ADR-M6: `VmObject` hierarchy, user copy, and mapping lifecycle (2027-01-01)

- **Type split:** `VmObject` holds only common metadata (size, name, koid,
  `CachePolicy`, mapping list). Paged operations live solely on
  `VmObjectPaged`; `VmoDispatcher::on_paged()` answers `NotSupported` for
  physical VMOs. `CachePolicy` belongs to the object (fixed while mapped), not
  to mapping permissions.
- **Zero-bounce user copy:** Copy directly between physmap VMO pages and user
  VA using `*_capture_faults`; on fault, drop VMO locks, run `soft_fault()`,
  re-acquire, re-lookup, and resume.
- **Mapping publishing & splitting:**
  - A mapping filling pages sits in `Publishing` (blocks overlaps, invisible to
    faults/lookups, `BadState` on unmap/protect) while filling without
    `VmAspace::m_lock`, re-checking `Inactive` under the object lock per batch.
  - Partial unmap trims ends in place or allocates a split mapping *before*
    touching page tables — never leaves a zero-permission hole that a later
    `protect` could re-expose.
  - `Sealed` protects address/permissions from ordinary unmap/protect (not from
    aspace teardown); physical residency is expressed by VMO pinning.

## ADR-M7: COW tree locks, lifecycle, decommit, zero, and resize (2026-12-14..21)

- **Per-node locks:** Every `VmCowPages` node owns its own mutex, acquired
  bottom-up (`child -> parent`; siblings by order then address). Chosen over a
  per-tree rwlock so post-fork faults and clones scale independently
  (`docs/perf/261214/cow-lock-granularity.md`).
- **Logical death vs free:** A COW node dies via `maybe_dead_transition()` when
  it has no views and no children — releasing pages/parent immediately rather
  than waiting for the last `Arc` to drop.
- **Range notifications:** COW notifies one representative VMO under the node
  lock; the representative fans out to its flat list of sibling views/slices.
- **Decommit / Zero / Resize invariants:**
  - `decommit()` frees pages (reading zero) only on root unbacked nodes with no
    parent, no page source, and no pinned pages (slices share the backing node,
    so decommit through a slice works — deliberate departure from Zircon).
  - `VmoOp::Zero` acts as a cheap write of zeros: works on cloned VMOs (via
    zero markers) and zeroes pinned pages in place; `NotSupported` on
    source-backed VMOs without write-back.
  - `Resizable` VMOs have no parent, no source, no children, and one view
    (clone/slice return `NotSupported`); shrinking unmaps the tail and keeps
    mappings returning `OutOfRange` on fault.
- **Designs:** `.agents/tasks/archive/2612/cow-per-node-lock/DESIGN.md`,
  `vmo-decommit/DESIGN.md`, `vmo-resize/DESIGN.md`, `vmo-zero/DESIGN.md`.

## ADR-M8: Page aging, reverse-mapping harvest, and reclaim (2026-10-25..12-07)

- **Software accessed mark:** Default-on whenever `VmCowPages::Cursor` hands
  out a page (physmap accesses bypass user PTEs); explicitly disabled for
  hardware faults and populates. Fails safe (double-marking is harmless; missed
  marking causes premature eviction).
- **Reverse-mapping A-bit harvest (2026-12-07):** `PageQueues::harvest_accessed`
  walks only live source-backed `VmCowPages` across views and mappings (never
  top-down `VmAspace` scans), batching cleared ranges into one
  `TlbShootdownBatch` per node (single `invlpg` up to 32 pages, `%cr3` above).
- **Reclaim protocol:** Only clean, unpinned pages are reclaimable (source
  pages map RO so first write faults into `Anonymous`; pinning counts as a
  write). Reclaimer pins owner via `Arc::try_adopt()` under shard lock, batches
  up to 32 pages, drops shard lock, takes owner lock once, shoots down TLBs,
  then frees frames. Zero-page dedup runs on leaf nodes only (check zero ->
  shootdown -> re-check if mapped -> swap for zero marker).
- **Watchdog coordination:** `MemoryReclaimer` runs asynchronously at
  Warning/Critical and synchronously on the watchdog thread at OOM
  (`reclaim_superseding()`, dropping `m_lock` during the sleepable walk and
  re-reading pressure levels before declaring). Boot pressure thresholds are
  raised above summed zone Low floors (`covering()`) so the global gate governs
  ordinary waits.

## ADR-M9: `CpuLocal` follows Linux model B

- **Decision:** `%gs` holds `base(cpu) - origin()` so accesses address link
  symbols directly (`%gs:VAR`), with Linux embed-first physmap chunk layout
  (page-table fallback).
- **Construction invariant:** `CPU_LOCAL` requires trivially copyable types
  (`memcpy` per CPU). Any type with self-referential links, locks, or CPU IDs
  must be `CPU_LOCAL_OBJECT` (in-place constructed for every possible CPU
  during `CpuLocal::init()`), never a raw slot with a lazy "ready" flag. Walk
  `num_possible_cpus()` / `for_each_unit()`, never `MAX_CPU`.
