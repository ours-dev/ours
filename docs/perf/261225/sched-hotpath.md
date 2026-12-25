# sched-hotpath: performance report

**Date**: 2026-12-25
**Status**: Done

## Question

How many guest instructions, instruction-counter nanoseconds, and code-closure bytes can be removed from the core scheduling, wakeup, preemption, and context-switch paths (`Scheduler`, `Fair`, `scheduler_common.hpp`, `PreemptionState`, `Balancer`, `IpiService`, `X86Thread::switch_thread`, and `TimerQueue::set_preemption_deadline`) without changing EEVDF fairness, PI rules, or lock-ordering invariants. Addresses `docs/repairs/261103/kernel-task-sched.md` items 7, 8, 14, and 33 and `docs/repairs/261013/kernel-time.md` item 1; started on 2026-12-25 after design review (`.agents/tasks/sched-hotpath/DESIGN.md`).

## Method

- **Tree and build**: `.worktrees/perf-sched-hotpath` (`perf/sched-hotpath`), branched from `baseline/20260824` at `b1646b64`, built into `out/bringup.x86` (`kernel_x86.dbg.0` for release-like code-size and disassembly, `kernel_x86.dbg.1` for in-kernel benchmarks and single-stepped instruction counts).
- **Machine**: QEMU `x86-64` (`tcg`), `SMP=2`, on a macOS host. None of the metrics below requires hardware caches or TLBs except wall-clock timings; instruction counts (`step-count`), `-icount` virtual nanoseconds, and static code-closure bytes are deterministic functions of the compiled path.
- **Commands and metrics**:
  - `insns` (`baseline-insns.csv`, `n = 30`): `SMP=2 ./ours perf step-count --root . --out out/bringup.x86 --label fair --function 'ours::task::Thread::Current::yield()' --command 'switch.bench samples=100000' --intervals 30 --csv <file>`. Exact guest instructions executed on the worker CPU from one entry of `Thread::Current::yield()` to the next.
  - `switch-icount` (`baseline-switch-icount.csv`, `n = 50`): `SMP=2 ./ours ktest --icount --out out/bringup.x86 'switch.bench csv samples=50'`. Virtual nanoseconds per `yield()` under QEMU `-icount` (proportional to total guest instructions across both CPUs).
  - `preemptdeadline-icount` (`baseline-preemptdeadline-icount.csv`, `n = 10` hand-offs of `400` switches each, `n = 100` per piece): `SMP=2 ./ours ktest --icount --out out/bringup.x86 'preemptdeadline.bench all csv'`. Measures full semaphore ping-pong context switch (`hand-off`), deadline sets and device writes per switch, and piece costs (`now()`, `lock`, `set same`, `set new`).
  - `codesize` (`baseline-codesize.csv`): `./ours perf code-size out/bringup.x86/kernel_x86.dbg.0/obj/kernel/products/bin/vmours --within 'ours::task::' --case 'yield=...' --case 'preempt=...' --case 'park=...' --case 'unpark=...'`. Static reachable code bytes, function count, indirect call count, and external callees inside `ours::task::`.

## Baseline

Raw samples in `docs/perf/261225/sched-hotpath/baseline-*.csv` at `b1646b64`:

### Guest instructions per `yield()` (`baseline-insns.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | insns | insns | 30 | 2561 | 2920 | 3003 | 3003 | 3003 | 2828 | 200.7 |

### `switch.bench` under `-icount` (`baseline-switch-icount.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | yield | ns | 50 | 5573 | 8657 | 13808 | 17510 | 18431 | 9280 | 2867 |

### `preemptdeadline.bench` under `-icount` (`baseline-preemptdeadline-icount.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | device writes | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | time | ns/switch | 10 | 6104 | 6104 | 6104 | 6104 | 6104 | 6104 | 0.00791 |
| now() | time | ns/call | 100 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 0 |
| lock | time | ns/call | 100 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 0 |
| set same | time | ns/call | 100 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 0 |
| set new | time | ns/call | 100 | 681.0 | 681.0 | 681.0 | 681.0 | 682.0 | 681.0 | 0.1 |

### Static call-closure size in `dbg.0` (`baseline-codesize.csv`)

- `yield`: `7709` bytes, `24` functions, `18` indirect calls, `10` external callees (`Fair::slice_left` is `2938` B outside the erased closure; `Scheduler::pull_queued` `1785` B + `Balancer::steal_work` `994` B enter through `~AutoPreemptDisabler`).
- `preempt`: `7546` bytes, `22` functions, `18` indirect calls, `10` external callees.
- `park`: `4406` bytes, `17` functions, `12` indirect calls, `10` external callees.
- `unpark`: `2064` bytes, `8` functions, `5` indirect calls, `7` external callees.

## Stages

### Stage 1: single-point slice charging and idle-thread exclusion (`62b6c53f`)

- **Commit**: `62b6c53f` (`perf(sched): centralize slice charging in RunQueueGuard and skip Fair for idle`).
- **Decision and prediction**: approved by the user (`"ok"`, 2026-12-25) as Stage 1 of `.agents/tasks/sched-hotpath/PLAN.md`; no numerical prediction was set.
- **Statistics** (`stage-1-insns.csv`, `stage-1-switch-icount.csv`, `stage-1-preemptdeadline-icount.csv`, `stage-1-codesize.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | insns | insns | 30 | 2251 | 2358 | 2693 | 2694 | 2694 | 2410 | 170.3 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | yield | ns | 50 | 4937 | 8744 | 13748 | 19270 | 20007 | 9278 | 3432 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | device writes | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | time | ns/switch | 10 | 5898 | 5898 | 5898 | 5898 | 5898 | 5898 | 0.0121 |
| now() | time | ns/call | 100 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 0 |
| lock | time | ns/call | 100 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 0 |
| set same | time | ns/call | 100 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 0 |
| set new | time | ns/call | 100 | 681.0 | 681.0 | 681.0 | 681.0 | 682.0 | 681.0 | 0.1 |

- **Code size** (`dbg.0`, `stage-1-codesize.csv`): `yield = 8357` B (`24` fns, `18` indirect), `preempt = 8194` B, `park = 4733` B, `unpark = 2210` B. The direct `Scheduler` closure increases by `+648` B on `yield` because `RunQueue::charge_current()` and `m_exec_runtime += elapsed` moved from behind `Schedule`'s indirect call into `Scheduler::update_runtime()`, which Clang inlines at each `RunQueueGuard` site; meanwhile `Fair` itself shrinks (`Fair::update_thread` drops from `735` B to `644` B, and `Fair::evaluate_next_thread`, `Fair::put_prev_thread`, and `Fair::yield_thread` inline directly into their dispatch thunks).

- **Gain over the baseline**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 2920 | 2358 | 1.24x | -19.3% |

- **Gain over the baseline**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 8657 | 8744 | 0.99x (within noise) | +1.0% |

- **Gain over the baseline**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 6104 | 5898 | 1.03x | -3.4% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 239.0 | 1.00x (within noise) | +0.0% |
| set new | time | ns/call | 681.0 | 681.0 | 1.00x (within noise) | +0.0% |

- **Did it hold**: yes. Removing `3` redundant `Fair::update_thread()` calls per `yield()`, skipping `to_virtual_time()` when `elapsed == 0`, and dropping `Fair::yield_thread()`'s self-cancelling `mark_preempt_pending()` (`Cpu::id()` + `xchgq` on `m_pendings`, plus the matching `xchgq` in `take_pending_local()`) cuts **562 guest instructions per `yield()` (-19.3%, 1.24x)** and **206 ns/switch (-3.4%)** on `preemptdeadline.bench`'s noise-free semaphore hand-off. On `switch.bench` under `SMP=2 --icount`, the minimum drops from `5573` ns to `4937` ns (`-11.4%`), while the median sits within the `3432` ns TCG dual-CPU round-robin spread.

### Stage 2: `MID_WEIGHT == 1.0`, `ffl::Fixed` `64`-bit arithmetic, and `FairRunQueue` loop hoisting (`22d8059d`)

- **Commit**: `22d8059d` (`perf(ffl,fair): anchor MID_WEIGHT at 1.0, retire to_*_time, and hoist runqueue sums`).
- **Decision and prediction**: revised by the user (`"ok"` after asking to replace `to_*_time` with general library primitives, `D2 = 2C`, 2026-12-25); no numerical prediction was set.
- **Statistics** (`stage-2-insns.csv`, `stage-2-switch-icount.csv`, `stage-2-preemptdeadline-icount.csv`, `stage-2-codesize.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | insns | insns | 30 | 1868 | 2309 | 2341 | 2342 | 2342 | 2141 | 224.1 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | yield | ns | 50 | 2348 | 12116 | 12340 | 15913 | 17998 | 11044 | 2569 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | device writes | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | time | ns/switch | 10 | 5325 | 5325 | 5325 | 5325 | 5325 | 5325 | 0 |
| now() | time | ns/call | 100 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 0 |
| lock | time | ns/call | 100 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 0 |
| set same | time | ns/call | 100 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 0 |
| set new | time | ns/call | 100 | 681.0 | 681.0 | 681.0 | 681.0 | 682.0 | 681.0 | 0.1 |

- **Code size** (`dbg.0`, `stage-2-codesize.csv`): `Scheduler`'s direct closure is unchanged (`yield = 8357` B, `preempt = 8194` B, `park = 4733` B, `unpark = 2210` B) because `Fair` still sits behind `Schedule`'s indirect dispatch until Stage 5, while `Fair` itself shrinks dramatically: `Fair::slice_left` drops from `2938` B to `2014` B (`-924` B, `-31.4%`, `0` `__divti3` sites vs `7`), `Fair::update_thread` drops from `644` B to `511` B (`-133` B vs Stage 1, `-224` B vs baseline), `Fair::enqueue_thread` drops from `580` B to `442` B (`-138` B), and `Fair::dequeue_thread` drops from `476` B to `339` B (`-137` B).

- **Gain over Stage 1**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 2358 | 2309 | 1.02x (within noise) | -2.1% |

- **Gain over the baseline**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 2920 | 2309 | 1.26x | -20.9% |

- **Gain over Stage 1**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 8744 | 12116 | 0.72x (within noise) | +38.6% |

- **Gain over the baseline**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 8657 | 12116 | 0.71x (within noise) | +40.0% |

- **Gain over Stage 1**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 5898 | 5325 | 1.11x | -9.7% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 239.0 | 1.00x (within noise) | +0.0% |
| set new | time | ns/call | 681.0 | 681.0 | 1.00x (within noise) | +0.0% |

- **Gain over the baseline**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 6104 | 5325 | 1.15x | -12.8% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 239.0 | 1.00x (within noise) | +0.0% |
| set new | time | ns/call | 681.0 | 681.0 | 1.00x (within noise) | +0.0% |

- **Did it hold**: yes. Eliminating all runtime `128`-bit `__divti3` divisions through `ffl::Fixed` (`operator/` `64`-bit `idivq` fast path, `mul_ceil` `>> 16` shift, `div_floor`/`div_ceil`) and hoisting `FairRunQueue::sums()` cuts **another 573 ns/switch (-9.7%, 1.11x)** on `preemptdeadline.bench`'s deterministic hand-off (`stddev = 0`, cumulative **-779 ns/switch, -12.8%** vs baseline). In `step-count`, both bimodal modes of `switch.bench` drop by **352 to 383 guest instructions per `yield()`** (`min: 2251 -> 1868`, `p90/max: 2694 -> 2342`, `mean: 2410 -> 2141`; cumulative `min -693` insns / `-27.1%`, `median 2920 -> 2309` / `-20.9%`), and `switch.bench`'s `-icount` minimum drops from `4937` ns to `2348` ns (`2.37x` below baseline's `5573` ns, while its dual-CPU TCG median remains noisy).

### Stage 3: reschedule control-flow cleanup, hard-affinity fast path, and `NoIrqSave` guards (`c64c1412`)

- **Commit**: `c64c1412` (`perf(sched): streamline reschedule control flow and avoid redundant IrqSave`).
- **Decision and prediction**: approved by the user (`"ok"`, 2026-12-25) as Stage 3 of `.agents/tasks/sched-hotpath/PLAN.md`; no numerical prediction was set.
- **Statistics** (`stage-3-insns.csv`, `stage-3-switch-icount.csv`, `stage-3-preemptdeadline-icount.csv`, `stage-3-codesize.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | insns | insns | 30 | 1832 | 1833 | 2273 | 2274 | 2274 | 1946 | 192.3 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | yield | ns | 50 | 4086 | 11844 | 12917 | 16535 | 16845 | 10521 | 3076 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | device writes | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | time | ns/switch | 10 | 5335 | 5335 | 5335 | 5335 | 5335 | 5335 | 0 |
| now() | time | ns/call | 100 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 0 |
| lock | time | ns/call | 100 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 0 |
| set same | time | ns/call | 100 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 0 |
| set new | time | ns/call | 100 | 681.0 | 681.0 | 681.0 | 681.0 | 682.0 | 681.0 | 0.1 |

- **Code size** (`dbg.0`, `stage-3-codesize.csv`): `yield` drops from **`8357` B to `4705` B** (`-3652` B / `-43.7%` vs Stage 2; `-3004` B / `-39.0%` vs baseline's `7709` B), from `24` functions to `19` and from `18` indirect calls to `12` (`Scheduler::pull_queued` `2106` B, `Balancer::steal_work` `994` B, `PreemptionState::flush_pending_local` `87` B, and `Balancer::balance_if_due` `93` B leave `yield()`'s call closure; `Scheduler::reschedule_common` shrinks from `1011` B to `806` B and `Scheduler::prepare_next_thread` from `835` B to `770` B). `preempt` drops from `8194` B to `8034` B (`-160` B), `park` from `4733` B to `4599` B (`-134` B), and `unpark` from `2210` B to `2179` B (`-31` B).

- **Gain over Stage 2**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 2309 | 1833 | 1.26x | -20.6% |

- **Gain over the baseline**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 2920 | 1833 | 1.59x | -37.2% |

- **Gain over Stage 2**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 12116 | 11844 | 1.02x (within noise) | -2.2% |

- **Gain over the baseline**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 8657 | 11844 | 0.73x (within noise) | +36.8% |

- **Gain over Stage 2**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 5325 | 5335 | 1.00x | +0.2% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 239.0 | 1.00x (within noise) | +0.0% |
| set new | time | ns/call | 681.0 | 681.0 | 1.00x (within noise) | +0.0% |

- **Gain over the baseline**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 6104 | 5335 | 1.14x | -12.6% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 239.0 | 1.00x (within noise) | +0.0% |
| set new | time | ns/call | 681.0 | 681.0 | 1.00x (within noise) | +0.0% |

- **Did it hold**: yes. In `step-count` (`dbg.1`), `yield()` drops to a **median of `1833` instructions** (`-476` insns / `-20.6%` vs Stage 2; cumulative **`-1087` insns / `-37.2%` / `1.59x` vs baseline**), with `min` falling from `1868` to `1832` (`-36`) and `max` from `2342` to `2274` (`-68`). In `dbg.0` (release), `yield()`'s static call closure shrinks by **`3652` B (`-43.7%`)** and `reschedule_common()` shrinks by **`205` B (`-20.3%`)**. Note that in `dbg.1` (`preemptdeadline.bench`), `NoIrqSavePolicy::pre_validate()` executes `DEBUG_ASSERT(::arch::irqs_disabled())` (`pushfq` + test), making `NoIrqSave` roughly instruction-neutral in debug builds (`5325` vs `5335` ns, `+0.2%`) while compiling to zero instructions in `dbg.0` (eliminating `pushfq; cli` and `popfq` completely in release builds).

### Stage 4: single-word `PreemptionState`, atomic `relaxed` pending mask, and inline CPU/IPI fast paths (`cf9a727f`)

- **Commit**: `cf9a727f` (`perf(sched): use single-word PreemptionState and atomic relaxed pending mask`).
- **Decision and prediction**: approved by the user (`"ok"`, 2026-12-25) as Stage 4 of `.agents/tasks/sched-hotpath/PLAN.md`; no numerical prediction was set.
- **Statistics** (`stage-4-insns.csv`, `stage-4-switch-icount.csv`, `stage-4-preemptdeadline-icount.csv`, `stage-4-codesize.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | insns | insns | 30 | 1773 | 2214 | 2215 | 2215 | 2215 | 2009 | 223.8 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | yield | ns | 50 | 1912 | 10272 | 11775 | 12564 | 13282 | 9052 | 2777 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | device writes | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | time | ns/switch | 10 | 5221 | 5221 | 5221 | 5221 | 5221 | 5221 | 0.0121 |
| now() | time | ns/call | 100 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 0 |
| lock | time | ns/call | 100 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 0 |
| set same | time | ns/call | 100 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 0 |
| set new | time | ns/call | 100 | 681.0 | 681.0 | 681.0 | 681.0 | 681.0 | 681.0 | 0 |

- **Code size** (`dbg.0`, `stage-4-codesize.csv`): `yield` drops from `4705` B to **`4526` B** (`-179` B vs Stage 3; cumulative **`-3183` B / `-41.3%`** vs baseline's `7709` B), `18` functions, `12` indirect calls, and `9` external callees (`::read_cpu` / `Cpu::id()` disappears completely across `yield`, `preempt`, `park`, and `unpark`; `Thread::Current::yield` shrinks from `106` B to `47` B). `park` drops from `4599` B to `4479` B (`-120` B), `unpark` from `2179` B to `2083` B (`-96` B), and `preempt` from `8034` B to `7990` B (`-44` B).

- **Gain over Stage 3**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 1833 | 2214 | 0.83x (within noise) | +20.8% |

- **Gain over the baseline**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 2920 | 2214 | 1.32x | -24.2% |

- **Gain over Stage 3**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 11844 | 10272 | 1.15x | -13.3% |

- **Gain over the baseline**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 8657 | 10272 | 0.84x (within noise) | +18.7% |

- **Gain over Stage 3**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 5335 | 5221 | 1.02x | -2.1% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 239.0 | 1.00x (within noise) | +0.0% |
| set new | time | ns/call | 681.0 | 681.0 | 1.00x (within noise) | +0.0% |

- **Gain over the baseline**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 6104 | 5221 | 1.17x | -14.5% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 239.0 | 1.00x (within noise) | +0.0% |
| set new | time | ns/call | 681.0 | 681.0 | 1.00x (within noise) | +0.0% |

- **Did it hold**: yes. Both bimodal modes of `step-count` drop deterministically by **59 instructions per `yield()`** (`min: 1832 -> 1773`, cumulative **`-788` insns / `-30.8%`** vs baseline's `2561`; `p90/max: 2274 -> 2215`, cumulative **`-788` insns / `-26.2%`** vs baseline's `3003`; the 30-sample median toggled between the two modes, which `./ours perf stats` marks `within noise`). On `preemptdeadline.bench`'s noise-free block+wake hand-off, skipping `IpiService::send_resched` on local wakeups, inlining `m_pendings == 0` short-circuits, and replacing `Cpu::id()` cuts **another 114 ns/switch (-2.1%)**, reaching **`5221` ns/switch (-883 ns / -14.5% / 1.17x vs baseline)**. `switch.bench`'s `-icount` minimum reaches **`1912` ns** (`2.91x` below baseline's `5573` ns) and its median drops `-13.3%` vs Stage 3.

### Stage 5: closed-enum direct `Discipline` dispatch (`58602d2d`)

- **Commit**: `58602d2d` (`perf(sched): replace type-erased Schedule dispatch with closed-enum direct calls`).
- **Decision and prediction**: approved by the user (`"ok"`, 2026-12-25) as Stage 5 (Decision D1 = `5A`) of `.agents/tasks/sched-hotpath/PLAN.md`; no numerical prediction was set.
- **Statistics** (`stage-5-insns.csv`, `stage-5-switch-icount.csv`, `stage-5-preemptdeadline-icount.csv`, `stage-5-codesize.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | insns | insns | 30 | 1704 | 1705 | 1730 | 2107 | 2146 | 1731 | 96.4 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | yield | ns | 50 | 1728 | 8736 | 11525 | 13289 | 14161 | 8622 | 3020 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | device writes | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | time | ns/switch | 10 | 5070 | 5070 | 5070 | 5070 | 5070 | 5070 | 0 |
| now() | time | ns/call | 100 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 0 |
| lock | time | ns/call | 100 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 0 |
| set same | time | ns/call | 100 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 239.0 | 0 |
| set new | time | ns/call | 100 | 681.0 | 681.0 | 681.0 | 681.0 | 681.0 | 681.0 | 0 |

- **Code size and indirect calls** (`dbg.0`, `stage-5-codesize.csv`): indirect calls inside `ours::task::` drop to **`0` on `yield` (down from `12` in Stage 4 and `18` at baseline), `0` on `park` (from `12`), `0` on `unpark` (from `5`), and `2` on `preempt` (from `18`, leaving only `PullBudgetFor` in `Scheduler::pull_queued`)**, while retiring `ustl::Ref<Schedule> m_schedule` saves **`16` bytes per `Thread`**. Because `Fair::*` is no longer hidden behind `ustl::Dyn` function pointers, `./ours perf code-size` now counts `Scheduler` and `Fair` together in one transparent direct-call closure (`yield = 10702` B = `4444` B `Scheduler`/`Balancer`/`PreemptionState` + `6258` B `Fair`/`FairRunQueue`, so `Scheduler`'s own slice shrank by another `82` B from Stage 4's `4526` B; `Scheduler::prepare_next_thread` shrank from `770` B to `566` B with `Fair::put_prev_thread` inlined, and constant-folding `old_weight = {}` in `Fair::evaluate_preempt` kept `Fair::evaluate_next_thread` completely out of `unpark`'s `4700` B closure).

- **Gain over Stage 4**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 2214 | 1705 | 1.30x | -23.0% |

- **Gain over the baseline**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 2920 | 1705 | 1.71x | -41.6% |

- **Gain over Stage 4**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 10272 | 8736 | 1.18x (within noise) | -15.0% |

- **Gain over the baseline**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 8657 | 8736 | 0.99x (within noise) | +0.9% |

- **Gain over Stage 4**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 5221 | 5070 | 1.03x | -2.9% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 239.0 | 1.00x (within noise) | +0.0% |
| set new | time | ns/call | 681.0 | 681.0 | 1.00x (within noise) | +0.0% |

- **Gain over the baseline**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 6104 | 5070 | 1.20x | -16.9% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 239.0 | 239.0 | 1.00x (within noise) | +0.0% |
| set new | time | ns/call | 681.0 | 681.0 | 1.00x (within noise) | +0.0% |

- **Did it hold**: yes. Replacing `ustl::Ref<Schedule>` with closed-enum static dispatch and inlining `Fair::put_prev_thread`, `Fair::set_next_thread`, `Fair::on_thread_unpark`, `Fair::yield_to_thread`, and `Fair::evaluate_preempt` cuts **another 69 guest instructions per `yield()`** across both modes (`min: 1773 -> 1704`, `max: 2215 -> 2146`, **`median = 1705`, `-41.6%` / `1.71x` vs baseline `2920`**) and **another 151 ns/switch (-2.9%)** on `preemptdeadline.bench`'s deterministic hand-off (`stddev = 0`), reaching **`5070` ns/switch (-1034 ns / -16.9% / 1.20x vs baseline `6104` ns)**. `switch.bench`'s `-icount` minimum drops to **`1728` ns (`3.23x` below baseline's `5573` ns)**.

### Stage 6: `SchedClock` retirement, user-only FS/GS switch, inline aspace guard, and timer clock pass-through (`754febc5`)

- **Commit**: `754febc5` (`perf(sched,time,x86): retire SchedClock, skip kernel FS/GS switch, and pass clock reading`).
- **Decision and prediction**: approved by the user (`"ok"`, 2026-12-25) for Decisions D3 (`Yes`), D4 (`Yes`), and the user's Stage 6 addition to retire `SchedClock` directly into `RunQueue::m_clock`; no numerical prediction was set.
- **Statistics** (`stage-6-insns.csv`, `stage-6-switch-icount.csv`, `stage-6-preemptdeadline-icount.csv`, `stage-6-codesize.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | insns | insns | 30 | 1664 | 1690 | 1865 | 1865 | 1865 | 1735 | 88.6 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair | yield | ns | 50 | 3462 | 3483 | 3515 | 3582 | 3585 | 3492 | 25.6 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | device writes | per switch | 10 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 1.00 | 0 |
| hand-off | time | ns/switch | 10 | 4776 | 4776 | 4776 | 4776 | 4776 | 4776 | 0.0105 |
| now() | time | ns/call | 100 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 0 |
| lock | time | ns/call | 100 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 131.0 | 0 |
| set same | time | ns/call | 100 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 242.0 | 0 |
| set new | time | ns/call | 100 | 688.0 | 688.0 | 688.0 | 688.0 | 688.0 | 688.0 | 0 |

- **Code size** (`dbg.0`, `stage-6-codesize.csv`): `SchedClock::update_clock`, `SchedClock::set_preemption_deadline`, and `SchedClock::clear_preemption_deadline` disappear completely (`28 -> 26` functions in `yield`, `27 -> 25` in `park`, `12 -> 11` in `unpark`), `unpark` shrinks from `4700` B to `4671` B (`-29` B), `preempt` shrinks from `14098` B to `13994` B (`-104` B), and indirect calls remain `0` on `yield`, `park`, and `unpark`.

- **Gain over Stage 5**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 1705 | 1690 | 1.01x (within noise) | -0.9% |

- **Gain over the baseline**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | insns | insns | 2920 | 1690 | 1.73x | -42.2% |

- **Gain over Stage 5**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 8736 | 3483 | 2.51x | -60.1% |

- **Gain over the baseline**, `switch-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair | yield | ns | 8657 | 3483 | 2.49x | -59.8% |

- **Gain over Stage 5**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 5070 | 4776 | 1.06x | -5.8% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 242.0 | 0.99x | +1.3% |
| set new | time | ns/call | 681.0 | 688.0 | 0.99x | +1.0% |

- **Gain over the baseline**, `preemptdeadline-icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| hand-off | deadline sets | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | device writes | per switch | 1.00 | 1.00 | 1.00x (within noise) | +0.0% |
| hand-off | time | ns/switch | 6104 | 4776 | 1.28x | -21.8% |
| now() | time | ns/call | 242.0 | 242.0 | 1.00x (within noise) | +0.0% |
| lock | time | ns/call | 131.0 | 131.0 | 1.00x (within noise) | +0.0% |
| set same | time | ns/call | 239.0 | 242.0 | 0.99x | +1.3% |
| set new | time | ns/call | 681.0 | 688.0 | 0.99x | +1.0% |

- **Did it hold**: yes. Passing `RunQueue::m_clock` directly into `TimerQueue::set_preemption_deadline()` (eliminating the second `242` ns `SteadyClock::now()` hardware read per switch), folding `SchedClock` into `RunQueue`, skipping `VmAspace::switch_aspace()` inline on equal address spaces, and skipping FS/GS MSR/`fsgsbase` saves and restores on kernel threads cuts **another 294 ns/switch (-5.8%)** on `preemptdeadline.bench`'s deterministic hand-off, **2.51x (-60.1%)** on `switch.bench` under `-icount` (collapsing `stddev` from `3020` ns to `25.6` ns once per-switch MSR and duplicate HPET I/O serialization vanished), and brings single-stepped `yield()` down to **`1664`–`1865` guest instructions (`min -40`, `max -281` vs Stage 5)**.

## Conclusion

- **Total end-to-end gain across Stages 1–6** (`b1646b64` -> `754febc5`):
  - **Guest instructions per `Thread::Current::yield()`** (`step-count`, `n = 30`): median **`2920 -> 1690` (`1.73x`, `-42.2%`, `-1230` insns)**; minimum **`2561 -> 1664` (`1.54x`, `-35.0%`, `-897` insns)**; p90/max **`3003 -> 1865` (`1.61x`, `-37.9%`, `-1138` insns)**.
  - **`switch.bench` under QEMU `-icount`** (`n = 50`): median **`8657 -> 3483` ns (`2.49x`, `-59.8%`)**, minimum **`5573 -> 3462` ns**, `stddev` **`2867 -> 25.6` ns**.
  - **`preemptdeadline.bench` block+wake `hand-off` under QEMU `-icount`** (`4000` switches across `10` runs, `stddev = 0.01`): **`6104 -> 4776` ns/switch (`1.28x`, `-21.8%`, `-1328` ns/switch)**, with `1.00` deadline set and `1.00` device write per switch.
  - **Indirect calls, divisions, and per-thread footprint**: `0` `__divti3` `128`-bit software divisions on hot EEVDF paths (`Fair::slice_left` shrank `-910` B); `0` indirect calls inside `ours::task::` on `yield` (from `18`), `park` (from `12`), and `unpark` (from `5`); `-16` bytes per `Thread` (`SchedulerState::m_schedule` retired); `SchedClock` (`sched_clock.hpp`/`.cpp`) retired into `RunQueue::m_clock`.
- **What was deliberately not done**:
  - `Discipline::Deadline` remains in `enum class Discipline` and `DISCIPLINES_BY_RANK`, enforced by `static_assert` in `Schedule` so a future deadline scheduler plugs into the closed-enum switch in `schedule.hpp`.
  - `PullBudgetFor` (`ustl::function::Function`) on the cold cross-CPU work-stealing path (`Scheduler::pull_queued`) was kept as-is (`2` indirect calls on `preempt` only when periodic balance fires).
  - Timer hardware reprogramming (`1.00` device write per switch when a newly picked thread's slice deadline differs from the previous armed deadline) was not coalesced with slack/hysteresis, because coalescing changes slice-preemption timing semantics (`docs/repairs/261013/kernel-time.md` item 1) and belongs to a separate policy decision measured on bare-metal APIC/TSC-deadline hardware.
- **Next bottleneck**: of the remaining `4776` icount-ns in a full semaphore block+wake ping-pong (`2388` ns per one-way park+unpark+switch), `set new` (`TimerQueue` lock + `ClockEventDevice` tick reprogramming) accounts for `688` ns, `SteadyClock::now()` on `RunQueueGuard` entry accounts for `242` ns (one read per lock hold: once in `unpark_thread` and once in `reschedule_common`), and the rest is `WaitQueue`/`Semaphore` park+wake locking, RB-tree enqueue/dequeue in `FairRunQueue`, and `x86_switch_context`. Further hardware gains should target bare-metal `IA32_TSC_DEADLINE` programming and slack-bounded preemption deadline reprogramming.
