---
name: system-architecture
description: Cross-subsystem and full-system architecture design framework covering service/module decomposition, trust and failure domains, data vs control plane separation, orthogonal multi-option trade-off analysis, and incremental migration (strangler fig). Use when designing a new subsystem, userspace OS service, driver stack, tooling pipeline, or cross-layer architecture ("系统怎么架构", "服务怎么拆分", "跨层架构设计", "架构方案对比", "做一个系统设计 RFC", "design the architecture for X", "how should we structure subsystem X"). Pairs with `kernel-design` (for in-kernel locking, execution contexts, and reclamation), `protocol-and-api-design` (for IPC/ABI contracts), and `failure-and-budget-design` (for FMEA and resource budgets).
---

# System Architecture

Design **coherent, evolvable systems** before writing code: clear subsystem
boundaries, explicit trust and failure domains, acyclic dependencies, honest
multi-option trade-offs, and a safe incremental migration path.

Use this skill for **cross-subsystem, userspace service, driver-stack, tooling,
or whole-system architecture**. When a mechanism touches in-kernel execution
contexts, spinlocks, RCU/reclamation, or kernel ADRs, pair with `kernel-design`
(which also enforces User-First Design for `kernel/` per `docs/goals.md`).

## Reference Map

| Need | Reference |
|------|-----------|
| Decomposition patterns, control vs data plane, service boundaries, anti-patterns | [references/decomposition-patterns.md](references/decomposition-patterns.md) |
| RFC / `DESIGN.md` structure, 1-way vs 2-way door analysis, strangler migration | [references/rfc-and-migration.md](references/rfc-and-migration.md) |

## The 6-Gate System Architecture Protocol

Work through all six gates in order. A failed gate loops back to the gate that
fed it rather than proceeding with a hand-wave.

### Gate 1: Problem Frame, Scope, and Non-Goals

Before drawing any box, pin down:
- **Concrete callers and workloads:** who uses this system today and next, with
  expected scale (objects, concurrency, throughput, latency class).
- **Explicit non-goals:** at least three things the design deliberately does
  **not** solve (prevents speculative over-engineering).
- **Binding constraints:** existing ABIs, hardware limits, security boundaries,
  boot-order dependencies, or backward-compatibility requirements.

**Fails when:** requirements are vague buzzwords ("scalable", "clean") or
non-goals are empty. If intent itself is unclear, load `interview-me` first.

### Gate 2: Domain Decomposition and Trust Boundaries

Split the system into components where **each component owns one cohesive
invariant**. Consult
[decomposition-patterns.md](references/decomposition-patterns.md):
- **Responsibility table:** for every component, list (1) what state/invariant
  it owns, (2) its trust/privilege level (kernel, privileged service,
  unprivileged driver, client, host tool), and (3) what it explicitly refuses
  to know.
- **Control plane vs data plane:** separate slow/rare setup, discovery, policy,
  and recovery from the hot I/O or execution path.
- **Failure-domain boundary:** state which components can crash and restart
  independently without taking down the rest of the system.

**Fails when:** two components both mutate the same source of truth, a
component owns no invariant (pure pass-through), or untrusted input crosses a
privilege boundary without an explicit validation choke point.

### Gate 3: Dependency DAG and Data/Control Flow

Draw the architecture explicitly (ASCII or Mermaid) and verify:
- **Strict dependency direction:** dependencies form a DAG. Lower layers never
  import or call higher-layer policy directly; upward notifications use
  registered callbacks, signals, or event channels.
- **End-to-end flow trace:** trace one happy-path request and one
  teardown/error path hop by hop across every boundary.
- **Single source of truth:** for every piece of state (handles, mounts,
  leases, routing tables, caches), name the single authoritative owner and how
  derived caches invalidate.

**Fails when:** two services depend on each other synchronously (deadlock/boot
cycle), or state is duplicated with no single owner or invalidation rule.

### Gate 4: Orthogonal Options and Irreversible Decisions

Never present one design as inevitable. Compare **2 to 3 genuinely distinct
structural architectures** (not "good option vs strawman"):
- Compare across the active decision axes: complexity, latency/copies,
  isolation/blast radius, testability, and future extensibility.
- Mark **one-way doors** (hard to reverse: wire ABI, persistent on-disk layout,
  trust boundary, core ownership model) vs **two-way doors** (easy to change:
  internal data structure, heuristic, local helper). Spend design rigor on
  one-way doors; keep two-way doors simple.
- State clearly **why each rejected option was set aside** and what change in
  requirements would make you revisit it.

**Fails when:** alternatives differ only in naming/cosmetics, or a one-way door
is chosen silently without stating its reversal cost.

### Gate 5: Interfaces, Budgets, and Failure Modes

Hand off the critical cross-cutting checks before locking the architecture:
- **Contracts:** load `protocol-and-api-design` for any IPC protocol, wire
  format, shared-memory ring, capability interface, or public subsystem API.
- **Budgets & resilience:** load `failure-and-budget-design` to attach a
  quantitative hot-path/resource budget and FMEA fault matrix.
- **Concurrency:** load `kernel-design` (for kernel paths) or `formal-verify`
  (when state interleavings cannot be ruled out by inspection).

**Fails when:** boxes are connected by unlabeled arrows ("talks to X") without
specifying transport, backpressure, error semantics, or crash behavior.

### Gate 6: Incremental Evolution and Verification Plan

Consult [rfc-and-migration.md](references/rfc-and-migration.md):
- **No big-bang rewrite** for live subsystems: define a strangler-fig or
  dual-seam migration sequence where every intermediate commit builds, boots,
  and passes tests.
- **Observable acceptance criteria:** concrete host tests, integration/QEMU
  tests, fault-injection scenarios, and quantitative measurements that prove
  the architecture meets Gate 1's goals.
- **Durable record:** write `.agents/tasks/<topic>/DESIGN.md` following
  `.agents/tasks/TEMPLATE.md`, and run `doubt-driven-development` on the final
  proposal before implementing irreversible boundaries.

## Anti-Patterns to Reject on Sight

- **God service / manager:** one component handling routing, storage, caching,
  auth, and lifecycle with no internal invariants.
- **Distributed monolith:** splitting into N services that must deploy, boot,
  and call each other synchronously in lockstep (paying IPC latency while
  getting zero fault isolation).
- **Policy baked into mechanism:** embedding scheduling, placement, retry, or
  naming policy inside a low-level transport or allocator.
- **Speculative plug-in layers:** adding abstract factories, registries, or
  dynamic dispatch for a single implementation with no second caller in sight.
- **Diagram-only design:** pretty boxes with no ownership table, no failure
  path, no numbers, and no migration steps.
