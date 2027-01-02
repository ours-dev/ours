# Systems Latency Numbers, Resource Budgets, and Measurement Hooks

Use these reference figures during Part 1 of `failure-and-budget-design` to
sanity-check architectures before writing code.

## 1. Order-of-Magnitude Hardware & OS Costs (x86-64 / QEMU Guidance)

| Operation | Typical Real Hardware | Relative Cost | Design Implication |
|---|---|---|---|
| L1 cache hit / branch | ~1 ns | 1x | Keep hot metadata in 1–2 cache lines (64–128 B) |
| L3 cache hit | ~10–15 ns | 10x | Avoid pointer chasing across scattered heap nodes |
| Uncontended atomic / spinlock | ~5–15 ns | 10x | Fine per-CPU; breaks down rapidly under cross-core contention |
| Cross-core cache line bounce (contended lock) | ~50–200 ns | 100x | Partition per-CPU (`CpuLocal`) or batch updates |
| DRAM miss | ~60–100 ns | 80x | Compact layouts (`u32` offsets, flat arrays) beat linked lists |
| Syscall round-trip (user -> kernel -> user) | ~100–400 ns | 250x | Batch I/O via `EventRing` instead of 1 syscall per tiny op |
| Context switch / cross-process IPC hop | ~1–5 us | 2,000x | Avoid deep synchronous service chains on hot paths |
| Page fault + zero-fill (4 KiB) | ~1–3 us | 2,000x | Pre-map/reuse VMOs; consider 2 MiB blocks for large working sets |
| Cross-CPU TLB shootdown IPI (8 cores) | ~2–10 us | 5,000x | Batch unmaps/flushes; never shoot down per single page in a loop |
| NVMe 4 KiB random read/write | ~20–100 us | 50,000x | Coalesce extents, pipeline async queues, minimize fsync barriers |

*(Note: under QEMU TCG emulation, absolute times scale up 10–50x, so measure
instruction counts with `./ours perf steps` and paired relative A/B with
`./ours perf ab` rather than trusting raw wall-clock numbers under TCG.)*

## 2. Hot-Path Accounting Checklist

For every hot operation, write the exact equation:

```text
Cost(op) = (#syscalls) + (#IPC hops) + (#page copies) + (#locks taken) + (#heap allocs) + (#disk IOs)
```

Check these specific traps in `ours`:
- **Kernel stack budget:** kernel and IRQ stacks are fixed and small. Never put
  multi-KiB buffers, large unwind states, or deep recursive structs on the
  stack; check frame sizes and use `static_assert(sizeof(T) <= ...)` on stack
  locals.
- **Metadata amplification:** calculate `bytes_per_object * max_objects`. For
  example, 400 B per VMA x 50,000 mappings = 20 MiB; unbounded per-page structs
  explode linearly with RAM size.
- **O(N) hidden inside O(1) calls:** watch for linear scans of handle tables,
  mapping trees, directory blocks, or dirty lists on every read/write. State
  the asymptotic complexity explicitly (`O(1)`, `O(log N)`, `O(K)` where `K`
  is bounded).

## 3. Measuring in `ours`

Always pair a budget with the exact command that measures it:
- **Paired A/B benchmark:** `./ours perf ab` + `./ours perf stats`
- **Instruction count between entry points:** `./ours perf steps`
- **Executed code size (I-cache footprint):** `./ours perf size`
- **Kernel CPU flame graph:** `./ours perf flamegraph`
- **Live per-CPU counters & task queue:** `./ours run monitor`
- **Sanitizers (host memory/race budgets):** `./ours test --profile asan,tsan`
