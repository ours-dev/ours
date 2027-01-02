---
name: codebase-design
description: Shared vocabulary for designing deep modules. Use when the user wants to design or improve a module's interface, find deepening opportunities, decide where a seam goes, make code more testable or AI-navigable, or when another skill needs the deep-module vocabulary.
---

# Codebase Design

Design **deep modules**: substantial behavior behind a small, hard-to-misuse
interface, placed at a clean seam, testable through that interface. Use this
vocabulary alongside `kernel-design` (which governs OS execution contexts,
locks, reclamation, and subsystem ADRs) whenever shaping or auditing module
boundaries.

## Glossary

Use these terms consistently so reviews and designs stay crisp:

- **Module:** anything with an interface and an implementation (a class,
  library, or subsystem slice).
- **Interface:** everything a caller must know to use the module correctly —
  signatures, invariants, ordering constraints, lock preconditions, error
  modes, and performance characteristics.
- **Implementation:** the body behind an interface. Distinct from **Adapter**:
  an adapter describes the *role* satisfying an interface at a seam.
- **Depth:** leverage at the interface — how much behavior and invariant
  enforcement a caller gets per unit of interface they must learn. A **deep**
  module hides complexity; a **shallow** module's interface is nearly as
  complex as its body.
- **Seam** *(Michael Feathers)*: the location where an interface lives and
  behavior can vary without editing callers (e.g. `ClockEventDevice` ops table
  or `kernel/lib/sampler:core`).
- **Leverage:** value gained by callers — one deep implementation serves N
  call sites and M tests.
- **Locality:** value gained by maintainers — invariants, bugs, and fixes live
  in one place rather than spreading across callers.

## Deep vs shallow

```text
  Deep module (aim for this)          Shallow module (avoid)
  ┌─────────────────────┐             ┌─────────────────────────────────┐
  │   Small Interface   │             │         Large Interface         │
  ├─────────────────────┤             ├─────────────────────────────────┤
  │ Deep Implementation │             │   Thin Pass-Through Body        │
  └─────────────────────┘             └─────────────────────────────────┘
```

When shaping an interface, ask:
- Can fewer methods cover every caller without exposing intermediate steps?
- Can parameters be simplified or carried by checked types?
- Can invariants live inside the module rather than in every caller?

## Principles

- **Depth is a property of the interface, not the implementation.** A deep
  module can compose clean internal helpers behind private seams without
  exposing them on its public surface.
- **The deletion test:** imagine deleting the module or helper. If complexity
  vanishes, it was a shallow pass-through; if complexity and invariant checks
  reappear across callers, it earns its keep.
- **The interface is the test surface:** callers and tests cross the same
  seam. Needing friend backdoors into private helpers usually signals the seam
  is in the wrong place.
- **One adapter is a hypothetical seam; two adapters make a real one.** Do not
  introduce a seam or virtual interface for a single concrete user.

## Designing for testability

1. **Inject dependencies at the seam rather than hard-coding globals:**
   pass a clock, memory source, or controller adapter into `:core` logic so it
   builds and tests on the host (`sampler:core`, `sched_balance`).

   ```cpp
   // Testable: pure core depends on an explicit clock/sink seam.
   auto record_sample(Recorder &recorder, u64 now_ns, Frame const &frame) -> Status;

   // Hard to test: pulls hidden global CPU/clock state directly.
   auto record_sample(Frame const &frame) -> Status;
   ```

1. **Return values instead of mutating hidden state:** return `ktl::Result<T>`,
   `ustl::Option<T>`, or a plain value struct so callers and tests inspect
   outcomes directly.
1. **Minimize surface area:** fewer public methods and parameters mean fewer
   illegal call sequences and simpler tests.

## Rejected framings

- **Depth as lines-of-code ratio:** rewards padding implementations; measure
  depth by caller leverage and invariant locality instead.
- **"Interface" as public method syntax alone:** ignores locking, lifetime,
  and ordering preconditions that callers must obey.

## Going deeper

- **Deepening a cluster given its dependencies:** see
  [DEEPENING.md](DEEPENING.md).
- **Exploring radically different interfaces in parallel:** see
  [DESIGN-IT-TWICE.md](DESIGN-IT-TWICE.md).
