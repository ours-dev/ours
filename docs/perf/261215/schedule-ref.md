# schedule-ref: performance report

**Date**: 2026-12-15
**Status**: Done

## Question

`4822370f4` made `SchedulerState` hold the schedule of its thread's discipline (`ustl::Ref<Schedule> m_schedule`), so that a call on a thread is `state.schedule()->yield_thread(...)` and no longer looks the schedule up by discipline first (`schedule_of(thread.discipline())`, a call and a switch on the discipline). It was done for the code's sake, as the user asked, and its change record says "Not measured". The cost is 16 bytes in every `Thread` (the two words of a `Ref`). On 2026-12-15 the user asked what the gain is, before anything else is built on it. The question: how many instructions does a reschedule save, and is it more than noise?

## Method

- **Trees**: the two differ only by `4822370f4`. After (stage 1) is the main checkout at `60aefd888`. Baseline is a worktree (`.worktrees/perf-schedule-ref-before`, branch `perf/schedule-ref-before`, never pushed) of `60aefd888` with `4822370f4` reverted (`ed5e25e95`). Each is built twice, the round-robin image (`python3 tools/set.py bringup.x86 --out out/pi`) and the Fair one (`--out out/pi-fair --args 'sched_normal_discipline="fair"'`), `dbg` images, and the four images of a method are booted in turns.
- **Machine**: QEMU `x86-64` (`tcg`), `SMP=2`, on a 15-core macOS host. Not hardware numbers: nothing here needs a cache or a TLB, but the emulator's time follows its host's load, and its translated-code cache makes the same source run at different speeds when the code moves in memory (an earlier trial of this very benchmark ran 8 times slower because one loop straddled a page).
- **Workload**: `switch.bench` (`benches/kernel/sched/switch_bench.cpp`, `docs/changes/261215/benches-sched.md`): two threads hard-pinned to one CPU, one calling `Thread::Current::yield()` for the other. A yield is the reschedule path: `yield_thread`, `evaluate_next_thread`, `put_prev_thread`, `set_next_thread`, the switch. Every one of those is a call on a thread's schedule.
- **Three methods**, from the one that cannot be argued with to the one that can:
  - `insns`: the guest instructions from one entry of `Thread::Current::yield()` to the next, counted by single-stepping QEMU through its gdb stub (`scripts/step_count.py`). QEMU delivers no interrupt to a CPU while it steps, so the count is the path's own: no tick, no console, no other CPU. The same path gives the same count on every run. 100 intervals per image after the benchmark has been running for 4 s.
  - `icount`: the benchmark's own `ns` per yield, with QEMU's clock replaced by an instruction counter (`-icount shift=0,sleep=off`, `scripts/kshell_run_icount.py`), so a time is instructions executed by all CPUs, independent of the host. It sees the idle CPU's work too, so it is not the path's count, only proportional to it. 3 boots of 100 samples per image (`scripts/bench_ab.py --icount`).
  - `wall`: the same benchmark on QEMU's own clock, the number `switch.bench` prints by default. 10 boots of 200 samples per image, the trees taking turns (`scripts/bench_ab.py`).
- **Commands**: `SMP=2 python3 scripts/step_count.py --root <tree> --out <out> --label <rr|fair> --function 'ours::task::Thread::Current::yield()' --command 'switch.bench samples=100000' --intervals 100 --csv <file>`; `python3 scripts/bench_ab.py --before <worktree> --after <main> --out <dir> --image rr=out/pi --image fair=out/pi-fair --command 'switch.bench csv samples=100' --rounds 3 --icount`; the same with `samples=200 --rounds 10` and no `--icount`.
- **Samples**: `baseline-<method>.csv` and `stage-1-<method>.csv` in `schedule-ref/`, with `rr` and `fair` as the case. `insns` has 100 per case, `icount` 300, `wall` 2000.

## Baseline

The baseline is the tree without the change: the look-up by discipline on every call. What it costs is in the disassembly of its `schedule_of()`:

- in the round-robin image it is a leaf of five instructions (`test`, `jne`, two `lea`, `ret`) plus the call and the register moves around it, a handful of instructions a call;
- in the Fair image it is a function with a 0x248-byte frame, six pushes and six pops, and a call to `fair_schedule()` in `fair.cpp` followed by a check of the table it returned, over 20 instructions a call, before `fair_schedule()` itself. It is out of line there because the panic path for an unknown discipline is inlined into it.

The image holds 11 (rr) and 13 (fair) calls of it. How many a yield makes was not counted; the numbers below are what the whole yield saves.

### Instructions per yield (`baseline-insns.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| rr | insns | insns | 100 | 2287 | 2288 | 2288 | 2763 | 2763 | 2321 | 121.8 |
| fair | insns | insns | 100 | 2946 | 3154 | 3154 | 3630 | 3630 | 3185 | 119.3 |

The median is the path. A few intervals are about 475 instructions longer (2763 here), on some boots one in twenty and on others none; the same extra length shows in the stage-1 image (2757 in an earlier run of it). They pull the mean above the median. Their cause was not looked into; they are in both trees.

### Instruction-counter clock, ns a yield (`baseline-icount.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| rr | yield | ns | 300 | 4575 | 5533 | 5539 | 7242 | 8006 | 5506 | 355.6 |
| fair | yield | ns | 300 | 6306 | 7258 | 7271 | 8426 | 12248 | 7255 | 454.2 |

### QEMU's clock, ns a yield (`baseline-wall.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| rr | yield | ns | 2000 | 6041 | 8769 | 9409 | 11054 | 18414 | 8674 | 875.0 |
| fair | yield | ns | 2000 | 7488 | 9779 | 10457 | 11911 | 16314 | 9816 | 767.5 |

The spread of the wall clock is 10% of its median in round-robin (stddev against median), which is more than the change can be expected to make.

## Stages

### Stage 1: `SchedulerState` holds the schedule (`4822370f4`)

- **Commit**: `4822370f4`, measured as `60aefd888` against `60aefd888` with it reverted.
- **Decision and prediction**: the user asked for the change for the sake of the code, and set no prediction (the user paused predictions on 2026-10-21).
- **Statistics** (`stage-1-insns.csv`, `stage-1-icount.csv`, `stage-1-wall.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| rr | insns | insns | 100 | 2281 | 2282 | 2282 | 2282 | 2282 | 2282 | 0.50 |
| fair | insns | insns | 100 | 2849 | 3057 | 3057 | 3533 | 3533 | 3082 | 123.0 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| rr | yield | ns | 300 | 4563 | 5521 | 5527 | 7947 | 8009 | 5517 | 412.0 |
| fair | yield | ns | 300 | 6110 | 7072 | 7085 | 11240 | 12052 | 7138 | 651.2 |

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| rr | yield | ns | 2000 | 6007 | 8342 | 9190 | 11228 | 19234 | 8476 | 941.7 |
| fair | yield | ns | 2000 | 6882 | 9334 | 9855 | 11301 | 15487 | 9289 | 731.5 |

- **Gain over the baseline**, `insns`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| rr | insns | insns | 2288 | 2282 | 1.00x | -0.3% |
| fair | insns | insns | 3154 | 3057 | 1.03x | -3.1% |

- **Gain over the baseline**, `icount`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| rr | yield | ns | 5533 | 5521 | 1.00x | -0.2% |
| fair | yield | ns | 7258 | 7072 | 1.03x | -2.6% |

- **Gain over the baseline**, `wall`:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| rr | yield | ns | 8769 | 8342 | 1.05x (within noise) | -4.9% |
| fair | yield | ns | 9779 | 9334 | 1.05x (within noise) | -4.5% |

- **Did it hold**: no prediction was made. The three methods agree on the direction and, where they can tell, the size: `insns` and `icount` give the same answer, 0.3% (rr) against 0.2%, and 3.1% (fair) against 2.6%. The wall clock says 4.9% and 4.5% and the script marks both as inside its own spread; its round-robin figure is far larger than the 6 instructions that were removed, so it is the host and the code layout, not the change.

## Conclusion

The change removes **6 instructions of 2288 (0.3%) from a round-robin yield and 97 of 3154 (3.1%) from a Fair one**. In round-robin that is no gain a clock can see: the old look-up was a five-instruction leaf, and the wall clock's 4.9% over the two images is noise (or code layout), not the change. Under Fair it is a real but small saving, because there the look-up was a function with a frame and a call into `fair.cpp`. The cost is 16 bytes in each `Thread`. On speed alone it is a draw in round-robin and about 3% in Fair; whether that and the structure it gave (a thread's discipline bound once, not looked up at every call) are worth the 16 bytes is the user's call.

What the numbers say about the next bottleneck: a yield is 2288 instructions in round-robin and 3154 in Fair, and 9 µs on this emulator. Where those instructions go is not known and is not part of this item; it would be the next measurement, with the same stepper counting per function instead of per interval.
