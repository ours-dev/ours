# Profiling Tools, QEMU TCG Pitfalls, and Paired A/B Benchmarking

Use this guide during Steps 2 and 4 of `performance-engineering`.

## 1. Choosing the Right `ours` Measurement Tool

| Question | Command | Best For |
|---|---|---|
| Which functions burn CPU? | `./ours perf flamegraph` | Finding unexpected hot functions, deep call stacks, spinlock waits |
| How many guest instructions does op X execute? | `./ours perf steps` | Exact, jitter-free micro-optimization proof (immune to host CPU noise!) |
| How big is the hot code footprint? | `./ours perf size` | Detecting template bloat, inlining mistakes, ABI spill code |
| Is branch B faster than branch A? | `./ours perf ab` + `./ours perf stats` | Paired interleaved runs controlling for thermal/host drift |
| What are live per-CPU counters doing? | `./ours run monitor` | Watching context switches, wakes, page faults, spinlocks, block I/O |

## 2. QEMU TCG Benchmarking Pitfalls

When benchmarking under software emulation (QEMU TCG):
1. **Never compare raw wall-clock times taken minutes apart:** host background
   load and CPU frequency scaling easily create 15–30% fake speedups. Always
   interleave A and B runs (`./ours perf ab`).
1. **TCG exaggerates instruction count and hides microarchitectural effects:**
   branch misprediction and L1/L2 cache misses behave differently under TCG
   than on silicon. Pair instruction-count checks (`./ours perf steps`) with
   hardware-principled cache/contention reasoning (`failure-and-budget-design`).
1. **Warm up JIT translation blocks:** discard the first warmup iteration so
   TCG translation cost does not pollute steady-state measurements.
1. **Verify `rel` image, not just `dbg`:** `DEBUG_ASSERT` and lockdep checks
   dominate `dbg` profiles; always measure optimizations on the `rel` image
   (`dbg.0`) too.

## 3. Reading A/B Results Honestly

Keep an optimization only when all three hold:
- **Statistically separated:** paired delta consistently favors B across runs
  (check `./ours perf stats` p-value / confidence interval, not just one mean).
- **Practically meaningful:** the gain matters on the target workload (a 0.3%
  micro-benchmark bump is rarely worth adding tricky unsafe code).
- **No hidden cost shift:** verify code size (`./ours perf size`), allocation
  count, and worst-case latency did not regress.
