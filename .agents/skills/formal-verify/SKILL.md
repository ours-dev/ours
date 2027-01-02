---
name: formal-verify
description: Formal modeling and explicit-state verification workflow for high-risk kernel state machines, concurrency protocols, lock/wait-queue interleavings, reclamation races, and critical invariants using Python explicit-state model checking, TLA+, or Lean. Load when designing or auditing mechanisms where missed states, subtle races, deadlocks, lost wakeups, or invariant violations cannot be ruled out by unit tests or code inspection alone.
---

# Formal Verification

Use formal modeling to exhaustively explore interleavings, expose missing
states, and disprove broken locking or reclamation protocols **before** they
harden into kernel code.

## When to use

Apply this skill whenever a design or bug involves:
- Multi-lock backoff or hand-off protocols (`ChainLockTransaction`, PI chain
  walks, owner replacement)
- Wait-queue park/wake/timeout/kill/suspend races where a missed wakeup or
  double wake hangs or corrupts a thread
- Context-switch or teardown quiescence (`on_cpu`, `Publishing`/`Dying`/
  `Inactive`, `IrqRcu` grace periods, `Arc::try_adopt` reclaim)
- Lock-free or mixed atomic/lock state machines (`SeqLock`, packed atomics,
  per-CPU cache + IPI drain)
- Core arithmetic or structural invariants (CBS/EDF lag conservation, buddy
  block alignment, range-splitting invariants)

Skip it for straightforward single-lock CRUD, mechanical refactors, or pure
functions already covered exhaustively by host tests.

## Choosing the tool (what works in this repo today)

| Method | Best for | Availability in this repo | Precedent |
|--------|----------|---------------------------|-----------|
| **Python explicit-state BFS/DFS model (`model.py`)** | Concurrency protocols, lock hand-off, wait-queue/switch interleavings, deadlock and liveness over small finite actors (2 CPUs, 2–3 threads) | **Always available (`/usr/bin/python3`, zero install)** — default choice for protocol checks | `.agents/tasks/sched-core/model.py`, `sched-block-unlocked/model.py`, `mutex-convoy/model.py` |
| **TLA+ / TLC** | Larger state spaces, symmetry reduction, temporal fairness properties (`WF`/`SF`) | Optional (check `which tlc`; not installed by default on this machine) | Standard TLA+ spec in `.agents/tasks/<topic>/` |
| **Lean** | Unbounded algebraic/arithmetic proofs (fixed-point bounds, lag conservation, data-structure invariants over all inputs) | Optional (check `which lean`; not installed by default) | Proof file in `.agents/tasks/<topic>/` |

Do not block verification waiting for `tlc` or `lean` when a 200-line Python
explicit-state explorer can check every reachable interleaving in seconds.

## The four kernel modeling patterns

1. **Multi-lock backoff and cycle freedom (`ChainLock` / PI chains):**
   - *Actors:* 2–3 threads/CPUs holding monotonic tokens, acquiring overlapping
     locks (`m_pi_lock`, `WaitQueueBase::m_lock`, owner chain).
   - *Safety:* no two actors hold the same lock; no lock leaks on backoff.
   - *Liveness:* from every reachable state, the oldest active token can still
     complete its transaction (no deadlock or mutual starvation).
1. **Wait-queue park / wake / timeout / kill race:**
   - *Actors:* parking thread, waker, timer IRQ (`trylock_or_cancel`), killer.
   - *Safety:* no thread is both queued and running; no double wake/dequeue.
   - *Liveness:* every woken/killed/timed-out thread eventually becomes
     runnable or exits (zero lost wakeups).
1. **Concurrent teardown and reclamation (`on_cpu` / `IrqRcu` / `try_adopt`):**
   - *Actors:* reader/CPU/waker/stealer/reaper racing across `Dying -> Dead ->
     Free` or `Publishing -> Active -> Inactive -> Free`.
   - *Safety:* no actor reads, switches onto, or re-queues a freed object/stack.
   - *Liveness:* every teardown eventually reaches `Free` without hanging.
1. **Mixed atomic + lock hand-off (`Publishing`, `SeqLock`, `FramePcpuCache`):**
   - *Actors:* writer publishing/invalidating state, concurrent fault/reader,
     IPI drain or reclaimer.
   - *Safety:* no reader observes half-initialized state or stale PTEs after
     frame reuse.

## Writing a rock-solid `model.py` (the repo pattern)

Save the model at `.agents/tasks/<topic>/model.py` (see
`.agents/tasks/sched-core/model.py` as the gold-standard template):

1. **Model each atomic step or lock-held section as one transition:** keep
   state immutable (`freeze`/`thaw` nested tuples) so Python's `set`
   deduplicates visited states cleanly. State explicitly in the docstring what
   is abstracted away (e.g. sequential consistency assumed; memory-order
   pairing argued separately in code via `concurrency-and-locking.md`).
1. **Explore with BFS (`collections.deque`) and store parent edges:** BFS
   guarantees any counterexample is the **shortest possible interleaving** and
   prints the exact step-by-step trace.
1. **Check both safety and deadlock/progress:**
   - *Safety:* assert every invariant on every newly reached state.
   - *Progress / deadlock:* build the reverse transition graph over all
     reachable states and verify via reverse BFS that from every state where an
     actor is mid-operation, there exists a path to completion (no dead-end
     component).
1. **Mandatory mutation testing (`--mutate NAME`):** add one deliberate fault
   per critical guard in the design (e.g. `wake-no-wait`, `place-before-clear`,
   `skip-recheck`) and assert that **every mutation triggers a violation**. A
   model that still passes when you remove a required lock or check is testing
   nothing.

## Process

1. **Start from the caller's contract:** define externally visible states and
   transitions before encoding internal fields (align with Stage 2 of
   `kernel-design`).
1. **Keep the state space small enough for exhaustive search:** 2 CPUs + 2–3
   threads/objects usually catches every interleaving bug while finishing in
   under 10 seconds. Print visited state count and elapsed time.
1. **Dissect every counterexample:** treat every failing trace as a real design
   defect until proven a modeling bug. Fix the design — never weaken the
   invariant to force a pass.
1. **Bridge verified invariants back to code and tests:**
   - Every modeled precondition becomes a `DEBUG_ASSERT`/`ASSERT`, lock
     annotation, or type constraint (`modern-cpp-development`).
   - Every discovered counterexample or critical mutation becomes a targeted
     `KTEST` or host regression test (`test-driven-development`).
   - Record the model command, state count, mutations verified, and modeling
     assumptions in `.agents/tasks/<topic>/DESIGN.md` or `RESULT.md`.

## Verification checklist

- [ ] Externally visible states, failure paths, and teardown transitions are
      modeled from the caller's view
- [ ] Both safety invariants and progress/deadlock freedom were exhaustively
      checked over all reachable states (state count recorded)
- [ ] At least one `--mutate` fault per critical guard was run and confirmed
      to fail (proving the model is non-vacuous)
- [ ] Every counterexample was fixed at the design level and turned into a code
      assertion or regression test
- [ ] Modeling assumptions (what was abstracted away, e.g. memory ordering) are
      stated explicitly in the model docstring and task record
