# wait-queue-key: performance report

**Date**: 2026-12-18
**Status**: Done

## Question

A wait queue wakes its waiters in the order of their keys. A thread that holds a `Mutex` which a heavy thread waits for, and itself waits in another queue behind other waiters, is given the heavy thread's weight by priority inheritance. Whether it is also woken ahead of those waiters depends on whether its key follows its weight. Before `a46faa535` it did not: the key was the virtual deadline Fair writes when it places a thread, which a weight changed while the thread is parked does not change (`docs/changes/261218/kernel-sync.md`). The user chose a key that follows the weight on 2026-12-18, from an argument, and asked for the gain to be measured. The argument says what it is: each waiter passed over costs the holder one critical section, `k` times `c` for `k` waiters ahead of it.

The question this report answers is how much sooner a high thread gets a lock, once the lock its holder waits for is let go, with the key.

## Method

- **Machine and build**: QEMU `x86-64` (`tcg`) with 4 CPUs on a 15-core macOS host, `dbg` image. Not hardware numbers: the emulator's speed follows its host's load. Every metric is a time the scheduler's own decisions make, so `bench::Run` marks them `AnyMachine`.
- **Builds**: two trees, `.worktrees/perf-key-before` at `b5dae7e70` (the commit before the key) and `.worktrees/perf-key-after` at `a46faa535` (the key), each with `waitkey.bench` added uncommitted (`benches/kernel/sched/waitkey_bench.cpp`, which lands with this report). In each, `python3 tools/set.py bringup.x86 --out out/rr` is the round-robin build and the same with `--args 'sched_normal_discipline="fair"'` in `out/fair` the Fair one.
- **Benchmark**: `waitkey.bench`. One round, with the controller on one CPU and every other thread on another:
  - a gate thread takes the gate `Mutex` and holds it;
  - `k` threads ask for the gate one after another and wait: they are ahead in its queue;
  - the holder takes the lock `Mutex`, then asks for the gate and waits behind them;
  - the high thread (eight levels above the rest) asks for the lock and waits for the holder, which now carries its weight;
  - the gate thread lets go of the gate. A thread ahead that gets it holds it for a section of 10 ms (`c`), by the clock, and so does each after it, until the holder gets it, lets go of the lock first and then of the gate.
- **Cases**: the number of threads ahead, none (`0-ahead`, the control: nothing to pass), two and four.
- **Metrics**:
  - `h wait`: from the high thread asking for the lock to holding it, in ms. It includes the gate thread's own time before it lets go, about 1.3 ms.
  - `h after release`: from the gate being let go to the high thread holding the lock, in ms. What the holder took to be woken and to pass the lock on. The key's effect is in it alone.
- **Command**: `python3 scripts/bench_ab.py --before <before tree> --after <after tree> --out <dir> --image rr=out/rr --command 'waitkey.bench csv rounds=11' --rounds 3 --smp 4`, and the same with `fair=out/fair`. Three boots of each tree under each discipline, the two trees taking turns; the rows after `waitkey.bench: csv: ` are kept. The first of the 11 rounds in a boot is a warm-up and prints no rows.
- **Samples**: `n = 30` for each case and metric in each build (3 boots of 10 rounds), in `wait-queue-key/baseline-rr.csv`, `baseline-fair.csv`, `stage-1-rr.csv` and `stage-1-fair.csv`.

## Baseline

### Round-robin (`baseline-rr.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 0-ahead | h wait | ms | 30 | 1.14 | 1.38 | 1.60 | 2.14 | 2.33 | 1.43 | 0.20 |
| 0-ahead | h after release | ms | 30 | 0.085 | 0.11 | 0.20 | 0.31 | 0.32 | 0.13 | 0.0559 |
| 2-ahead | h wait | ms | 30 | 21.6 | 21.7 | 21.9 | 22.5 | 22.6 | 21.7 | 0.21 |
| 2-ahead | h after release | ms | 30 | 20.3 | 20.4 | 20.6 | 20.7 | 20.8 | 20.5 | 0.12 |
| 4-ahead | h wait | ms | 30 | 41.5 | 41.9 | 42.3 | 42.8 | 43.0 | 42.0 | 0.30 |
| 4-ahead | h after release | ms | 30 | 40.4 | 40.7 | 41.0 | 41.4 | 41.6 | 40.7 | 0.25 |

### Fair (`baseline-fair.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 0-ahead | h wait | ms | 30 | 1.05 | 1.30 | 1.34 | 1.39 | 1.40 | 1.29 | 0.0703 |
| 0-ahead | h after release | ms | 30 | 0.026 | 0.037 | 0.0473 | 0.12 | 0.14 | 0.0428 | 0.0214 |
| 2-ahead | h wait | ms | 30 | 21.3 | 21.5 | 21.8 | 22.5 | 22.6 | 21.6 | 0.32 |
| 2-ahead | h after release | ms | 30 | 20.1 | 20.2 | 20.3 | 20.4 | 20.5 | 20.2 | 0.0653 |
| 4-ahead | h wait | ms | 30 | 41.4 | 41.7 | 41.8 | 42.0 | 42.0 | 41.7 | 0.16 |
| 4-ahead | h after release | ms | 30 | 40.3 | 40.4 | 40.6 | 40.7 | 40.7 | 40.5 | 0.11 |

What they say:

- **The holder waits for every waiter ahead of it.** With two ahead `h after release` is 20.4 ms under round-robin and 20.2 under Fair, and with four 40.7 and 40.4: two and four sections of 10 ms, and 0.4 and 0.7 ms over. The spread is 0.1 to 0.3 ms, so nothing else is in it. The key puts the holder last, the arrival order, whatever its weight.
- **The control is the floor.** With none ahead the high thread has the lock 0.11 ms (round-robin) and 0.037 ms (Fair) after the gate is let go: the holder's wake and the hand-off of two locks, and nothing to wait for. The 0.4 and 0.7 ms over a whole number of sections are 0.1 to 0.2 ms a waiter, the hand-off of the gate to each.
- **`h wait` is `h after release` and 1.3 ms.** The 1.3 ms is before the release (the gate thread's loop noticing it may go), and does not move with `k`.

## Stages

### Stage 1: the wait queue orders by arrival time and weight, and re-keys a parked waiter

- **Commit**: `a46faa535` (`feat(sync): a wait queue orders its waiters by the time they parked and their weight, and a changed weight moves a parked waiter`; `docs/changes/261218/kernel-sync.md`).
- **Decision and prediction**: the user chose the key on 2026-12-18, `finish = arrived + to_virtual_time(scheduling_period(), weight)`, with `P` the scheduling period and the same key under round-robin. No prediction from the user: they have paused them. What the argument gives, which is mine: with `k` ahead the holder is woken first, so `h after release` falls by `k` sections, 20 and 40 ms, to the floor.
- **Samples**: `n = 30` for each case and metric in each build, three boots of 10 rounds each, in `wait-queue-key/stage-1-rr.csv` and `stage-1-fair.csv`. Same command as the baseline.

### Round-robin (`stage-1-rr.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 0-ahead | h wait | ms | 30 | 1.14 | 1.36 | 1.41 | 2.11 | 2.39 | 1.38 | 0.20 |
| 0-ahead | h after release | ms | 30 | 0.078 | 0.11 | 0.14 | 0.17 | 0.17 | 0.11 | 0.0239 |
| 2-ahead | h wait | ms | 30 | 1.10 | 1.37 | 1.41 | 2.10 | 2.37 | 1.37 | 0.20 |
| 2-ahead | h after release | ms | 30 | 0.085 | 0.11 | 0.15 | 0.18 | 0.18 | 0.11 | 0.0246 |
| 4-ahead | h wait | ms | 30 | 1.15 | 1.37 | 1.42 | 1.43 | 1.43 | 1.35 | 0.075 |
| 4-ahead | h after release | ms | 30 | 0.086 | 0.12 | 0.14 | 0.16 | 0.16 | 0.12 | 0.0216 |

### Fair (`stage-1-fair.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 0-ahead | h wait | ms | 30 | 1.05 | 1.34 | 1.41 | 2.05 | 2.29 | 1.36 | 0.19 |
| 0-ahead | h after release | ms | 30 | 0.032 | 0.0545 | 0.12 | 0.19 | 0.20 | 0.0706 | 0.0427 |
| 2-ahead | h wait | ms | 30 | 1.11 | 1.37 | 1.46 | 2.15 | 2.40 | 1.39 | 0.21 |
| 2-ahead | h after release | ms | 30 | 0.047 | 0.11 | 0.14 | 0.20 | 0.22 | 0.11 | 0.0306 |
| 4-ahead | h wait | ms | 30 | 1.12 | 1.39 | 1.51 | 1.58 | 1.60 | 1.39 | 0.11 |
| 4-ahead | h after release | ms | 30 | 0.09 | 0.15 | 0.23 | 0.34 | 0.35 | 0.16 | 0.0675 |

**Gain over the baseline.** Stage 1 is the first stage, so the baseline is the stage before. `perf_stats.py --compare`, before the rows of the baseline, after those of stage 1:

Round-robin:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 0-ahead | h wait | ms | 1.38 | 1.36 | 1.02x (within noise) | -1.7% |
| 0-ahead | h after release | ms | 0.11 | 0.11 | 0.98x (within noise) | +1.9% |
| 2-ahead | h wait | ms | 21.7 | 1.37 | 15.86x | -93.7% |
| 2-ahead | h after release | ms | 20.4 | 0.11 | 191.04x | -99.5% |
| 4-ahead | h wait | ms | 41.9 | 1.37 | 30.45x | -96.7% |
| 4-ahead | h after release | ms | 40.7 | 0.12 | 346.59x | -99.7% |

Fair:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 0-ahead | h wait | ms | 1.30 | 1.34 | 0.97x (within noise) | +2.6% |
| 0-ahead | h after release | ms | 0.037 | 0.0545 | 0.68x (within noise) | +47.3% |
| 2-ahead | h wait | ms | 21.5 | 1.37 | 15.70x | -93.6% |
| 2-ahead | h after release | ms | 20.2 | 0.11 | 187.99x | -99.5% |
| 4-ahead | h wait | ms | 41.7 | 1.39 | 29.98x | -96.7% |
| 4-ahead | h after release | ms | 40.4 | 0.15 | 268.51x | -99.6% |

**What it says.**

- **The holder is woken first, and the gain is the sections it no longer waits for.** With two ahead `h after release` falls from 20.4 ms to 0.11 under round-robin and from 20.2 to 0.11 under Fair; with four from 40.7 to 0.12 and from 40.4 to 0.15. The falls, 20.3 and 40.6 ms, are the `k` times `c` of the argument (20 and 40 ms) to within 0.6 ms.
- **The key costs nothing that shows where it moves nothing.** The control, `0-ahead`, is within noise of the baseline in both metrics under both disciplines (0.11 ms against 0.11, and 0.0545 against 0.037, the tool's mark: within noise).
- **It does not depend on `k` any more, within the spread.** Under round-robin `h after release` is 0.11, 0.11 and 0.12 ms for none, two and four ahead. Under Fair it is 0.0545, 0.11 and 0.15 ms: a rise with `k` that this report does not explain, a tenth of a millisecond over four waiters, in samples whose standard deviation is 0.03 to 0.07 ms.
- **The cost of the re-key itself is not separated.** A change of weight of a parked waiter takes it out of the tree and puts it in again under the queue's lock, in a queue of five at most here. The `0-ahead` rows are where it would show (the holder is re-keyed alone), and they do not move beyond the spread. Microseconds are not what this bench resolves.
- **Prediction**: none was made.

## Conclusion

With the key that follows the weight, a thread that holds a lock a heavy thread waits for is woken ahead of the waiters that came before it, and the heavy thread has the lock 20 and 40 ms sooner with two and four waiters ahead, 188 to 347 times sooner, and about as soon as with none ahead (a tenth of a millisecond later under Fair with four). The gain is the argument's `k` times `c`, and it holds under round-robin and under Fair, since the key is the same under both.

Not measured, and what the numbers do not say:
- What a waiter ahead costs when it is much older than the holder: the bound, a heavier waiter that parks long after another does not pass it (`WaitKey.AHeavierWaiterDoesNotPassOneThatArrivedLongBefore`), is tested and not measured, and the waiters here arrive within a few milliseconds of each other. Moving the arrival gap in the bench would show where the holder stops being first, and so whether `P`, the scheduling period, is a good choice.
- The gain at each queue of a longer chain: each queue on the way adds its own `k` times `c`, and the bench has one.
- The cost of a re-key in microseconds, for a queue with many waiters.
- A run on hardware, and critical sections of another length than 10 ms: the gain is proportional to them.
