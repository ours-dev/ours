---
name: kernel-design
description: Kernel architecture and design decision framework for the ours microkernel and system layers. Load before designing, changing, or reviewing any mechanism, subsystem boundary, state machine, concurrency/locking protocol, lifetime/reclamation scheme, or architectural trade-off in kernel/ or system/ ("which layer should X go in", "how should X work", "X 该放哪一层", "X 怎么设计", "给个思路", "帮我 review 一下") — including syscalls and kernel objects, userabi, memory management, CpuLocal, scheduler and locking, timers, interrupts, CPU hotplug, phys and boot, userboot/init and namespaces. Not for local bug fixes that change no interface, state, lock, or lifetime, and not for C++ coding style or naming (use modern-cpp-development for those).
---

# Kernel Design

This skill supports **kernel architecture and mechanism decisions**: where a
responsibility lives, who owns an invariant, which execution contexts and locks
cover a transition, how concurrent teardown avoids use-after-free, what happens
on fault or OOM reentrancy, and why one mechanism beats a structural
alternative.

It is **not** a C++ style, naming, or coding-experience guide. Language idioms,
type-level enforcement, ABI attributes, and naming live in
`modern-cpp-development`.

## Reference Map

Read the decision frameworks that match your problem, plus the ADR file for the
subsystem you are touching (not all four at once):

**Decision frameworks (how to make kernel choices)**

| Need | Reference |
|------|-----------|
| Execution context rules, sync primitive selection, global lock-order DAG | [references/contexts-and-locking.md](references/contexts-and-locking.md) |
| Core OS trade-off playbooks (boundaries, reclamation, atomicity, scaling, OOM, Zircon vs Linux) | [references/design-playbooks.md](references/design-playbooks.md) |
| Adversarial stress-testing against the 8 kernel killers and option comparison rubric | [references/adversarial-checklist.md](references/adversarial-checklist.md) |

**Subsystem Architectural Decision Records (settled boundaries and invariants)**

| Subsystem | Reference |
|-----------|-----------|
| Syscalls, kernel objects, handles/badges, IPC, vDSO, layering, trust boundaries | [references/layering.md](references/layering.md) |
| PMM, MemMap, VMM, COW, reclaim, CpuLocal, kernel heap | [references/mm.md](references/mm.md) |
| Scheduler, ChainLock/PI, thread lifetime, IRQ, time, CPU hotplug, idle, prof | [references/task.md](references/task.md) |
| Boot chain, phys, image layout, userboot/init, capability namespaces | [references/boot.md](references/boot.md) |

## Mode A: User-First Design (`docs/goals.md`)

For any `kernel/` design that changes an **interface, state machine, lock, or
lifetime**, [docs/goals.md](../../../docs/goals.md) gives the first design to
the user:

1. Produce **Stage 1 only** (requirements, current code state, and the relevant
   hard constraints from `contexts-and-locking.md` and the subsystem ADR).
1. Withhold your own design, leanings, and Zircon/Linux prescriptions, and wait
   for the user's design (objects, states x operations, locks, one alternative).
1. Once their design is in, run Stages 2 through 6 on **both** their design and
   an independent design of your own. Stress-test both with
   [adversarial-checklist.md](references/adversarial-checklist.md), compare
   them on owner, state split, locking, and trade-offs, and add a row to the
   record in `docs/goals.md`.

## Mode B: The 6-Stage Kernel Design Protocol

Run all six stages in order for direct design or architecture review. Each
stage has a failure gate; a failed gate sends the design back to the stage that
fed it rather than forward with a caveat.

### 1. Frame Requirements and Decision Axes

Produce:
- Callers (now and planned), observable semantics for every view of the data,
  and any nearby stubs or unused enums (scaffolding is a requirement, not dead
  code).
- Which **kernel decision axes** are active (from
  [design-playbooks.md](references/design-playbooks.md)): trust/layer boundary,
  concurrent reclamation, execution context and locking, multi-object
  atomicity, memory/fault reentrancy, or SMP scalability.
- Applicable hard constraints from the subsystem ADR and the Global Lock DAG.

**Fails when:** an operation has no named caller, an active decision axis is
unidentified, or a settled ADR constraint is ignored without explicit grounds
to reopen it.

### 2. Ownership, State Space, and Boundaries

Produce:
- **Object ownership:** for each object touched, what it owns, what invariants
  it maintains, and what it explicitly never does. Dependency direction must
  flow downward; lower layers notify upward only via registered signals,
  callbacks, or hooks.
- **States x Operations matrix:** rows are externally or concurrency-distinct
  states (including transitional states like `Publishing`/`Dying`/`Inactive`),
  columns are all operations including teardown, revocation, and boundary
  inputs. Every cell states the outcome, exact `Status`, or "cannot happen"
  with what prevents it.

**Fails when:** an invariant needs two objects with no single owner, a new
object owns no invariant, any cell is empty or says "should not happen" without
an enforcer, or too many cells exist (restrict which objects accept the
operation first).

### 3. Execution Context, Locking, and Safe Reclamation

Consult [contexts-and-locking.md](references/contexts-and-locking.md) and
[design-playbooks.md](references/design-playbooks.md):
- Place every operation on the **Execution Context Matrix** (IRQ, preempt-off,
  spinlock, thread, user-copy-faultable, early boot, hotplug) and verify every
  call it makes (allocation flags, wakeups, IPIs, locks) is legal there.
- Choose synchronization primitives using the decision tree and verify every
  nesting edge against the **Global Lock-Order DAG**.
- State the **safe reclamation protocol** proving concurrent readers (lockless,
  RCU, IRQ, other CPUs) cannot observe a freed object during teardown.
- State what work is bounded under spinlocks or with interrupts disabled.

**Fails when:** any path may sleep in an atomic context, any lock edge inverts
the Global Lock DAG, two concurrent operations on one object have an undefined
winner/loser outcome, or teardown can race a concurrent reader.

### 4. Failure, Reentrancy, and Rollback Semantics

Produce:
- Every fallible or reentrant point: heap/PMM OOM, user-copy page fault, pager
  wait, thread kill/suspend, revocation, or CPU offline.
- The exact protocol at each point (prepare-then-commit, drop-lock-and-retry,
  `ShouldWait`, undo-by-identity, or deferred release) and the resulting state.

**Fails when:** a failure leaves a state absent from Stage 2's table, leaks a
resource/reservation, holds a lock across a blocking fault or pager wait, or
leaves a range half-modified in an unrecoverable or unobservable state.

### 5. Adversarial Stress Test (The 8 Kernel Killers)

Run every applicable item in
[adversarial-checklist.md](references/adversarial-checklist.md):
1. Interrupt / NMI / preemption reentrancy
1. Cross-CPU concurrent teardown and UAF
1. Lock-order inversion and sleeping-while-atomic
1. User-copy fault, pager wait, and OOM reentrancy
1. CPU hotplug and offline-target races
1. User trust boundary, TOCTOU, and capability revocation
1. Unbounded critical sections, livelock, and starvation
1. Partial failure and cross-CPU observability

For protocols with multi-lock backoff, lockless transitions, wait-queue/switch
interleavings, or RCU reclamation races, model and check invariants with the
`formal-verify` skill before writing code.

**Fails when:** an applicable killer has no concrete mechanism or invariant
closing it.

### 6. Structural Alternatives, Trade-offs, and Interface Encoding

Produce:
- At least **two structurally distinct designs** (different owner, state split,
  lock granularity, or reclamation scheme; composing existing mechanisms counts
  as one).
- A **trade-off comparison** across the six OS axes in
  [adversarial-checklist.md](references/adversarial-checklist.md):
  invariant simplicity, SMP contention/scaling, worst-case IRQ-off/tail
  latency, memory/pin footprint, failure/rollback complexity, and evolution
  headroom.
- One concrete recommendation, with user-owned policy choices separated.
- **Interface encoding (only after the mechanism is chosen):** map every rule
  from Stages 2 to 5 to its strongest compile-time or runtime holder using
  `modern-cpp-development` (`references/techniques.md`,
  `references/memory-abi-and-safety.md`,
  `references/concurrency-and-locking.md`, `references/combinations.md`):

  | Rule | Who could break it | Held by | If not the compiler, why not |
  |------|--------------------|---------|------------------------------|

**Fails when:** the second option is a strawman, a rule is left to `ASSERT` or
a comment without checking whether a type/annotation can hold it, or a C++
technique is added with no rule demanding it.

## Recording Decisions and ADR Hygiene

- Non-trivial designs live in `.agents/tasks/<topic>/DESIGN.md` (with the
  Stage 2 state table, Stage 3 lock/reclamation proofs, and Stage 6 trade-off
  matrix), graduating to `docs/design/` once accepted.
- Update a subsystem file in `references/` **only** for a settled architectural
  decision: what boundary, invariant, or lock order was chosen, what
  alternative was rejected and why, and a link to its design doc. Never append
  implementation walkthroughs, superseded history, or naming/style trivia here.

## Hands Off

- **Fair/EEVDF (`kernel/kernel/task/fair.cpp`, `fair.hpp`):** owned by the
  user; make no edits of any kind. Open a ticket (`./ours ticket new`) for any
  bug found.
- **Intentional scaffolding:** empty classes, stub functions, undefined
  declarations, or unused enums often encode planned requirements. Never delete
  as cleanup without asking.
- **`WEAK_LINK` generic implementations:** hooks for future arch-optimised
  definitions; keep them.
