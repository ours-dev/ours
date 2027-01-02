# Adversarial kernel checklist and trade-off rubric

Run every applicable killer below during Stage 5 of a design or review. A
design passes only when each applicable question has a concrete mechanism or
invariant closing it — never "unlikely" or "callers should not do that".

## The 8 kernel killers

### 1. Interrupt, NMI, and preemption reentrancy

- What happens if a **hard IRQ or IPI** fires between any two lines of this
  operation on the same CPU?
- If any lock here is also taken in IRQ context, does **every** non-IRQ site
  acquire it with `IrqSave` (or `IrqSaveAndPreemptDisable`)?
- If this reads or updates per-CPU state, is preemption disabled (or IRQs
  disabled if IRQ-touched) across the entire read-modify-write?
- Could an **NMI / double fault / panic** enter while this lock is held? (If
  so, NMI code must never take this lock.)

### 2. Cross-CPU concurrent teardown and use-after-free

- While CPU A holds a pointer, handle, or borrowed view to object X, what if
  CPU B concurrently calls `destroy()`, `close()`, `unmap()`, `detach()`, or
  `revoke()` on X?
- Which exact mechanism keeps X's memory valid until CPU A finishes (`Arc` +
  `try_adopt`, `KernelHandle`, `IrqRcu` grace period, `on_cpu` wait, or
  callback-lock drain)?
- Does tearing down X free sub-objects or drop `Arc`s **after** releasing X's
  locks (`RetiredMappings` pattern) so destructors cannot invert locks?
- Can an object be resurrected after its handle count reaches 0? (Only tasks
  may live without handles; all other dispatchers refuse
  `Handle::make_from_existing()` after 0.)

### 3. Lock-order inversion and sleeping-while-atomic

- Check every nested lock pair against the
  [Global Lock-Order DAG](contexts-and-locking.md#global-lock-order-dag). Does
  any new path invert an existing edge or nest two peer locks of the same class
  without an order (e.g. two `Line::L1`, two `EventRing`s, two `m_rqlock`s)?
- Can **any** callee inside a spinlock, `ChainLock`, preempt-off, or IRQ-off
  section sleep, take a `Mutex`/`RwLock`, call `vmalloc`, pass `Gaf::CanBlock`,
  fault on user memory, or wait for a synchronous IPI/RCU grace period?
- If a spinlock critical section wakes a thread (`WaitQueue::notify_*_with`) or
  allocates/frees PMM frames, does it hold `IrqSaveAndPreemptDisable`?
- Does any `ChainLockTransaction` remain active across a context switch?

### 4. User-copy fault, pager wait, and OOM reentrancy

- If this operation copies from/to user memory, can the user address point to
  a lazy/paged/COW mapping of **the very same VMO or address space** whose lock
  is held? (Must use `*_capture_faults`, drop lock, `soft_fault()`, re-acquire,
  and re-validate.)
- If allocation fails (`nullptr` / `OutOfMem`) or returns `ShouldWait` on step
  `k` of `n`, are steps `1..k-1` rolled back cleanly without leaving leaked
  frames, dangling list links, or held locks?
- If this code runs inside page reclaim, OOM watchdog, or IRQ handling, can it
  ever recurse back into blocking allocation or wait on the watchdog?

### 5. CPU hotplug and offline-target races

- What if a target CPU goes **offline** right after you read the online mask
  and before you send an IPI, enqueue a thread, arm a timer, or wait for an RCU
  grace period?
- If this control path walks all online CPUs, does it hold `cpu_hotplug_lock`
  outermost?
- Can this mechanism leave a pinned thread, timer, or DPC stranded on an
  offline CPU?
- If an online hook fails partway through CPU bring-up, are earlier hooks
  undone cleanly?

### 6. User trust boundary, TOCTOU, and capability revocation

- Are user-supplied handles resolved and rights checked **before** inspecting
  user-memory arguments?
- Could a concurrent user thread mutate a user buffer between validation and
  use (TOCTOU)? Copy scalar descriptors/headers into kernel locals once,
  validate the copy, and never re-read from user memory.
- If a handle's **badge** is revoked while an async call or wait is in flight,
  does the revoked handle fail all subsequent operations with `BadHandle` while
  still allowing `close()`, and does `Badge::revoke()` prevent new calls from
  being added after revocation?
- If a syscall succeeds internally and then fails to copy the handle/result
  back to userspace, does undo act **by object identity** rather than by
  address range or handle value?
- Are all structs copied out to user space proven padding-free
  (`std::has_unique_object_representations_v<T>`) so kernel stack bytes never
  leak?

### 7. Unbounded critical sections, livelock, and starvation

- What is the worst-case loop bound while holding a spinlock or with interrupts
  disabled? Can a malicious or pathological user cause an O(N) walk (e.g. huge
  range, deep chain, many handles) inside an atomic section?
- Under heavy contention, can an optimistic retry loop (`ChainLockTransaction`,
  SeqLock reader, CAS loop, `ShouldWait` retry) livelock or starve a writer or
  light waiter?
- Can a periodic timer or IRQ storm starve normal threads (missing hold-off or
  oneshot masking)?

### 8. Partial failure and cross-CPU observability

- While a multi-page or multi-object operation is halfway done (or after an
  early OOM/fault), what does **another CPU** observing the same object see?
  - Does it ever see stale PTEs pointing to freed frames? (TLB shootdown must
    complete before freeing frames.)
  - Does it ever see a half-initialized mapping or object? (Use `Publishing`
    state or publish only after initialization completes with release order.)
  - On partial failure, is the post-condition documented and valid in Stage 2's
    state table (e.g. atomic all-or-nothing vs idempotent retryable prefix)?

## When to escalate to `formal-verify`

Code inspection and unit tests cannot exhaustively cover interleavings. Run
the `formal-verify` skill (TLA+ or Lean) before implementation whenever a
design introduces or changes:

- A multi-lock backoff or hand-off protocol (`ChainLockTransaction`, PI chain
  walks, owner replacement).
- A lockless or mixed atomic/lock state machine (`on_cpu` switch handoff,
  `Publishing`/`Inactive` teardown race, `SeqLock` + concurrent lifecycle).
- An RCU / deferred reclamation protocol where readers run lock-free across
  teardown or CPU hotplug.
- A wait-queue wake/park/timeout/kill race where a missed wakeup or double wake
  would hang or corrupt a thread.

## Alternative comparison rubric

When comparing two or more structural alternatives in Stage 6, score them
explicitly on these six OS axes rather than vague "simpler / faster" claims:

| Axis | Concrete question to answer for each option |
|------|---------------------------------------------|
| **1. Invariant simplicity** | How many objects/locks must cooperate to preserve the core invariant? Can invalid states be made unrepresentable? |
| **2. SMP contention & scaling** | Which cache lines or locks contend at 16+ CPUs under the common workload AND the worst-case workload? |
| **3. Worst-case IRQ-off / tail latency** | What is the longest non-preemptible or IRQ-off path? Does batching or lock-dropping bound it? |
| **4. Memory & pin footprint** | Per-object size, pinned-page cost, stack frame usage, or fixed system-wide table limits |
| **5. Failure & rollback complexity** | What fails mid-flight (OOM, fault, kill, offline), and how complex is undo or retry? |
| **6. Evolution headroom** | How well does the structure support known planned requirements (swap, large pages, multi-arch, hotplug, revocation) without a rewrite? |
