---
name: formal-verify
description: Formal modeling and proof-checking workflow for high-risk state machines, concurrency protocols, lock/wait-queue interleavings, and critical invariants using model checking (such as TLA+) or theorem proving (such as Lean). Load when designing or auditing mechanisms where missed states, subtle races, deadlocks, or invariant violations cannot be ruled out by unit tests or code inspection alone.
---

# Formal Verification

Use formal modeling and proof checking to expose missing states,
interleaving hazards, and invariant violations before they harden into
code.

## When to Use

Apply this skill when the change involves:

- A non-trivial state machine or object lifecycle with concurrent
  transitions, teardown races, or multiple failure paths
- Locking protocols, wait queues, priority inheritance, memory reclaim,
  or cross-CPU synchronization where rare interleavings can deadlock,
  livelock, or violate ownership
- Core algorithmic, arithmetic, or structural invariants where sampling
  a few test cases leaves large classes of edge cases unchecked

Skip it for straightforward plumbing, mechanical refactors, or localized
logic already well-covered by direct unit and runtime tests.

## Choosing the Method

- **State-space model checking (e.g., TLA+ / TLC)**: Choose this when
  the risk lies in **concurrency, protocol steps, or state transitions**.
  Model checking exhaustively explores reachable states to verify that
  every state is handled, safety invariants hold across all
  interleavings, and liveness/progress properties are not broken.
- **Theorem proving (e.g., Lean)**: Choose this when the risk lies in
  **logical, algebraic, or structural invariants**—for example, proving
  that an algorithm, bounds calculation, or data-structure transform
  preserves its contract over all valid inputs without relying on finite
  state bounds.

## Process

1. **Start from the caller's view.** Define the externally visible
   states, operations, and observable contract before encoding internal
   mechanics. Make illegal and boundary transitions explicit rather than
   leaving them implicit.
2. **Abstract to the real hazard.** Model the protocol, ownership, and
   synchronization rules—not implementation boilerplate. Keep the model
   small enough for exhaustive exploration while preserving every
   interleaving or edge condition that can break the invariant.
3. **State explicit properties.** Write down the safety invariants that
   must always hold (such as exclusive ownership, valid state
   transitions, absence of deadlock or lost wakeups) and, where
   applicable, liveness properties.
4. **Run the checker and dissect counterexamples.** Treat every failing
   trace or unprovable obligation as a real design defect until shown to
   be a modeling mismatch. Trace the counterexample back to the design
   and fix the underlying cause rather than weakening the invariant to
   make the check pass.
5. **Bridge back to code and tests.** Translate the verified invariants
   into runtime assertions and targeted tests—turning any discovered
   counterexamples into regression cases. Record the model scope,
   assumptions, and verdict in the task's `DESIGN.md` or `RESULT.md`.

## Verification

- [ ] Externally visible states and transitions were modeled from the
      caller's perspective before internal detail
- [ ] Every reachable state, boundary condition, and failure/teardown
      transition is accounted for
- [ ] Safety invariants (and liveness, when relevant) were checked by a
      machine rather than assumed by inspection
- [ ] Any counterexample was resolved at the design level and converted
      into a test or assertion in code
- [ ] Model assumptions and limits (what was abstracted away) are stated
      explicitly in the task record
