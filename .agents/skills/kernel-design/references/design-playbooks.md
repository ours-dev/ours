# Kernel design playbooks

Six recurring architectural problems in microkernel design. For each decision
axis active in Stage 1, use the matching playbook to generate real structural
alternatives and avoid repeating classic OS failure modes.

## 1. Microkernel boundary, capabilities, and dependency direction

**Core question:** Does this belong inside the kernel, in the vDSO, or in a
userspace service? And inside the kernel, which layer owns the door?

### Placement decision rules

| Belongs in | Criteria | `ours` model |
|------------|----------|--------------|
| **Kernel core (`kernel/kernel`, `kernel/mm`)** | Hardware protection, scheduling, physical/virtual memory, IRQ routing, IPC transport | `VmAspace`, `VmCowPages`, `Scheduler`, `irq::Domain` |
| **Object door (`kernel/object`)** | Capability enforcement (rights, badges, handle lifetime) translating user requests into core calls | `VmoDispatcher`, `ProcessDispatcher`, `EventRingDispatcher` |
| **vDSO (`system/public/ours/syscalls/`)** | Sole legal trap entry (`ValidSyscallPC`), pure read-only time/constants without a trap | `ours_<name>` stubs, mapped read-only + sealed execute |
| **Userspace service (`system/service/`)** | Policy, naming, filesystems, process loading, component routing, device drivers outside bring-up | `init`, `fshost`, `memfs`, `ours.process.Launcher` |

### Boundary invariants

- **`kernel/object` is userspace's only door:** `syscall` and `userabi` never
  call `mm::` or `task::` directly. Rights live on handles, never on core
  objects. If a feature needs a new user operation, design the dispatcher
  interface first.
- **Control plane vs data plane IPC:**
  - Use **`Channel` + `Port`** for service discovery, variable-length RPC
    (up to 4 KiB + 64 handles), exceptions, and pager requests (zero pinned
    pages).
  - Use **`EventRing` + `Endpoint`** for high-rate batched I/O, IRQ/timer
    completions, zero-copy `FrameSlice` transfers, and multi-client fan-in via
    badges. Do not merge the two models.
- **Dependency direction flows strictly downward:** `kernel/mm` never calls
  into `MemoryReclaimer` or `MemoryWatchdog`; `kernel/kernel/task` never names
  `kernel/object`. Lower layers notify upper layers via:
  - registered signal/event hooks (`set_reclaim_signal`,
    `set_free_memory_signal`);
  - explicit callback interfaces (`task::UserThreadCallbacks`);
  - linker-section init/hotplug hooks (`gktl::InitLevel`,
    `ours/cpu_hotplug_hook.hpp`).
- **Generic library vs kernel specialization:** put kernel-header-free
  frameworks in `system/lib/<name>` (`concurrent`, `ustl`, `lockdep`) and
  kernel bindings in `kernel/lib/k<name>` (`kconcurrent`, `ktl`).

## 2. Concurrent object lifetime and safe reclamation

**Core question:** When CPU B destroys, unmaps, detaches, or revokes an object
while CPU A (or an IRQ handler) holds a pointer to it, what guarantees CPU A
cannot touch freed memory?

| Mechanism | How it prevents UAF | Cost & constraints | `ours` precedent |
|-----------|---------------------|--------------------|------------------|
| **`Arc<T>` + `try_adopt()`** | Atomic refcount keeps storage alive; a lock-protected weak/raw table upgrades via `try_adopt()` (fails if refcount is 0) before dropping the table lock | Atomic RMW on refcount; object may outlive logical death (`maybe_dead_transition()` separates resource release from memory free) | `VmCowPages` under `PageQueues` shard lock |
| **Handle count + `KernelHandle`** | Logical lifetime ends at handle count 1 -> 0 (`on_zero_handles()`); in-flight kernel failure paths hold a `KernelHandle` across the attempt so the object cannot die mid-operation | `Arc` alone is not a holder; prevents resurrecting dead objects except tasks | `Dispatcher::adopt_new()`, `Handle::make_from_existing()` |
| **RCU grace period (`IrqRcu`)** | Readers hold a zero-cost read guard (bounded IRQ-off / preempt-off); writer unlinks, releases writer lock, waits `irq_rcu_synchronize()`, then destroys | Writer teardown blocks for one grace period; readers never sleep or take writer lock | `irq::DomainRegistry` removal |
| **Execution quiescence (`on_cpu`)** | Thread sets `on_cpu` under `m_rqlock` and clears it after switching off its stack; reaper/joiner waits for `on_cpu == false` in `destroy()` | Zero locks during context switch; `exited()` means Dead, not off-stack | `Thread::destroy()`, `join()`, detached DPC self-free |
| **Deferred release outside lock** | Unlink object under lock, move its `Arc`/owning handle into a stack-local batch declared before the `Guard`; destructors run after unlock | Zero lock inversion when destructor takes other locks | `RetiredMappings`, `DomainRegistry` move-out |
| **Drain barrier under lock** | Teardown acquires the callback lock (`Line::L1`), marks detached, and unlocks — proving no callback is still running on any CPU | Callback lock must be non-sleeping and bounded; caller must not re-enter lock | `irq::Line` detach/revocation |

**Design rule:** Separate **logical death** (unreachable to new callers,
resources released, signals/revocations fired) from **memory reclamation**
(storage freed once every in-flight reader has exited). Mixing the two forces
either global locks or UAF races.

## 3. Multi-object atomicity, consistency, and rollback

**Core question:** How does an operation spanning multiple objects or a virtual
range succeed atomically — or fail cleanly without leaving half-applied state
visible to another CPU?

### Five kernel transaction patterns

1. **Prepare-then-commit (address-ordered multi-lock):**
   - *Shape:* validate inputs and allocate everything in `prepare()` without
     touching shared state; acquire all target locks in ascending address order
     in `commit()`; perform infallible pointer/state updates.
   - *Wins when:* rollback after mutation would be complex or impossible
     (multi-handle transfers, ring submission chains, middle-hole unmap splits).
   - *Precedent:* `EventRing::prepare()` / `commit()`, `VmMapping` hole split
     allocating the second mapping before touching page tables.
1. **Transitional state (`Publishing` / `Dying` / `Inactive`):**
   - *Shape:* reserve address/slot under the outer lock in a `Publishing` state
     (blocking overlaps while hiding the object from faults/lookups); drop the
     outer lock to run slow/blocking work (pager commit); re-check state under
     an inner lock before each batch so concurrent teardown (`Inactive`) aborts
     cleanly.
   - *Wins when:* work may block on a page source or I/O and cannot hold the
     address-space lock.
   - *Precedent:* `VmMapping` publishing life, `Thread` `Dying -> Dead`.
1. **Drop-lock-and-retry:**
   - *Shape:* detect a blocking condition (user-copy fault, PMM `ShouldWait`)
     inside a lock, return progress or `ShouldWait`, drop all locks, resolve
     the fault/wait, re-acquire locks, **re-lookup and re-validate everything**
     (the world may have changed while unlocked), and resume.
   - *Wins when:* avoiding bounce buffers or sleeping under locks.
   - *Precedent:* `VmObjectPaged` user copy with `*_capture_faults`,
     `mm::alloc_frames` + `ShouldWait`.
1. **Optimistic backoff transaction (`ChainLockTransaction`):**
   - *Shape:* acquire dynamic chain locks under one monotonic token inside
     `until_done()`; if meeting an older holder, release every lock acquired in
     this attempt and retry from the top.
   - *Wins when:* lock graph topology changes concurrently (PI chains).
1. **Undo-by-identity (never undo-by-range):**
   - *Shape:* if a syscall creates an object/mapping and then fails to copy the
     result out to userspace, undo *that specific object* if still linked —
     never unmap its address range, which another thread may have already
     reused.
   - *Precedent:* `VmaDispatcher::undo_map()` / `undo_allocate()` (including
     releasing the vDSO claim on failed first map).

## 4. SMP scalability, contention, and latency amortization

**Core question:** Where will 16+ CPUs contend on cache lines or locks, and how
do we keep both average throughput and worst-case IRQ-off tail latency bounded?

- **Lock granularity spectrum:**
  1. *Global lock:* acceptable only for cold control paths (`cpu_hotplug_lock`).
  1. *Per-object lock:* default for independent kernel objects.
  1. *Per-node hierarchical lock:* e.g. per-node `VmCowPages` mutexes taken
     bottom-up (beats a per-tree rwlock on post-fork fault/clone workloads;
     known trade-off: shared read contention on a hidden ancestor).
  1. *Per-CPU sharding + IPI drain:* hot allocators (`FramePcpuCache`,
     `MemCache`, `Scheduler`) serve the common path lock-free on the local CPU
     and pay cross-CPU IPI drain only on exhaustion or reclaim.
- **Amortize expensive hardware operations by batching:**
  - Coalesce contiguous virtual runs into one `TlbShootdownBatch` (targeted
    `invlpg` up to `SINGLE_PAGE_FLUSH_CEILING = 32`, whole-space `%cr3` reload
    above it).
  - Isolate batches under shard locks (`RECLAIM_BATCH_SIZE = 32`) so owner lock
    and TLB shootdown amortize across 32 pages.
  - Batch IRQ ack + SQ submission + CQ wait into one `event_ring_enter` trap.
- **Protect IRQ-off and timer tail latency:**
  - Never perform O(N) unbounded walks with interrupts off or under a spinlock.
  - Bound timer callback storms (`TimerQueue` hold-off after slow callback
    passes, leaving the preemption deadline unblocked).
  - Separate hot contended atomics onto their own cache lines
    (`hardware_destructive_interference_size`).

## 5. Memory pressure, reentrancy, and resource isolation

**Core question:** What happens when the system is out of memory, or when a
fault/reclaim/IRQ path needs memory?

- **Two distinct heaps, never silently bridged:**
  - `kmalloc` / `new` / `allocate_raw` live in the physmap (slab up to a page,
    contiguous buddy blocks up to max order, `nullptr` above) and **never take
    a sleeping lock**.
  - `vmalloc` allocates non-contiguous virtual memory, **may sleep**, and
    returns an owning `heap::VmBuffer`. Never fall back from `kmalloc` to
    `vmalloc` by size, or callers lose visibility into whether `new` can sleep.
- **Explicit allocation context (`Gaf`):**
  - `ALLOC_ATOMIC` wherever interrupts are off, preemption is off, or a spin
    lock is held.
  - `Gaf::CanWait` uses the `ShouldWait` protocol so callers release locks
    before waiting on the global frame gate.
  - Confined requests (`Gaf::ThisNode`, narrow zone range, or `Bind` mempolicy)
    bypass the global Low delay gate and test Min directly: global memory
    recovery cannot guarantee progress for a confined zone.
- **Never allocate on the critical reclaim/teardown/IRQ path:**
  - Pre-allocate reservations (`EventRingReservation`) when an async completion
    is promised, not when the IRQ fires.
  - Embed packets directly inside `InterruptDispatcher` so IRQ-context port
    posting allocates zero bytes.
  - Keep kernel stacks small (`-Wframe-larger-than=6144`): never put large
    arrays or bounce pages on the stack; copy directly between user VA and
    physmap pages.
- **Dirty vs clean and pin accounting:**
  - Only clean, unpinned pages are reclaimable. Map pager-backed clean pages
    read-only so the first write faults and transitions them to anonymous/dirty;
    a DMA pin counts as a write because devices may mutate the frame.

## 6. Calibrating against reference kernels (Zircon vs Linux vs `ours`)

Reference kernels supply battle-tested models, not mandatory templates. Before
copying a mechanism, check which side of `ours`'s hybrid architecture it sits
on:

| Domain | Primary reference | Key `ours` departures (do not accidentally revert) |
|--------|-------------------|----------------------------------------------------|
| **Objects, handles, vDSO, syscalls** | Zircon | Badged handle revocation (Zircon closes channels); `EventRing` data plane beside `Channel+Port`; `Vma` naming; `vma_map` undo releases vDSO claim |
| **Userspace init & namespaces** | Fuchsia (`component_manager`, `fdio_ns`, `fuchsia.io`) | `ours.io` / `ioservice` / `fshost` composing server; `ort_extensions_init()` weak symbol binding; no VFS process or global mount table |
| **VMM, COW, page queues, reclaim** | Zircon (`VmCowPages`, `PageQueues`) | Reverse-mapping harvest (no top-down `VmAspace` scan); slices share backing node so decommit works through a slice; `VmoOp::Zero` zeroes pinned pages in place |
| **PMM, NUMA, CpuLocal** | Linux (`gfp_zonelist`, `mempolicy`, `percpu` model B, `find_buddy_page_pfn`) | `ours` unified `AllocationRun` pipeline with `ShouldWait` and `PmZone::with_stock()` |
| **Scheduler & PI** | Hybrid: Zircon (`ffl::Fixed`, tickless `TimerQueue`, `ChainLock`, CBS/EDF `Deadline`) + Linux (`p->on_cpu`, `m_pi_lock`/`m_resource_lock`, `sched_class` split) | User's own Fair/EEVDF (`fair.cpp`); `on_cpu` switch instead of Zircon ChainLock hand-off; `PI lock -> Queue lock` order; `RwLock` wakes all readers on writer release |
| **Interrupts & Time** | Hybrid: Linux (`genirq` owned line masking, `ClockSource`/`ClockEventDevice`) + Zircon (per-CPU `TimerQueue`, IRQ-context port post) | Explicit `ControllerOps` handshake/masking contracts; `IrqRcu` domain directory; no IRQ threads or softirq |
| **CPU hotplug & Idle & Prof** | Zircon (`mp_unplug_cpu_mask`, MWAIT monitor word, `SamplerDispatcher`) | Subsystem hotplug hooks (`InitLevel`/hotplug levels) so `task` has no upward dependency; kernel stack unwinding via `.eh_frame` |
