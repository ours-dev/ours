# priority-inversion: performance report

**Date**: 2026-12-15
**Status**: Measuring

## Question

`Mutex` blocks a contender correctly but does no priority inheritance (`docs/repairs/260915/sync-mutex.md` item 1): a low-priority thread that holds one can keep a high-priority thread waiting for as long as threads of medium priority take the CPU from it. That repair item says nobody sees it because only equal-priority threads run. On 2026-12-15 the user asked for priority inheritance next, step by step, and for the problem to be shown with numbers first.

What "priority" means here decides what there is to show. A priority is a weight (`BaseProfile`, `kernel/include/ours/task/scheduler_profiles.hpp`, through `priority_to_weight()` in `scheduler_common.hpp`): 32 levels, each 49/40 = 1.225 times the one below. Only the Fair discipline reads a weight. The default discipline (`sched_normal_discipline = "rr"`) is round-robin: every runnable thread gets the same slice, 64 ms, whatever its weight. So under Fair a medium thread takes CPU from a low one by its weight, and under round-robin it takes an equal share. Neither starves the holder outright, which is why the figure is a stretch of the critical section and not a hang.

The question this report answers is how much longer the high thread waits than the holder's own work needs, under each discipline.

## Method

- **Machine and build**: QEMU `x86-64` (`tcg`) with 4 CPUs on a 15-core macOS host, `dbg` image, `lockdep_enable=false`, commit `82d47ec1a` plus `inversion.bench`. Not hardware numbers: the emulator's speed follows its host's load. Every metric is a time the scheduler's own decisions make, none needs a cache or a TLB, so `bench::Run` marks them `AnyMachine`.
- **Builds**: `python3 tools/set.py bringup.x86 --out out/pi` is the round-robin build, and `python3 tools/set.py bringup.x86 --out out/pi-fair --args 'sched_normal_discipline="fair"'` the Fair one. No source differs between them.
- **Benchmark**: `inversion.bench` (`benches/kernel/sched/inversion_bench.cpp`, `docs/changes/261215/benches-sched.md`). One round, with the controller on one CPU and everything else on another:
  - the medium threads (priority 16) start and run a register-only loop for good;
  - the low thread (priority 8) starts, takes the `Mutex` and does 300 ms of the same loop on a CPU alone inside it, counting the chunks it has done;
  - the high thread (priority 24) starts once the low one holds, notes the time and how many chunks the low one has left, and asks for the `Mutex`;
  - the low thread notes the time and releases; the high thread notes the time it holds it.
- **Weights**: a medium thread outweighs the low one 1.225^8 = 5.07 times, and the high one the medium as much.
- **Cases**: the number of medium threads, none (`alone`, the control), one (`1-medium`) and two (`2-medium`). A round runs the three in this order.
- **Metrics**:
  - `h wait`: from the high thread asking for the `Mutex` to holding it, in ms.
  - `l delay`: from the high thread asking to the low thread releasing, in ms. What the holder kept it waiting.
  - `h handoff`: from the release to the high thread holding, in ms. The `Mutex` is handed to the thread it wakes, so this is the wait to run and not to lock.
  - `l stretch`: `l delay` over what the chunks the low thread still had to do take alone, which the same round's `alone` measures, so one is no slowdown. Not printed for `alone`, where it is one by definition. `chunk` is that unit in ns, printed for `alone` only.
- **Command**: `SMP=4 python3 scripts/kshell_run.py --out <out> --command-timeout 600 "log verb=level level=info" "inversion.bench csv rounds=11"`, three boots of each build, the two taking turns; the rows after `inversion.bench: csv: ` are kept. The first of the 11 rounds in a boot is a warm-up and prints no rows.
- **Samples**: `n = 30` for each case and metric in each build (3 boots of 10 rounds), in `priority-inversion/baseline-rr.csv` and `priority-inversion/baseline-fair.csv`.

## Baseline

### Round-robin (`baseline-rr.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 187.6 | 237.4 | 241.6 | 247.2 | 248.5 | 225.0 | 21.0 |
| alone | l delay | ms | 30 | 187.6 | 237.3 | 241.6 | 247.1 | 248.4 | 225.0 | 21.0 |
| alone | h handoff | ms | 30 | 0.052 | 0.0655 | 0.0765 | 0.0934 | 0.098 | 0.0671 | 0.00885 |
| alone | chunk | ns | 30 | 758.0 | 774.0 | 821.2 | 837.7 | 838.0 | 782.9 | 22.7 |
| 1-medium | h wait | ms | 30 | 377.9 | 487.1 | 492.5 | 573.3 | 602.1 | 475.0 | 43.0 |
| 1-medium | l delay | ms | 30 | 312.4 | 421.3 | 427.6 | 508.0 | 536.8 | 409.4 | 43.0 |
| 1-medium | h handoff | ms | 30 | 64.2 | 65.3 | 66.8 | 67.3 | 67.4 | 65.5 | 0.86 |
| 1-medium | l stretch | x | 30 | 1.58 | 1.78 | 2.01 | 2.50 | 2.65 | 1.83 | 0.19 |
| 2-medium | h wait | ms | 30 | 578.8 | 745.5 | 759.3 | 763.4 | 764.0 | 729.0 | 51.1 |
| 2-medium | l delay | ms | 30 | 447.5 | 614.7 | 628.4 | 632.5 | 632.7 | 598.1 | 51.2 |
| 2-medium | h handoff | ms | 30 | 129.3 | 130.9 | 132.0 | 133.0 | 133.2 | 130.9 | 0.87 |
| 2-medium | l stretch | x | 30 | 2.37 | 2.62 | 2.92 | 3.15 | 3.15 | 2.67 | 0.20 |


### Fair (`baseline-fair.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| alone | h wait | ms | 30 | 218.8 | 228.5 | 241.9 | 261.5 | 268.3 | 231.6 | 9.75 |
| alone | l delay | ms | 30 | 218.7 | 228.4 | 241.7 | 261.4 | 268.3 | 231.5 | 9.74 |
| alone | h handoff | ms | 30 | 0.039 | 0.08 | 0.11 | 0.14 | 0.14 | 0.0846 | 0.0216 |
| alone | chunk | ns | 30 | 727.0 | 766.0 | 790.5 | 855.7 | 878.0 | 765.6 | 30.2 |
| 1-medium | h wait | ms | 30 | 1256 | 1279 | 1293 | 1563 | 1671 | 1290 | 72.8 |
| 1-medium | l delay | ms | 30 | 1256 | 1279 | 1292 | 1563 | 1671 | 1290 | 72.8 |
| 1-medium | h handoff | ms | 30 | 0.057 | 0.0795 | 0.13 | 0.19 | 0.21 | 0.0868 | 0.0301 |
| 1-medium | l stretch | x | 30 | 5.24 | 5.59 | 5.73 | 6.13 | 6.26 | 5.58 | 0.19 |
| 2-medium | h wait | ms | 30 | 2371 | 2550 | 2642 | 3254 | 3290 | 2568 | 200.4 |
| 2-medium | l delay | ms | 30 | 2371 | 2550 | 2642 | 3254 | 3290 | 2568 | 200.4 |
| 2-medium | h handoff | ms | 30 | 0.047 | 0.0835 | 0.11 | 0.15 | 0.17 | 0.0891 | 0.0216 |
| 2-medium | l stretch | x | 30 | 9.80 | 11.0 | 11.8 | 12.9 | 13.1 | 11.1 | 0.67 |


What they say:

- **Under Fair the inversion is the weight ratio.** The holder shares its CPU with threads that outweigh it 5.07 times each, so it runs one slice in 1 + 5.07 n and its critical section stretches by that. The medians, 5.59 with one medium thread and 11.0 with two, sit at the 6.07 and 11.1 the weights give. The high thread, which asked for a critical section that takes 228 ms on a CPU alone, waits 1279 ms and 2550 ms. Each medium thread added costs it the holder's whole critical section again, five times over.
- **Under round-robin the stretch is the number of threads sharing the CPU, in slices.** The holder gets an equal share, so the medians, 1.78 and 2.62, sit below the 2 and 3 an even split gives: the critical section is 237 ms, under four slices, so the stretch is quantised by slices and this report does not separate that from the split itself. What the high thread waits is longer than the delay: 487 ms and 746 ms.
- **The difference between the two is the handoff.** Under round-robin the high thread is queued behind the medium threads when the `Mutex` is handed to it, and waits out a slice of each: 65 ms and 131 ms, 64 ms apiece, which is `h wait` less `l delay` and not the lock's doing. Under Fair it runs within 0.1 ms of the release, because its weight puts it first. That wait is the high thread being a priority-blind queue's last, not an inversion, and priority inheritance does not touch it.
- **Noise**: the `alone` rows are the floor, 228 to 237 ms with a spread of 10 to 21 ms and a p99 within 10 percent of the median. A few samples sit far above the median in Fair (`1-medium` `l delay` p99 1563 ms, max 1671 ms): a tail these samples show and this report does not explain. `chunk` is 766 to 774 ns with a spread of 23 to 30 ns: a round the host slowed is told by it, and the unit of `l stretch` moves with it.

## Stages

None.

## Conclusion

The problem exists and is measurable, but only under Fair. There the high thread waits 5.6 to 11 times as long as the critical section needs, and by the weights' own arithmetic it would wait about 5.07 times longer for each medium thread added. Under round-robin, priority is not read at all, so a thread that inherits a higher one's priority changes nothing: round-robin has no inversion to fix, only the equal sharing and the handoff behind it, which inheritance does not reach.

What a stage that fixes it has to move is `l stretch` under Fair, from 5.59 and 11.0 towards one, and `h wait` from 1279 ms and 2550 ms towards the 228 ms of the `alone` case. If the holder ran at the high thread's weight while it holds, a medium thread would weigh 1/5.07 of it and not 5.07 times it, and with one of them it would have about 83 percent of the CPU: a stretch of 1.2, by the same arithmetic.

Not done: a run on hardware; a smaller gap between the priorities (a gap of one level is 1.225, and the stretch with it); a holder on another CPU than the medium threads, where there is nothing to be outweighed by and no inversion; and a lock of another kind than `Mutex`.
