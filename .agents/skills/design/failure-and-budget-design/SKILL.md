---
name: failure-and-budget-design
description: Quantitative resource/performance budgeting and fault-domain resilience (FMEA) framework for systems design. Use before implementing performance-sensitive paths, storage/IPC/driver services, or high-reliability subsystems to calculate hot-path latency/memory/stack budgets and design crash isolation, OOM/NoSpace recovery, overload shedding, and graceful degradation ("性能预算怎么算", "故障隔离和恢复怎么设计", "雪崩/OOM/满盘怎么处理", "做个容错和容量评估", "FMEA for X", "latency and memory budget for X"). Pairs with `system-architecture` and `protocol-and-api-design`.
---

# Failure and Budget Design

A system design without **numbers** and **failure paths** is only a wish.
Before writing code for any non-trivial service, storage engine, IPC pipeline,
or hot path, attach two concrete tables: a **Resource & Hot-Path Budget** and a
**Failure Mode & Effects Analysis (FMEA) Matrix**.

## Reference Map

| Need | Reference |
|------|-----------|
| Systems latency/cost numbers, hot-path budget table, `ours perf` measurement hooks | [references/budgets-and-sizing.md](references/budgets-and-sizing.md) |
| Fault-domain isolation rules, 10 classic system failure modes, FMEA & recovery patterns | [references/fault-domains-and-fmea.md](references/fault-domains-and-fmea.md) |

## Part 1: Quantitative Resource & Hot-Path Budget

Consult [budgets-and-sizing.md](references/budgets-and-sizing.md) and fill in
actual numbers (order-of-magnitude estimates are mandatory; "fast" is not a
budget):

| Metric | Target Budget | Cost Driver | How We Measure (`ours`) |
|---|---|---|---|
| Latency per op (p50 / p99) | e.g. < 5 us / < 50 us | syscalls, locks, I/O | `./ours perf ab`, `perf steps` |
| Syscalls / IPC hops per op | e.g. 0 (batched) or 1 | control vs data plane | trace / `perf flamegraph` |
| Data copies per op | e.g. 0 (shared VMO) or 1 | framing / user-copy | code audit / `perf flamegraph` |
| Dynamic allocations per op | e.g. 0 on hot path | slab/heap contention | host test / alloc-fail test |
| Memory per active entity | e.g. <= 256 B / handle | metadata amplification | `static_assert(sizeof(...))` |
| Kernel / IRQ stack depth | e.g. <= 512 B frame | local buffers / unwind | `perf size` / frame-size warn |

**Gate:** if the back-of-the-envelope sum already exceeds the target budget
(e.g., 4 synchronous IPC hops for a 4 KiB read), fix the architecture **now**
rather than promising "we'll optimize later."

## Part 2: Fault-Domain & FMEA Matrix

Consult [fault-domains-and-fmea.md](references/fault-domains-and-fmea.md). For
every boundary, dependency, and shared resource, enumerate what fails and how
the system survives without corrupting state or cascading:

| Failure Mode | Trigger | Blast Radius | Detection | Recovery / Degradation | Verification Test |
|---|---|---|---|---|---|
| Peer / driver crash mid-op | Process exits / fault | Single session / device | `PeerClosed` signal | Reclaim resources, fail in-flight ops, optional bounded restart | Kill-peer integration test |
| OOM / allocator refusal | `NoMem` mid-mutation | Single request | Fallible return | Prepare-before-commit or full rollback; zero partial leaks | Alloc-failure injection test |
| Storage full (`NoSpace`) | Disk / journal hits 100% | Write path only | Block alloc error | **Delete/truncate must still work!** Reserve headroom or COW-free path | Full-volume truncate/unlink test |
| Slow consumer / full queue | Producer >> consumer | Slow client only | Ring/credit full | Backpressure (`ShouldWait`) or shed load; never block healthy clients | Bounded-queue saturation test |
| Partial write / power loss | Crash mid-multi-block write | Uncommitted op only | Checksum / seqno | Atomic commit point (WAL / COW root swap); replay or roll back | Torn-write host test |

## Part 3: The Five Non-Negotiable Resilience Rules

1. **Cleanup and deletion must work under exhaustion:** freeing memory, closing
   handles, truncating a full filesystem, or stopping a stuck service must
   never require allocating new memory or disk blocks to succeed.
1. **Isolate slow or faulty peers:** never let one unresponsive client stall a
   shared server thread or exhaust a global buffer pool shared by healthy
   clients.
1. **Bound every retry and restart:** retries need a hard cap, exponential
   backoff + jitter, and only apply to idempotent transient errors — never
   blind-loop on permanent errors (`InvArgs`, `NoSpace`, `PermDenied`).
1. **Prepare before commit:** allocate memory, validate inputs, and acquire
   resources **before** mutating shared or persistent state so failure paths
   leave the old invariant intact.
1. **Make degradation observable:** every dropped event, backpressure stall,
   retry, or fallback must increment a monotonic counter visible via
   `./ours run monitor` or logs — silent degradation hides outages until they
   become catastrophic.

## Part 4: Verify Under Stress Before Calling Done

A budget or resilience claim is unverified until exercised:
- **Hot-path claim:** run `./ours perf ab` or `./ours perf steps` /
  `./ours perf size` before and after.
- **Exhaustion claim:** write a deterministic host test injecting OOM,
  `NoSpace`, full ring, or torn writes.
- **Concurrency/race claim:** run `--repeat 20` (`./ours test 'Suite.*'
  --repeat 20`), `--profile asan,tsan`, or model-check with `formal-verify`.
