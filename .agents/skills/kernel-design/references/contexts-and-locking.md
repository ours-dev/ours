# Execution contexts, synchronization, and lock hierarchy

Every kernel operation runs in a concrete execution context and sits inside a
single global lock-order DAG. Consult this reference during Stage 3 of any
design before inventing a lock, adding a cross-subsystem call, or choosing an
allocation or wakeup path.

## Execution context capability matrix

| Context | Sleep / `Mutex` / `RwLock` | `SpinLock` / `ChainLock` | Allocation (`Gaf`) | User copy / page fault | IPI / TLB shootdown | Wake thread / reschedule | Work budget |
|---------|----------------------------|--------------------------|--------------------|------------------------|---------------------|--------------------------|-------------|
| **Early boot (pre-heap / pre-CpuLocal)** | No | Only after arch init | BootMem / temp allocator only | No | No (BSP only) | No | Boot-only |
| **Normal kernel thread** | Yes | Yes | `CanBlock` / `CanWait` / `vmalloc` | Yes (with `*_capture_faults`, locks dropped on fault) | Yes | Yes | Preemptible |
| **User-copy faultable** | Drop locks first | No | No while inside copy | Yes | No | No | Fault-recoverable |
| **Preempt-off (`AutoPreemptDisabler`)** | **No** | Yes (`IrqSave` if shared with IRQ) | `ALLOC_ATOMIC` only | **No** | Careful (avoid deadlock with target) | Marks `RescheduleRequest`; runs on re-enable | Short, bounded |
| **SpinLock / ChainLock held** | **No** | Only lower-order locks (`IrqSaveAndPreemptDisable` if waking/allocating) | `ALLOC_ATOMIC` only (no sleeping lock) | **No** | **No** blocking wait for another CPU holding same lock | Via `notify_*_with` under `IrqSaveAndPreemptDisable` | Strictly bounded |
| **Hard IRQ / IPI handler** | **No** | `IrqSave` / `L1` only; never acquire lock taken with IRQs enabled | `ALLOC_ATOMIC` only; prefer zero alloc | **No** | **No** synchronous IPI wait | Only bounded wakeup (DPC, or `InterruptDispatcher` -> Port L3) | Microseconds, O(1) |
| **NMI / Double fault / MCE** | **No** | **No** (can interrupt any lock holder) | **No** | **No** | **No** | **No** (lockless ring / panic only) | Immediate |
| **CPU hotplug offline / comeback** | Offline idle path: No; comeback pre-claim: **No locks** | Only after `come_back()` claim and arch page-table switch | **No** | **No** | No target offline CPU | Must not leave pinned threads on offline CPU | Bounded |

Hard rules derived from this table:
- **Never take a `Mutex`, `RwLock`, `vmalloc`, or `CanBlock` allocation** when
  preemption is disabled, interrupts are disabled, or any spin/chain lock is
  held. `PmNode`'s walk asserts `Gaf::CanBlock` is not used under IRQ-off or a
  spin lock.
- **Never touch user memory while holding a lock that a page fault can take.**
  User copies use `*_capture_faults`: on fault, drop the lock, run
  `soft_fault()`, re-acquire, re-validate, and resume.
- **Any lock acquired from an interrupt handler** must be acquired with
  `IrqSave` (or `IrqSaveAndPreemptDisable` if waking/allocating) at every
  non-IRQ call site, or a same-CPU IRQ self-deadlocks immediately.
- **No `ChainLockTransaction` crosses a context switch:** end the transaction
  before parking; `reschedule_common()` asserts none is active.

## Synchronization primitive decision tree

Ask in order and take the lightest primitive whose guarantees match:

1. **Is the state owned by one CPU and only read/written locally?**
   - Use **`CPU_LOCAL` / `CPU_LOCAL_OBJECT`** with `AutoPreemptDisabler` (or
     `AutoInterruptDisabler` if touched by local IRQ). For cross-CPU reads or
     reclaim, combine with an IPI drain (`FramePcpuCache` model).
1. **Is it a single counter, flag, or 1–2 word state updated atomically without
   protecting external invariants?**
   - Use **`std::atomic<T>`** (or `Packed` atomic with
     `is_always_lock_free` + `has_unique_object_representations_v`). For a
     single lifecycle state publishing plain config fields written while
     inactive, one release/acquire state atomic is enough (`sampler::Session`).
1. **Are reads overwhelmingly frequent on small trivially-copyable snapshots
   where a reader can retry?**
   - Use a **SeqLock** (atomic sequence + relaxed atomic payload fields).
1. **Are readers frequent, lock-free/IRQ-context, and traversal touches dynamic
   objects whose reclamation can wait for a grace period?**
   - Use **`IrqRcu`** (`irq::DomainRegistry` model). Readers hold an RCU read
     guard (preemption/IRQ bounded); writers publish with release ordering,
     wait out `irq_rcu_synchronize()` outside the writer lock, then destroy.
1. **Must the critical section stay short, non-sleeping, or be reachable from
   IRQ / scheduler / PMM paths?**
   - Use **`sync::SpinLock`** via `lockdep::Guard` with explicit option:
     - `NoIrqSave` / `PreemptDisable`: thread-context-only spinlock (never
       touched in IRQ).
     - `IrqSave`: shared with hard IRQ handlers.
     - `IrqSaveAndPreemptDisable`: whenever the critical section may wake a
       thread (`WaitQueue::notify_*_with`) or allocate/free PMM frames.
1. **Do you need to lock a dynamic, arbitrary-length graph of peer locks where
   static ordering does not exist (e.g. PI chains across threads and wait
   queues)?**
   - Use **`sync::ChainLock`** inside a **`kconcurrent::ChainLockTransaction`**
     with `until_done()` backoff/retry. Never mix an unyielding wait on a lock
     that another transaction holds while waiting for yours.
1. **Can the critical section sleep, run long walks, copy user memory (via
   drop-and-retry), or wait on I/O/pagers?**
   - Use **`sync::Mutex`** (supports PI via `OwnedWaitQueue`).
   - Use **`sync::RwLock`** only when measured read-side parallelism justifies
     it and writer hand-off / reader-wakeup semantics fit (note: `ours`
     `RwLock` hands off to a woken writer and wakes all waiting readers on
     writer release).

## Global lock-order DAG

Every edge `A -> B` means "may acquire `B` while holding `A`". Never introduce
a reverse edge or an undocumented cross-subsystem cycle. If a design needs the
reverse direction, break the cycle with one of the patterns in the next
section.

### Object, IPC, and EventRing

```text
EventRing::submission_lock
  -> HandleTable locks (multiple tables ALWAYS in ascending address order)
    -> InterruptDispatcher::L2 / TimerDispatcher lock
      -> EventRing own lock (NEVER nest two EventRings)
        -> Badge lock
```

- `Channel` / `Port` control mutexes NEVER nest with `Port`'s IRQ-safe
  interrupt-queue spinlock (`L3`).

### Memory management (VMM, COW, Reclaim, PMM)

```text
VmAspace::m_lock
  -> VmCowPages::m_lock  (bottom-up: child -> parent; siblings: order, then address)
    -> VmObject::mappings_lock
      -> PageTable::m_lock
        -> PageQueues::shard_lock
          -> PmZone::m_lock
```

Critical ordering boundaries inside MM:
- **TLB shootdowns (`TlbShootdownBatch::flush()`):** execute AFTER
  `PageTable::m_lock` drops and BEFORE `VmCowPages::m_lock` drops.
- **Mapping teardown (`RetiredMappings`):** release `Arc<VmObject>` / destroyed
  mappings AFTER `VmAspace::m_lock` drops.
- **Reclaim reverse lookup:** `MemoryReclaimer` holds `PageQueues::shard_lock`
  only long enough to `Arc::try_adopt()` the owning `VmCowPages` and isolate a
  batch, **drops the shard lock**, then acquires `VmCowPages::m_lock`.
- **Pressure observation (`observe_pressure()`):** runs AFTER `PmZone::m_lock`
  drops (never signal the watchdog or reclaimer under a zone lock).
- **Page aging (`take_accessed()`):** updates logical generation atomically
  under `PageTable::m_lock` without taking `PageQueues::m_lock`.
- **Per-CPU frame cache (`FramePcpuCache`):** push/pop and floor check run in
  one IRQ-off critical section; draining all CPUs uses an IPI outside the zone
  lock.

### Task, PI, Scheduler, and Time

```text
ChainLockTransaction (token-ordered dynamic DAG):
  Thread::m_pi_lock  <->  WaitQueueBase::m_lock  <->  owner ChainLocks
    -> Scheduler::m_rqlock  (single CPU, or victim -> thief separated by drop)
      -> TimerQueue::m_lock
```

- **Direction of a chain walk:** `ours` takes parking `Thread::m_pi_lock`
  before `WaitQueueBase::m_lock` (the same direction a chain walk follows).
  An old-owner replacement chain is acquired with `Waiting::Never` so a walk
  never deadlocks against an unyielding plain-queue endpoint.
- **Cross-CPU work stealing (`ISchedule::Puller`):** never holds two
  `m_rqlock`s simultaneously — locks `victim.m_rqlock`, detaches migrating
  batch, **drops `victim.m_rqlock`**, then locks `thief.m_rqlock`.
- **`Thread::m_resource_lock`:** sits strictly outside all scheduler and PI
  paths (used for thread resources like `AllocPolicy`).
- **Context switch:** holds `m_rqlock` alone, NEVER `m_pi_lock`. Stack
  exclusivity is enforced by `Thread::on_cpu` cleared after `m_rqlock` drops.

### Interrupts (IRQ) and Port delivery

```text
Line::L1 (SpinLock, IrqSaveAndPreemptDisable)
  -> Controller::LI (IO-APIC / controller registers)
  -> InterruptDispatcher::L2
       -> Port::L3 (interrupt-queue spinlock -> Semaphore::post)
```

- Two `Line::L1` locks have **no order**: an IRQ callback (which runs under
  `L1`) may never call any line-control operation.
- Owners drop `InterruptDispatcher::L2` before calling line control
  (`mask`/`unmask`/completion), preserving `L1 -> L2`.

### CPU hotplug

```text
cpu_hotplug_lock
  -> subsystem control locks (sampler::Session, irq_rcu_synchronize, ...)
```

- Any control path iterating over all online CPUs acquires `cpu_hotplug_lock`
  outermost so `task` never depends on the subsystem.
- Nothing that can run under `cpu_hotplug_lock` may wait for
  `irq_rcu_synchronize()` (whose grace period waits on all online CPUs leaving
  IRQ-off sections).

## Breaking lock-order inversions

When a new feature naturally wants `B -> A` while the global DAG is `A -> B`,
choose one of these five standard kernel patterns instead of adding a hack:

1. **Try-adopt and invert:** under `B`, pin the target via `Arc::try_adopt()`,
   drop `B`, acquire `A`, and re-validate that the target is still linked
   (`MemoryReclaimer` from `PageQueues` to `VmCowPages`).
1. **Address-ordered multi-lock (prepare-then-commit):** collect all peer
   objects first without mutating shared state, sort locks by pointer address
   (or order, then address), acquire all, commit (`EventRing::commit`,
   `VmCowPages` siblings).
1. **Backoff transaction (`ChainLockTransaction`):** when the lock graph is
   dynamic and unknown ahead of time, order contention by monotonic token and
   back off + retry when meeting an older holder.
1. **Deferred destruction outside the outer lock:** collect retired objects
   into a stack-local batch declared *before* the `Guard` so their destructors
   run after the lock drops (`RetiredMappings`, `DomainRegistry` removal).
1. **Drop-lock-and-retry:** when an inner step needs to sleep, fault, or wait
   on memory pressure (`*_capture_faults`, `Gaf::CanWait` / `ShouldWait`),
   drop locks, complete the slow step, re-acquire, and re-verify invariants.
