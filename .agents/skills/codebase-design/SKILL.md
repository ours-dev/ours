---
name: codebase-design
description: Deep-module refactoring playbook and shared vocabulary for module boundaries. Use when improving a module's interface, diagnosing shallow wrappers or information leakage, deciding where a testable seam goes ("接口太浅", "接缝放哪", "改成深模块", "拆出可测 seam", "deepen this module"), or when another skill needs deep-module vocabulary. Not for cross-service architecture (system-architecture) or IPC wire contracts (protocol-and-api-design).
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

## Five Shallow-Module Smells

Refactor a boundary whenever you see two or more of these:
1. **Pass-through layer:** wrapper methods forward arguments unchanged to an
   inner object and add no invariant, translation, or lifetime guarantee.
1. **Temporal coupling:** callers must call `init()`, `prepare()`, `arm()`, and
   `commit()` in a secret order, or remember a paired `release()` manually.
1. **Information leakage:** two modules both know the same wire layout, locking
   order, bit encoding, or sentinel value so one change forces synchronized
   edits in both.
1. **Flag-driven branching:** a public function takes booleans or mode enums
   just to behave differently for two callers that really want two focused
   operations (or a deeper internal policy).
1. **Friend-test backdoors:** tests must inspect private fields or call
   internal helpers because the public seam cannot express the scenario.

## The 4-Step Module Deepening Protocol

1. **Map callers and invariants:** list every call site and write down the exact
   invariant each caller currently maintains by hand.
1. **Absorb invariants into types or the module:** move ordering rules into
   RAII guards/proof tokens, move validation inside constructors/factories, and
   collapse multi-step call sequences into one atomic operation.
1. **Place the seam at the right abstraction boundary:** extract a pure `:core`
   library (host-testable, injected clock/sink/storage) or a narrow ops table
   only where two real implementations or a host-test seam justify it.
1. **Run the deletion test:** delete every wrapper, adapter, or helper that no
   longer hides an invariant, and verify tests now cross only the public seam.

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

## Going deeper & Companion Design Skills

- **Deepening a cluster given its dependencies:** see
  [DEEPENING.md](DEEPENING.md).
- **Exploring radically different interfaces in parallel:** see
  [DESIGN-IT-TWICE.md](DESIGN-IT-TWICE.md).
- **Cross-subsystem architecture & service decomposition:**
  `system-architecture`.
- **IPC, wire ABI & capability contracts:** `protocol-and-api-design`.
- **Resource budgets & fault-domain FMEA:** `failure-and-budget-design`.
- **In-kernel execution contexts, locks & reclamation:** `kernel-design`.
