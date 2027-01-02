---
name: performance-engineering
description: Measurement-driven performance profiling, bottleneck analysis, and paired A/B optimization workflow for ours. Use whenever investigating slowness, high latency, lock contention, excessive allocations, code bloat, or optimizing hot paths ("性能优化", "热点分析", "火焰图", "为什么这么慢", "A/B 压测对比", "profile this path", "optimize latency or throughput"). Uses `./ours perf` (`ab`, `stats`, `flamegraph`, `size`, `steps`) and `./ours run monitor`. Not for pre-implementation budgets (failure-and-budget-design).
---

# Performance Engineering

Optimize **only what you have measured**, and keep an optimization **only if
paired measurement proves a real win**. Guessing bottlenecks wastes complexity
on cold code and often regresses I-cache or contention.

## Reference Map

| Need | Reference |
|------|-----------|
| Tool selection (`perf ab`, `flamegraph`, `steps`, `size`, `monitor`), QEMU TCG pitfalls, A/B stats | [references/profiling-and-ab.md](references/profiling-and-ab.md) |

## The 5-Step Optimization Loop

### 1. Define the Target Workload and Metric

State before touching code:
- Exact benchmark or command (`ktest`, `benches/`, or userspace workload).
- Primary metric: instruction count (`./ours perf steps`), executed code bytes
  (`./ours perf size`), paired throughput/latency (`./ours perf ab`), or
  per-CPU counter (`./ours run monitor`).
- Secondary guardrails: memory overhead, binary size, and worst-case tail
  latency (never trade a 5% average win for a 10x tail spike).

### 2. Capture a Reproducible Baseline Profile

Consult [profiling-and-ab.md](references/profiling-and-ab.md):
- **Where is time spent?** Capture a kernel flame graph
  (`./ours perf flamegraph`) or sample live counters (`./ours run monitor`).
- **How many instructions / bytes?** Run `./ours perf steps` and
  `./ours perf size` on the hot entry point.
- **Under QEMU TCG:** never rely on a single wall-clock reading (host jitter
  and JIT translation noise swamp small deltas). Use deterministic instruction
  counts (`./ours perf steps`) or paired A/B sampling (`./ours perf ab`).

### 3. Form One Falsifiable Hypothesis

Point to a specific cost mechanism visible in the profile:
- Cache misses / pointer chasing -> compact layout, flat arrays, fewer
  indirections.
- Lock contention / cache-line bouncing -> per-CPU partitioning (`CpuLocal`),
  lockless read path, or shorter critical sections.
- Syscall / IPC / IPI overhead -> batching (`EventRing`), coalesced TLB
  shootdowns, or zero-copy VMO reuse.
- I-cache bloat / redundant instantiations -> outline cold paths, type-erased
  base (`modern-cpp-development/references/techniques.md`).
- Unnecessary allocations or copies -> stack/slab reuse, `std::span` views,
  `[[clang::trivial_abi]]` register returns.

### 4. Change One Variable and Prove with Paired A/B

- Apply one focused change (do not mix 4 unrelated tweaks into one benchmark).
- Run paired A/B comparison across the baseline and modified trees:
  `./ours perf ab` followed by `./ours perf stats`.
- Record sample count, median/p95, effect size, and whether the confidence
  interval excludes zero. If the win is within noise, **revert** — simplicity
  beats unverified cleverness.

### 5. Verify Correctness and Record Evidence

- Run the full scoped tests (`./ours test`) plus `--profile tsan` if touching
  concurrency/atomics.
- Record the before/after numbers and exact commands in the commit message or
  `RESULT.md` so future regressions have a concrete baseline.
