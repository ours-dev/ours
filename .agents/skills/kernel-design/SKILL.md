---
name: kernel-design
description: Abstract design principles and settled architectural decisions for the ours kernel and system layers. Load it first, before reading or writing code, for any question or task about how something in kernel/ or system/ should be designed, structured, placed, or reviewed — "which layer should X go in", "how should X work", "review X", "X 该放哪一层", "X 怎么设计", "帮我 review 一下" — including syscalls and kernel objects, userabi, memory management, CpuLocal, scheduler and locking, timers, phys and boot, userboot/init, filesystems, and choosing between Zircon and Linux semantics.
---

# Kernel Design

Principles for designing, structuring, and reviewing kernel and system
code in this repository. Detailed, subsystem-specific settled decisions
live in `references/` so this file stays focused on durable architectural
judgment.

## Design Principles

1. **Ground in precedent, not guesswork.** Treat Zircon as the default
   behavioral specification, with deliberate Linux exceptions recorded in
   `references/`. Study how the reference assigns responsibility across
   layers before shaping an interface or mechanism, rather than inventing
   ad-hoc semantics.
2. **Start from the caller's contract.** Derive interfaces from real
   caller and userspace requirements. Define the minimal, real contract
   before anything builds on it—no stand-in interfaces or temporary
   workarounds meant to be replaced later. When a call site feels
   awkward, question the abstraction itself, not only its caller.
3. **Respect and repair layering.** Build on the layer below through its
   own abstractions. A defect in a lower layer is a reason to fix it
   there or record it with evidence, never to route around it with a
   parallel mechanism.
4. **Model the full state space from the caller's view.** For any
   lifecycle, protocol, or stateful mechanism, make the state machine
   explicit from the caller's perspective first—what states are
   externally observable, what triggers each transition, and how
   boundary, teardown, and invalid transitions behave—before descending
   into internal mechanics. Cover every reachable state and interleaving,
   not only the normal path.
5. **Make ownership, lifetimes, and synchronization structural.** State
   who owns each object, what invariants hold across its lifetime, and
   which lock or execution context protects each transition. Prefer
   designs whose structure rules out invalid states over designs that
   rely on scattered defensive checks. When concurrency or state-space
   risk is high, escalate to `formal-verify` to model or prove the
   invariant before committing to code.
6. **Pair design and code review.** When reviewing kernel or system
   code, also load `cpp-code-review` for review method and reporting;
   this skill and its `references/` supply the architectural baseline.

## Settled Decisions (`references/`)

Check the matching reference before proposing changes in that domain,
and record newly settled decisions or recurring corrections there with
their rationale:

| Domain | Reference |
|---|---|
| syscalls, kernel objects, userabi, vDSO, layering, trust boundaries | [references/layering.md](references/layering.md) |
| physical memory, MemMap, VmObject, user copies, CpuLocal, allocators | [references/mm.md](references/mm.md) |
| scheduler, threads, locking, wait queues, interrupts, timers, prof | [references/task.md](references/task.md) |
| phys, boot shim, physload, linker script, boot options, userboot/init, filesystems | [references/boot.md](references/boot.md) |
| naming conventions across kernel and system | [references/naming.md](references/naming.md) |

For C++ naming and language conventions, follow
[modern-cpp-development](../language/modern-cpp-development/SKILL.md) and its
[conventions](../language/modern-cpp-development/references/conventions.md),
with Zircon as secondary reference.

## Hands Off

- The Fair/EEVDF discipline (`kernel/kernel/task/fair.cpp` and
  `kernel/include/ours/task/fair.hpp`) belongs to the user: make no
  edits of any kind, including mechanical renames. Record any bugs found
  in `docs/repairs/` instead.
- An empty class, stub function, or uncalled init step is often
  scaffolding for planned work. Never delete one as cleanup; ask or
  leave it alone.
- `WEAK_LINK` on a generic implementation (such as libc `mem*` or NUMA
  stubs) is the hook for a later arch-optimised strong definition. Keep
  it.
