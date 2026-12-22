# wait-queue-key: performance report

**Date**: 2026-12-18, measured again on 2026-12-21 for three scenarios
**Status**: Done

## Question

A wait queue wakes its waiters in the order of their keys. Since `a46faa535` the key follows a waiter's weight: a thread that holds a `Mutex` a heavy thread waits for, and itself waits in another queue behind other waiters, is woken ahead of them (`docs/changes/261218/kernel-sync.md`). The user chose that key from an argument on 2026-12-18 and asked for the gain to be measured. The first version of this report measured it in one scenario, `k` of 2 and 4 threads ahead and a critical section `c` of 10 ms, both picked by the author and both favourable to the key; the user rejected it and asked for the most frequent, best and worst scenarios, each with stated `k` and `c`. The values below are the ones the user approved on 2026-12-21.

What the kernel's wait queues actually saw, from a temporary instrumentation of `c9f17df8a` that was not committed (round-robin; counts in `wait-queue-key/scenario-basis.csv`):

| workload | parks | `k` = 0 | `k` = 1 | `k` >= 2 | requeues | requeues that moved a waiter past another |
|---|---|---|---|---|---|---|
| boot to shell | 156 | 100% | 0% | 0% | 0 | 0 |
| `ktest all` | 77,220 | 14.7% | 85.3% | 2 parks | 98 (0.13% of parks) | 3 |

`k` is the number of other waiters in the queue when a thread parks. The time from a park to its end, which bounds `c` from above because it includes the wake, was between 64 and 255 us for 82% of the parks of `ktest all` and over 1 ms for 1.3%. The parks counted are those of every wait queue, sleeps and events among them, and `ktest all` is synthetic load, its own wait-queue tests included. The kernel has no real workload yet.

| scenario | `k` | `c` | why these values |
|---|---|---|---|
| most frequent | 0 and 1 | 100 us | the counts above: every park at boot has `k` = 0, 99.99% of `ktest all` has `k` of 0 or 1 |
| best | 4 and 16 | 100 us, 1 ms, 10 ms | shows how the gain grows with both; the kernel has not produced `k` of 4 or more |
| worst | 16 | 100 us and 10 ms | the light waiter's loss: 16 heavy threads arriving after it within the key's window |

## Method

- **Machine and build**: QEMU `x86-64` (`tcg`) with 4 CPUs on a 15-core macOS host, `dbg` image. Not hardware numbers. Every metric is a time the scheduler's own decisions make, so `bench::Run` marks them `AnyMachine`.
- **Builds**: two trees, `.worktrees/perf-key-before` at `b5dae7e70` (the commit before the key) and `.worktrees/perf-key-after` at `a46faa535` (the key), each with the same `benches/kernel/sched/waitkey_bench.cpp` added uncommitted (it lands with this report). In each, `python3 tools/set.py bringup.x86 --out out/rr` is the round-robin build and the same with `--args 'sched_normal_discipline="fair"'` in `out/fair` the Fair one.
- **Command**: `python3 scripts/bench_ab.py --before <before tree> --after <after tree> --out <dir> --image rr=out/rr --command 'waitkey.bench csv rounds=11' --rounds 3 --smp 4`, and the same with `fair=out/fair`. Three boots of each tree under each discipline, the two trees taking turns. The first of the 11 rounds in a boot is a warm-up and prints no rows.
- **Samples**: `n = 30` for each case and metric in each build, in `wait-queue-key/baseline-rr.csv`, `baseline-fair.csv`, `stage-1-rr.csv` and `stage-1-fair.csv`.

The cases, all with every thread but the controller on one CPU. A heavy thread is 8 priority levels above the others, about five times their weight.

- **`key-cost`**: the work the key adds to a park, run in a loop alone, 20,000 calls a sample. `clock read` is one read of the clock; `key` is one read and the division that turns the scheduling period into a virtual time at the waiter's weight. The two trees run the same loop, so their difference here is noise.
- **`typical-k0` and `typical-k1`** (most frequent): 2 and 3 threads take one `Mutex` in turn, each holding it `c`, and each release hands it to the head of the queue. `hand-off` is the total time over the number of hand-offs (500 per thread), less `c`; it includes the spin's overshoot and one `yield` inside the section, the same in both trees.
- **`best-k4` and `best-k16`**: a gate thread holds the gate, `k` threads ask for it and wait, the holder takes the lock and waits for the gate behind them, a heavy thread asks for the lock, and the gate is let go. `h after release` is from then to the heavy thread holding the lock; `h wait` is from its ask; `threads before` is how many of the `k` took the gate before the holder, the order of the queue with no time in it. `best-k0` is the control.
- **`worst-k16`**: a light thread asks for the gate and waits, then 16 heavy threads ask after it, and the gate is let go. `light after release` is from then to the light thread holding the gate; `light wait` is from its ask; `window` is from its ask to the last heavy thread's ask.

## Baseline

The wait queue ordered by the virtual deadline Fair writes when it places a thread; round-robin writes none, so under it the order was the order of arrival, and under Fair a thread's deadline was from before any change of its weight.

### Round-robin (`baseline-rr.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| key-cost | clock read | ns | 30 | 402.3 | 420.2 | 430.7 | 544.4 | 566.0 | 426.9 | 30.4 |
| key-cost | key | ns | 30 | 439.6 | 458.8 | 494.8 | 670.0 | 714.6 | 473.7 | 52.9 |
| typical-k0-c100us | hand-off | us | 30 | 168.2 | 170.4 | 183.1 | 218.5 | 232.5 | 173.9 | 11.9 |
| typical-k1-c100us | hand-off | us | 30 | 19.4 | 21.1 | 23.6 | 42.4 | 48.4 | 22.4 | 5.24 |
| best-k0 | h wait | ms | 30 | 1.12 | 1.39 | 1.55 | 2.60 | 2.69 | 1.46 | 0.36 |
| best-k0 | h after release | ms | 30 | 0.083 | 0.11 | 0.15 | 0.26 | 0.29 | 0.12 | 0.0408 |
| best-k0 | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c100us | h wait | ms | 30 | 2.28 | 2.48 | 2.61 | 3.59 | 3.83 | 2.53 | 0.28 |
| best-k4-c100us | h after release | ms | 30 | 1.06 | 1.22 | 1.38 | 2.07 | 2.25 | 1.28 | 0.22 |
| best-k4-c100us | threads before | threads | 30 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 0 |
| best-k4-c1ms | h wait | ms | 30 | 5.55 | 5.85 | 6.81 | 7.09 | 7.12 | 5.96 | 0.42 |
| best-k4-c1ms | h after release | ms | 30 | 4.47 | 4.60 | 4.75 | 4.90 | 4.94 | 4.63 | 0.10 |
| best-k4-c1ms | threads before | threads | 30 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 0 |
| best-k4-c10ms | h wait | ms | 30 | 41.7 | 42.0 | 42.3 | 43.4 | 43.5 | 42.1 | 0.37 |
| best-k4-c10ms | h after release | ms | 30 | 40.5 | 40.7 | 40.9 | 42.0 | 42.3 | 40.8 | 0.31 |
| best-k4-c10ms | threads before | threads | 30 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 0 |
| best-k16-c100us | h wait | ms | 30 | 5.84 | 6.22 | 6.46 | 7.67 | 8.16 | 6.28 | 0.39 |
| best-k16-c100us | h after release | ms | 30 | 4.65 | 4.99 | 5.22 | 6.18 | 6.49 | 5.05 | 0.32 |
| best-k16-c100us | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| best-k16-c1ms | h wait | ms | 30 | 18.9 | 19.1 | 19.6 | 37.0 | 43.9 | 20.0 | 4.53 |
| best-k16-c1ms | h after release | ms | 30 | 17.7 | 17.8 | 18.1 | 35.7 | 42.6 | 18.7 | 4.51 |
| best-k16-c1ms | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| best-k16-c10ms | h wait | ms | 30 | 162.8 | 163.9 | 164.7 | 167.3 | 168.0 | 164.0 | 0.94 |
| best-k16-c10ms | h after release | ms | 30 | 161.7 | 162.6 | 163.2 | 165.2 | 165.9 | 162.7 | 0.72 |
| best-k16-c10ms | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| worst-k16-c100us | light wait | ms | 30 | 24.3 | 25.3 | 28.4 | 31.5 | 32.0 | 26.1 | 1.91 |
| worst-k16-c100us | light after release | ms | 30 | 0.022 | 0.048 | 0.062 | 0.0793 | 0.086 | 0.0488 | 0.0124 |
| worst-k16-c100us | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| worst-k16-c100us | window | ms | 30 | 23.1 | 24.0 | 27.0 | 30.0 | 30.4 | 24.8 | 1.82 |
| worst-k16-c10ms | light wait | ms | 30 | 24.1 | 25.0 | 26.3 | 34.3 | 35.6 | 25.7 | 2.27 |
| worst-k16-c10ms | light after release | ms | 30 | 0.023 | 0.045 | 0.0532 | 0.0831 | 0.086 | 0.0462 | 0.0119 |
| worst-k16-c10ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| worst-k16-c10ms | window | ms | 30 | 22.9 | 23.7 | 25.0 | 32.6 | 34.1 | 24.4 | 2.14 |

### Fair (`baseline-fair.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| key-cost | clock read | ns | 30 | 407.1 | 424.9 | 436.8 | 544.7 | 562.8 | 430.4 | 30.3 |
| key-cost | key | ns | 30 | 448.1 | 464.5 | 477.2 | 532.9 | 534.0 | 468.1 | 19.2 |
| typical-k0-c100us | hand-off | us | 30 | 170.5 | 172.8 | 176.5 | 184.2 | 185.9 | 173.6 | 3.07 |
| typical-k1-c100us | hand-off | us | 30 | 21.5 | 23.8 | 26.2 | 29.8 | 30.0 | 24.1 | 1.94 |
| best-k0 | h wait | ms | 30 | 1.07 | 1.30 | 1.35 | 1.39 | 1.39 | 1.30 | 0.055 |
| best-k0 | h after release | ms | 30 | 0.029 | 0.044 | 0.0655 | 0.0959 | 0.10 | 0.0478 | 0.0158 |
| best-k0 | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c100us | h wait | ms | 30 | 1.90 | 2.32 | 3.25 | 3.44 | 3.46 | 2.45 | 0.41 |
| best-k4-c100us | h after release | ms | 30 | 0.64 | 1.04 | 1.21 | 1.43 | 1.45 | 1.05 | 0.16 |
| best-k4-c100us | threads before | threads | 30 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 0 |
| best-k4-c1ms | h wait | ms | 30 | 5.47 | 5.70 | 6.15 | 6.77 | 6.77 | 5.81 | 0.35 |
| best-k4-c1ms | h after release | ms | 30 | 4.25 | 4.48 | 4.65 | 4.79 | 4.80 | 4.50 | 0.11 |
| best-k4-c1ms | threads before | threads | 30 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 0 |
| best-k4-c10ms | h wait | ms | 30 | 41.5 | 41.8 | 42.4 | 43.1 | 43.2 | 41.9 | 0.38 |
| best-k4-c10ms | h after release | ms | 30 | 40.3 | 40.6 | 40.9 | 41.2 | 41.3 | 40.6 | 0.22 |
| best-k4-c10ms | threads before | threads | 30 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 0 |
| best-k16-c100us | h wait | ms | 30 | 5.53 | 6.17 | 7.06 | 8.10 | 8.38 | 6.33 | 0.60 |
| best-k16-c100us | h after release | ms | 30 | 4.28 | 4.93 | 5.81 | 6.21 | 6.27 | 5.06 | 0.50 |
| best-k16-c100us | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| best-k16-c1ms | h wait | ms | 30 | 19.0 | 19.4 | 19.7 | 20.4 | 20.6 | 19.4 | 0.34 |
| best-k16-c1ms | h after release | ms | 30 | 17.7 | 18.2 | 18.4 | 19.1 | 19.3 | 18.2 | 0.31 |
| best-k16-c1ms | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| best-k16-c10ms | h wait | ms | 30 | 163.2 | 164.4 | 165.2 | 165.9 | 165.9 | 164.3 | 0.78 |
| best-k16-c10ms | h after release | ms | 30 | 161.9 | 163.0 | 163.8 | 164.6 | 164.6 | 163.0 | 0.74 |
| best-k16-c10ms | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| worst-k16-c100us | light wait | ms | 30 | 27.3 | 28.0 | 32.0 | 35.6 | 36.7 | 29.0 | 2.20 |
| worst-k16-c100us | light after release | ms | 30 | 2.85 | 3.01 | 3.37 | 3.65 | 3.66 | 3.10 | 0.22 |
| worst-k16-c100us | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| worst-k16-c100us | window | ms | 30 | 23.1 | 23.7 | 27.7 | 30.7 | 31.8 | 24.7 | 2.01 |
| worst-k16-c10ms | light wait | ms | 30 | 185.4 | 187.3 | 190.1 | 193.7 | 194.9 | 187.9 | 1.90 |
| worst-k16-c10ms | light after release | ms | 30 | 161.2 | 162.4 | 163.1 | 163.5 | 163.5 | 162.3 | 0.68 |
| worst-k16-c10ms | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| worst-k16-c10ms | window | ms | 30 | 22.9 | 23.6 | 25.8 | 28.4 | 29.2 | 24.4 | 1.41 |

What they say:

- **The holder was woken after every waiter ahead of it**, under both disciplines: `threads before` is `k` in all 30 rows of every `best` case, and `h after release` is `k` times `c` plus 0.1 to 0.2 ms a waiter.
- **Under round-robin the light thread was first** (`threads before` is 0 in the `worst` cases): arrival order.
- **Under Fair the heavy threads already passed the light one** (`threads before` is 16): Fair's deadline is earlier for a heavier thread that was placed recently.

## Stages

### Stage 1: the wait queue orders by arrival time and weight, and re-keys a parked waiter

- **Commit**: `a46faa535` (`docs/changes/261218/kernel-sync.md`).
- **Decision and prediction**: the user chose the key on 2026-12-18, `finish = arrived + to_virtual_time(scheduling_period(), weight)`. No prediction from the user: they have paused them.
- **Samples**: `n = 30` for each case and metric, in `wait-queue-key/stage-1-rr.csv` and `stage-1-fair.csv`.

### Round-robin (`stage-1-rr.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| key-cost | clock read | ns | 30 | 408.2 | 420.0 | 528.3 | 816.1 | 890.5 | 454.2 | 96.8 |
| key-cost | key | ns | 30 | 445.7 | 457.4 | 517.5 | 638.5 | 681.7 | 474.4 | 46.2 |
| typical-k0-c100us | hand-off | us | 30 | 169.1 | 173.3 | 180.3 | 215.7 | 224.4 | 175.7 | 10.6 |
| typical-k1-c100us | hand-off | us | 30 | 19.1 | 21.3 | 25.8 | 28.6 | 28.9 | 22.5 | 2.58 |
| best-k0 | h wait | ms | 30 | 1.15 | 1.38 | 1.47 | 1.92 | 2.04 | 1.41 | 0.14 |
| best-k0 | h after release | ms | 30 | 0.083 | 0.11 | 0.14 | 0.24 | 0.26 | 0.12 | 0.0345 |
| best-k0 | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c100us | h wait | ms | 30 | 1.32 | 1.39 | 2.25 | 2.44 | 2.45 | 1.52 | 0.34 |
| best-k4-c100us | h after release | ms | 30 | 0.081 | 0.12 | 0.17 | 0.21 | 0.21 | 0.12 | 0.0347 |
| best-k4-c100us | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c1ms | h wait | ms | 30 | 1.12 | 1.38 | 2.38 | 2.44 | 2.44 | 1.57 | 0.43 |
| best-k4-c1ms | h after release | ms | 30 | 0.08 | 0.12 | 0.16 | 0.24 | 0.24 | 0.13 | 0.0399 |
| best-k4-c1ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c10ms | h wait | ms | 30 | 1.32 | 1.38 | 2.31 | 2.40 | 2.41 | 1.53 | 0.34 |
| best-k4-c10ms | h after release | ms | 30 | 0.078 | 0.12 | 0.20 | 0.32 | 0.34 | 0.13 | 0.0598 |
| best-k4-c10ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c100us | h wait | ms | 30 | 1.14 | 1.37 | 1.44 | 2.14 | 2.37 | 1.40 | 0.20 |
| best-k16-c100us | h after release | ms | 30 | 0.083 | 0.12 | 0.15 | 0.19 | 0.20 | 0.12 | 0.0266 |
| best-k16-c100us | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c1ms | h wait | ms | 30 | 1.21 | 1.39 | 1.54 | 2.76 | 2.92 | 1.50 | 0.37 |
| best-k16-c1ms | h after release | ms | 30 | 0.083 | 0.12 | 0.18 | 0.43 | 0.51 | 0.14 | 0.0779 |
| best-k16-c1ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c10ms | h wait | ms | 30 | 1.11 | 1.37 | 1.52 | 2.34 | 2.37 | 1.44 | 0.26 |
| best-k16-c10ms | h after release | ms | 30 | 0.079 | 0.12 | 0.22 | 0.29 | 0.29 | 0.14 | 0.0582 |
| best-k16-c10ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| worst-k16-c100us | light wait | ms | 30 | 27.4 | 29.7 | 34.0 | 37.3 | 37.4 | 30.4 | 2.72 |
| worst-k16-c100us | light after release | ms | 30 | 2.82 | 3.03 | 3.59 | 4.13 | 4.22 | 3.13 | 0.32 |
| worst-k16-c100us | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| worst-k16-c100us | window | ms | 30 | 23.2 | 25.4 | 29.3 | 32.1 | 32.1 | 26.0 | 2.47 |
| worst-k16-c10ms | light wait | ms | 30 | 185.5 | 189.0 | 192.6 | 195.5 | 196.4 | 189.0 | 2.70 |
| worst-k16-c10ms | light after release | ms | 30 | 161.2 | 162.6 | 163.3 | 165.0 | 165.3 | 162.5 | 0.96 |
| worst-k16-c10ms | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| worst-k16-c10ms | window | ms | 30 | 23.0 | 24.7 | 28.3 | 30.5 | 31.2 | 25.3 | 2.12 |

### Fair (`stage-1-fair.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| key-cost | clock read | ns | 30 | 406.6 | 422.5 | 429.7 | 461.8 | 473.4 | 422.9 | 11.7 |
| key-cost | key | ns | 30 | 477.4 | 488.0 | 499.3 | 517.5 | 522.0 | 488.8 | 9.56 |
| typical-k0-c100us | hand-off | us | 30 | 172.1 | 173.2 | 174.9 | 191.5 | 197.7 | 174.2 | 4.53 |
| typical-k1-c100us | hand-off | us | 30 | 23.1 | 24.1 | 25.1 | 28.3 | 29.6 | 24.3 | 1.16 |
| best-k0 | h wait | ms | 30 | 1.06 | 1.31 | 1.35 | 1.43 | 1.45 | 1.29 | 0.0875 |
| best-k0 | h after release | ms | 30 | 0.035 | 0.0455 | 0.0631 | 0.15 | 0.18 | 0.0521 | 0.0256 |
| best-k0 | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c100us | h wait | ms | 30 | 1.18 | 1.39 | 1.51 | 2.36 | 2.38 | 1.45 | 0.26 |
| best-k4-c100us | h after release | ms | 30 | 0.048 | 0.14 | 0.22 | 0.33 | 0.35 | 0.16 | 0.0622 |
| best-k4-c100us | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c1ms | h wait | ms | 30 | 1.21 | 1.39 | 1.50 | 1.52 | 1.52 | 1.39 | 0.092 |
| best-k4-c1ms | h after release | ms | 30 | 0.10 | 0.18 | 0.22 | 0.23 | 0.24 | 0.17 | 0.0382 |
| best-k4-c1ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c10ms | h wait | ms | 30 | 1.12 | 1.39 | 1.45 | 1.49 | 1.49 | 1.36 | 0.10 |
| best-k4-c10ms | h after release | ms | 30 | 0.10 | 0.13 | 0.21 | 0.22 | 0.22 | 0.15 | 0.0389 |
| best-k4-c10ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c100us | h wait | ms | 30 | 1.20 | 1.45 | 1.69 | 2.29 | 2.49 | 1.51 | 0.22 |
| best-k16-c100us | h after release | ms | 30 | 0.16 | 0.21 | 0.43 | 0.52 | 0.54 | 0.25 | 0.0984 |
| best-k16-c100us | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c1ms | h wait | ms | 30 | 1.28 | 1.63 | 3.32 | 3.56 | 3.58 | 2.08 | 0.73 |
| best-k16-c1ms | h after release | ms | 30 | 0.20 | 0.35 | 1.26 | 1.28 | 1.28 | 0.70 | 0.52 |
| best-k16-c1ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c10ms | h wait | ms | 30 | 1.25 | 1.49 | 11.5 | 11.5 | 11.5 | 4.47 | 4.68 |
| best-k16-c10ms | h after release | ms | 30 | 0.19 | 0.23 | 10.3 | 10.3 | 10.3 | 3.24 | 4.69 |
| best-k16-c10ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| worst-k16-c100us | light wait | ms | 30 | 27.5 | 28.0 | 29.8 | 30.8 | 31.2 | 28.6 | 0.95 |
| worst-k16-c100us | light after release | ms | 30 | 2.91 | 3.08 | 3.18 | 3.24 | 3.25 | 3.08 | 0.0841 |
| worst-k16-c100us | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| worst-k16-c100us | window | ms | 30 | 23.4 | 23.7 | 25.5 | 26.5 | 26.8 | 24.3 | 0.94 |
| worst-k16-c10ms | light wait | ms | 30 | 186.3 | 187.2 | 189.5 | 190.6 | 190.6 | 187.7 | 1.24 |
| worst-k16-c10ms | light after release | ms | 30 | 162.1 | 162.3 | 162.9 | 163.2 | 163.3 | 162.4 | 0.32 |
| worst-k16-c10ms | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| worst-k16-c10ms | window | ms | 30 | 22.8 | 23.6 | 25.7 | 26.8 | 27.0 | 24.1 | 1.04 |

**Gain over the baseline.** Stage 1 is the first stage, so the baseline is the stage before. Round-robin:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| key-cost | clock read | ns | 420.2 | 420.0 | 1.00x (within noise) | -0.0% |
| key-cost | key | ns | 458.8 | 457.4 | 1.00x (within noise) | -0.3% |
| typical-k0-c100us | hand-off | us | 170.4 | 173.3 | 0.98x (within noise) | +1.7% |
| typical-k1-c100us | hand-off | us | 21.1 | 21.3 | 0.99x (within noise) | +1.1% |
| best-k0 | h wait | ms | 1.39 | 1.38 | 1.00x (within noise) | -0.4% |
| best-k0 | h after release | ms | 0.11 | 0.11 | 1.05x (within noise) | -4.9% |
| best-k0 | threads before | threads | 0 | 0 | - | - |
| best-k4-c100us | h wait | ms | 2.48 | 1.39 | 1.79x | -44.2% |
| best-k4-c100us | h after release | ms | 1.22 | 0.12 | 10.16x | -90.2% |
| best-k4-c100us | threads before | threads | 4.00 | 0 | - | - |
| best-k4-c1ms | h wait | ms | 5.85 | 1.38 | 4.23x | -76.4% |
| best-k4-c1ms | h after release | ms | 4.60 | 0.12 | 37.26x | -97.3% |
| best-k4-c1ms | threads before | threads | 4.00 | 0 | - | - |
| best-k4-c10ms | h wait | ms | 42.0 | 1.38 | 30.45x | -96.7% |
| best-k4-c10ms | h after release | ms | 40.7 | 0.12 | 345.12x | -99.7% |
| best-k4-c10ms | threads before | threads | 4.00 | 0 | - | - |
| best-k16-c100us | h wait | ms | 6.22 | 1.37 | 4.53x | -77.9% |
| best-k16-c100us | h after release | ms | 4.99 | 0.12 | 42.48x | -97.6% |
| best-k16-c100us | threads before | threads | 16.0 | 0 | - | - |
| best-k16-c1ms | h wait | ms | 19.1 | 1.39 | 13.72x | -92.7% |
| best-k16-c1ms | h after release | ms | 17.8 | 0.12 | 142.63x | -99.3% |
| best-k16-c1ms | threads before | threads | 16.0 | 0 | - | - |
| best-k16-c10ms | h wait | ms | 163.9 | 1.37 | 119.25x | -99.2% |
| best-k16-c10ms | h after release | ms | 162.6 | 0.12 | 1300.69x | -99.9% |
| best-k16-c10ms | threads before | threads | 16.0 | 0 | - | - |
| worst-k16-c100us | light wait | ms | 25.3 | 29.7 | 0.85x | +17.2% |
| worst-k16-c100us | light after release | ms | 0.048 | 3.03 | 0.02x | +6207.3% |
| worst-k16-c100us | threads before | threads | 0 | 16.0 | - | - |
| worst-k16-c100us | window | ms | 24.0 | 25.4 | 0.95x (within noise) | +5.8% |
| worst-k16-c10ms | light wait | ms | 25.0 | 189.0 | 0.13x | +656.3% |
| worst-k16-c10ms | light after release | ms | 0.045 | 162.6 | 0.00x | +361156.7% |
| worst-k16-c10ms | threads before | threads | 0 | 16.0 | - | - |
| worst-k16-c10ms | window | ms | 23.7 | 24.7 | 0.96x (within noise) | +4.1% |

Fair:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| key-cost | clock read | ns | 424.9 | 422.5 | 1.01x (within noise) | -0.6% |
| key-cost | key | ns | 464.5 | 488.0 | 0.95x | +5.1% |
| typical-k0-c100us | hand-off | us | 172.8 | 173.2 | 1.00x (within noise) | +0.2% |
| typical-k1-c100us | hand-off | us | 23.8 | 24.1 | 0.99x (within noise) | +1.4% |
| best-k0 | h wait | ms | 1.30 | 1.31 | 1.00x (within noise) | +0.3% |
| best-k0 | h after release | ms | 0.044 | 0.0455 | 0.97x (within noise) | +3.4% |
| best-k0 | threads before | threads | 0 | 0 | - | - |
| best-k4-c100us | h wait | ms | 2.32 | 1.39 | 1.67x (within noise) | -40.1% |
| best-k4-c100us | h after release | ms | 1.04 | 0.14 | 7.45x | -86.6% |
| best-k4-c100us | threads before | threads | 4.00 | 0 | - | - |
| best-k4-c1ms | h wait | ms | 5.70 | 1.39 | 4.10x | -75.6% |
| best-k4-c1ms | h after release | ms | 4.48 | 0.18 | 24.81x | -96.0% |
| best-k4-c1ms | threads before | threads | 4.00 | 0 | - | - |
| best-k4-c10ms | h wait | ms | 41.8 | 1.39 | 29.98x | -96.7% |
| best-k4-c10ms | h after release | ms | 40.6 | 0.13 | 303.00x | -99.7% |
| best-k4-c10ms | threads before | threads | 4.00 | 0 | - | - |
| best-k16-c100us | h wait | ms | 6.17 | 1.45 | 4.24x | -76.4% |
| best-k16-c100us | h after release | ms | 4.93 | 0.21 | 23.03x | -95.7% |
| best-k16-c100us | threads before | threads | 16.0 | 0 | - | - |
| best-k16-c1ms | h wait | ms | 19.4 | 1.63 | 11.86x | -91.6% |
| best-k16-c1ms | h after release | ms | 18.2 | 0.35 | 52.29x | -98.1% |
| best-k16-c1ms | threads before | threads | 16.0 | 0 | - | - |
| best-k16-c10ms | h wait | ms | 164.4 | 1.49 | 110.49x | -99.1% |
| best-k16-c10ms | h after release | ms | 163.0 | 0.23 | 705.78x | -99.9% |
| best-k16-c10ms | threads before | threads | 16.0 | 0 | - | - |
| worst-k16-c100us | light wait | ms | 28.0 | 28.0 | 1.00x (within noise) | -0.0% |
| worst-k16-c100us | light after release | ms | 3.01 | 3.08 | 0.98x (within noise) | +2.5% |
| worst-k16-c100us | threads before | threads | 16.0 | 16.0 | 1.00x (within noise) | +0.0% |
| worst-k16-c100us | window | ms | 23.7 | 23.7 | 1.00x (within noise) | +0.1% |
| worst-k16-c10ms | light wait | ms | 187.3 | 187.2 | 1.00x (within noise) | -0.1% |
| worst-k16-c10ms | light after release | ms | 162.4 | 162.3 | 1.00x (within noise) | -0.1% |
| worst-k16-c10ms | threads before | threads | 16.0 | 16.0 | 1.00x (within noise) | +0.0% |
| worst-k16-c10ms | window | ms | 23.6 | 23.6 | 1.00x (within noise) | +0.2% |

**What it says, by scenario.** Each cell below is the median before and after.

**Most frequent: no gain, a small cost.**

| case | `k` | `c` | hand-off RR, us | hand-off Fair, us |
|---|---|---|---|---|
| `typical-k0-c100us` | 0 | 100 us | 170.4 → 173.3 | 172.8 → 173.2 |
| `typical-k1-c100us` | 1 | 100 us | 21.1 → 21.3 | 23.8 → 24.1 |

- The `hand-off` differences are within noise in all four cells.
- The work the key adds to a park is `key`: 457.4 ns under round-robin and 488.0 under Fair, of which the clock read is 420.0 and 422.5. Against a hand-off of about 21 us at `k` = 1 that is about 2%, too little for the hand-off samples to resolve: the same loop, identical code, differs by up to 5% between the two builds.
- Nothing can pass anything at `k` = 0. At `k` = 1 the key can save at most one `c`, and only when the parked waiter's weight changes, 0.13% of the parks of `ktest all`.
- Not explained: `hand-off` at `k` = 0 is 170 us and at `k` = 1 is 21 us. It is so in both trees.

**Best: the holder is woken first, and saves `k` times `c`.**

| `k` | `c` | `h after release` RR, ms | `h after release` Fair, ms | threads before the holder |
|---|---|---|---|---|
| 4 | 100 us | 1.22 → 0.12 | 1.04 → 0.14 | 4.00 → 0 |
| 4 | 1 ms | 4.60 → 0.12 | 4.48 → 0.18 | 4.00 → 0 |
| 4 | 10 ms | 40.7 → 0.12 | 40.6 → 0.13 | 4.00 → 0 |
| 16 | 100 us | 4.99 → 0.12 | 4.93 → 0.21 | 16.0 → 0 |
| 16 | 1 ms | 17.8 → 0.12 | 18.2 → 0.35 | 16.0 → 0 |
| 16 | 10 ms | 162.6 → 0.12 | 163.0 → 0.23 | 16.0 → 0 |

- `threads before` falls from `k` to 0 in all 30 rows of all six cases, under both disciplines (the column shows round-robin's; Fair's is the same).
- The fall in `h after release` divided by `k` is `c` plus 0.08 to 0.2 ms, the cost of one hand-off on the way.
- **Under Fair at `k` = 16 one section is often still waited for**, and the key is not why: `threads before` is 0, so the holder had the gate first. `h after release` is about one `c` over the floor in 9 of the 30 rows at `c` = 10 ms and in 14 at 1 ms (p90 10.3 and 1.26 ms). Every other thread is parked or done at that point, so one more section can only be the next owner of the gate, woken by the holder's release, running before the heavy thread does. The choice between the two runnable threads is Fair's: see "Under Fair after 2026-12-22". No round-robin row has it.

**Worst: the light waiter pays `k` times `c`, under round-robin only.**

| `k` | `c` | `light after release` RR, ms | `light after release` Fair, ms | threads before the light one, RR / Fair |
|---|---|---|---|---|
| 16 | 100 us | 0.048 → 3.03 | 3.01 → 3.08 | 0 → 16.0 / 16.0 → 16.0 |
| 16 | 10 ms | 0.045 → 162.6 | 162.4 → 162.3 | 0 → 16.0 / 16.0 → 16.0 |

- Under round-robin the light thread went from first to last: 16 heavy threads now pass it. After the gate is let go it waits 3.03 ms instead of 0.048 at `c` = 100 us and 162.6 ms instead of 0.045 at 10 ms. The arrivals fell within 24.7 ms of the light thread's own.
- Under Fair the key changes nothing here: the heavy threads passed the light one before it too.
- The loss is bounded: a heavier thread that parks long enough after the light one does not pass it (`WaitKey.AHeavierWaiterDoesNotPassOneThatArrivedLongBefore`, tested, not measured here).

## Under Fair after 2026-12-22

`dff81ab8e` changed where Fair places a thread that comes back to its run queue (`docs/changes/261222/kernel-task-sched.md`). The key is not touched, and two figures of this report moved. Three boots of 10 rounds of each build, booted side by side: `wait-queue-key/lag-before-fair.csv` (`17675c56e`) and `wait-queue-key/lag-after-fair.csv`. The rows that moved:

Before:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 172.1 | 173.0 | 173.7 | 174.9 | 175.4 | 173.1 | 0.75 |
| typical-k1-c100us | hand-off | us | 30 | 22.7 | 23.6 | 24.4 | 26.3 | 26.5 | 23.8 | 0.77 |
| best-k0 | h after release | ms | 30 | 0.043 | 0.065 | 0.0963 | 0.13 | 0.13 | 0.0696 | 0.0212 |
| best-k4-c100us | h after release | ms | 30 | 0.094 | 0.12 | 0.17 | 0.26 | 0.29 | 0.13 | 0.0375 |
| best-k4-c1ms | h after release | ms | 30 | 0.088 | 0.11 | 0.14 | 0.14 | 0.15 | 0.11 | 0.0148 |
| best-k4-c10ms | h after release | ms | 30 | 0.055 | 0.11 | 0.16 | 0.17 | 0.18 | 0.12 | 0.0248 |
| best-k16-c100us | h after release | ms | 30 | 0.10 | 0.12 | 0.16 | 0.25 | 0.28 | 0.13 | 0.0324 |
| best-k16-c1ms | h after release | ms | 30 | 0.11 | 0.12 | 0.16 | 0.29 | 0.31 | 0.14 | 0.0414 |
| best-k16-c10ms | h after release | ms | 30 | 0.11 | 0.13 | 0.15 | 0.22 | 0.23 | 0.13 | 0.0238 |

After:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 102.6 | 113.2 | 116.3 | 119.1 | 119.7 | 112.4 | 3.77 |
| typical-k1-c100us | hand-off | us | 30 | 80.2 | 84.4 | 86.9 | 89.3 | 89.8 | 84.4 | 2.37 |
| best-k0 | h after release | ms | 30 | 0.029 | 0.048 | 0.0961 | 0.11 | 0.11 | 0.0558 | 0.0211 |
| best-k4-c100us | h after release | ms | 30 | 0.096 | 0.13 | 0.29 | 0.41 | 0.45 | 0.18 | 0.0935 |
| best-k4-c1ms | h after release | ms | 30 | 0.079 | 0.13 | 1.13 | 1.16 | 1.17 | 0.28 | 0.35 |
| best-k4-c10ms | h after release | ms | 30 | 0.086 | 0.13 | 10.2 | 10.2 | 10.3 | 1.47 | 3.48 |
| best-k16-c100us | h after release | ms | 30 | 0.10 | 0.13 | 0.24 | 0.25 | 0.25 | 0.15 | 0.0482 |
| best-k16-c1ms | h after release | ms | 30 | 0.11 | 0.17 | 1.16 | 2.19 | 2.19 | 0.49 | 0.61 |
| best-k16-c10ms | h after release | ms | 30 | 0.12 | 0.16 | 10.2 | 24.6 | 30.4 | 2.85 | 6.46 |

- **`hand-off` moves because of a spin in the `Mutex`.** A contender on the same CPU as a new owner spins 150 us for nothing, when the `Mutex` was handed over and nobody else is queued (fixed since: `docs/perf/261222/mutex-handoff.md`). In a scratch build where the releaser records the owner's CPU, one boot of 10 rounds of each, the medians are 24.4 and 24.4 us before the change to Fair and 18.1 and 24.0 after it, for `k` = 0 and 1. The change to Fair only moved how often two equal threads meet in the order that spins. It is also why `k` = 0 cost eight times as much as `k` = 1.
- **`h after release` has a tail of one section, rarely two or three, and Fair's pick is why.** With `c` of 1 and 10 ms, 22 of 120 rows after the change and none of 120 before. The same code as "before" had 23 of 60 at `k` = 16 in the run of this report's stage 1, so how often it comes depends on more than the change. The heavy thread owes a little service when it wakes, is not eligible for that long, and nothing looks at it again until the running thread's section ends. In a scratch build that looks again after 1 ms the longest of 20 rows at 10 ms is 1.5 ms. Fixed the same day, and only a part of the cause: see below.

### Fair keeps a request across picks

`8927d2dc2` made Fair look again when a woken thread that owes a little is owed service (`docs/changes/261222/kernel-task-sched.md`), which the last point above took for the cause of the tail. Three boots of 10 rounds of each build, booted side by side: `wait-queue-key/request-before-fair.csv` (`dff81ab8e`) and `wait-queue-key/request-after-fair.csv`.

Before:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 103.4 | 110.4 | 119.8 | 122.9 | 123.8 | 111.4 | 4.93 |
| typical-k1-c100us | hand-off | us | 30 | 80.0 | 84.3 | 87.1 | 91.6 | 93.0 | 84.4 | 2.68 |
| best-k0 | h after release | ms | 30 | 0.028 | 0.061 | 0.10 | 0.12 | 0.12 | 0.0668 | 0.0262 |
| best-k4-c100us | h after release | ms | 30 | 0.062 | 0.12 | 0.25 | 0.32 | 0.34 | 0.14 | 0.068 |
| best-k4-c1ms | h after release | ms | 30 | 0.048 | 0.10 | 1.12 | 1.15 | 1.15 | 0.30 | 0.42 |
| best-k4-c10ms | h after release | ms | 30 | 0.057 | 0.11 | 10.1 | 10.2 | 10.2 | 2.11 | 4.09 |
| best-k16-c100us | h after release | ms | 30 | 0.10 | 0.13 | 0.25 | 0.49 | 0.58 | 0.17 | 0.0947 |
| best-k16-c1ms | h after release | ms | 30 | 0.10 | 0.14 | 1.15 | 1.23 | 1.25 | 0.44 | 0.48 |
| best-k16-c10ms | h after release | ms | 30 | 0.083 | 0.15 | 10.2 | 17.4 | 20.3 | 3.81 | 5.58 |

After:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 97.6 | 107.6 | 114.4 | 117.7 | 117.9 | 107.7 | 5.64 |
| typical-k1-c100us | hand-off | us | 30 | 77.8 | 83.5 | 87.6 | 92.6 | 92.8 | 84.2 | 3.60 |
| best-k0 | h after release | ms | 30 | 0.03 | 0.043 | 0.12 | 0.13 | 0.13 | 0.0631 | 0.0365 |
| best-k4-c100us | h after release | ms | 30 | 0.068 | 0.13 | 0.20 | 0.26 | 0.27 | 0.14 | 0.0532 |
| best-k4-c1ms | h after release | ms | 30 | 0.073 | 0.14 | 1.17 | 1.27 | 1.31 | 0.28 | 0.37 |
| best-k4-c10ms | h after release | ms | 30 | 0.064 | 0.13 | 0.47 | 10.3 | 10.3 | 0.86 | 2.56 |
| best-k16-c100us | h after release | ms | 30 | 0.13 | 0.17 | 0.27 | 0.30 | 0.31 | 0.19 | 0.0555 |
| best-k16-c1ms | h after release | ms | 30 | 0.13 | 0.21 | 1.19 | 2.05 | 2.20 | 0.66 | 0.60 |
| best-k16-c10ms | h after release | ms | 30 | 0.13 | 0.19 | 4.79 | 10.2 | 10.2 | 1.60 | 3.03 |

Rows that wait one section more, of 30:

| case | before | after |
|---|---|---|
| best-k4-c1ms | 6 | 4 |
| best-k4-c10ms | 6 | 2 |
| best-k16-c1ms | 9 | 13 |
| best-k16-c10ms | 10 | 3 |

- **The tail is shorter and still there, so the last point above was right for a part of it only.** In all, 31 of 120 rows before and 22 after.
- **What is left at `k` = 16 is the lock's own priority inheritance.** Every pick on the workers' CPU was traced in a temporary build. In all 11 slow rounds caught (`c` = 10 ms, `k` = 16), the high thread was owed service when the next owner of the gate was picked instead. That owner carries the weight of the 15 threads that wait for the gate, 16 with its own against the high thread's 5.07, so its request is the shorter in virtual time and its deadline the earlier: 4.9 ms ahead against 15.5. In the rows without the wait that owner must have owed a sliver at that moment, since it had the earlier deadline; those rounds were not traced.
- The scratch build that looked again after 1 ms had no tail because it overruled that pick. It was not a fix.
- The 6 rows left at `k` = 4, where the next owner weighs less than the high thread, were not caught in a trace and are not explained.
- `hand-off` does not move: its spin is in the `Mutex`.

### Fair's pick weighs the running thread

`a7243523f` lets the running thread compete in Fair's pick (`docs/changes/261222/kernel-task-sched.md`). Three boots of 10 rounds of each build, booted side by side: `wait-queue-key/pick-before-fair.csv` (`e5e345ae8`, which also has the `Mutex` that no longer spins at a hand-over) and `wait-queue-key/pick-after-fair.csv`.

Before:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 19.7 | 21.8 | 34.9 | 44.4 | 46.3 | 24.4 | 6.69 |
| typical-k1-c100us | hand-off | us | 30 | 27.2 | 29.3 | 40.8 | 82.7 | 96.4 | 34.3 | 13.0 |
| best-k0 | h after release | ms | 30 | 0.037 | 0.0575 | 0.17 | 0.25 | 0.27 | 0.0833 | 0.0598 |
| best-k4-c100us | h after release | ms | 30 | 0.086 | 0.17 | 0.31 | 0.52 | 0.57 | 0.20 | 0.11 |
| best-k4-c1ms | h after release | ms | 30 | 0.094 | 0.18 | 1.19 | 1.42 | 1.47 | 0.36 | 0.42 |
| best-k4-c10ms | h after release | ms | 30 | 0.076 | 0.20 | 2.35 | 10.4 | 10.5 | 1.29 | 3.07 |
| best-k16-c100us | h after release | ms | 30 | 0.14 | 0.20 | 0.32 | 0.42 | 0.42 | 0.23 | 0.0746 |
| best-k16-c1ms | h after release | ms | 30 | 0.13 | 0.25 | 1.41 | 2.00 | 2.19 | 0.55 | 0.57 |
| best-k16-c10ms | h after release | ms | 30 | 0.16 | 0.21 | 2.74 | 8.13 | 10.3 | 0.93 | 1.96 |

After:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| typical-k0-c100us | hand-off | us | 30 | 19.9 | 21.9 | 30.1 | 43.5 | 46.4 | 24.0 | 5.94 |
| typical-k1-c100us | hand-off | us | 30 | 28.4 | 30.6 | 42.4 | 87.2 | 102.5 | 35.6 | 13.8 |
| best-k0 | h after release | ms | 30 | 0.032 | 0.0575 | 0.17 | 0.31 | 0.34 | 0.0886 | 0.071 |
| best-k4-c100us | h after release | ms | 30 | 0.092 | 0.18 | 0.37 | 0.55 | 0.56 | 0.21 | 0.12 |
| best-k4-c1ms | h after release | ms | 30 | 0.09 | 0.18 | 1.19 | 1.37 | 1.40 | 0.34 | 0.39 |
| best-k4-c10ms | h after release | ms | 30 | 0.094 | 0.18 | 0.65 | 1.45 | 1.46 | 0.32 | 0.36 |
| best-k16-c100us | h after release | ms | 30 | 0.14 | 0.21 | 0.30 | 0.41 | 0.45 | 0.22 | 0.0662 |
| best-k16-c1ms | h after release | ms | 30 | 0.14 | 0.24 | 1.31 | 1.34 | 1.34 | 0.56 | 0.51 |
| best-k16-c10ms | h after release | ms | 30 | 0.14 | 0.22 | 5.13 | 10.3 | 10.3 | 1.50 | 2.76 |

Rows that wait one section more, of 30:

| case | before | after |
|---|---|---|
| best-k4-c1ms | 5 | 4 |
| best-k4-c10ms | 3 | 0 |
| best-k16-c1ms | 8 | 10 |
| best-k16-c10ms | 1 | 2 |

- **Nothing moves here.** No median is outside the spread of the two builds, the `worst` cases included, and the tail is the same within what it varies between boots: 17 of 120 rows before and 16 after.
- That is what it should be: the threads of this benchmark block at the gate rather than run out a request, so there is seldom a running thread that could win a pick it lost before.

### Fair keeps what a thread is owed as service

`16e8fdec3` keeps what a thread is owed when its weight changes, which the gate's priority inheritance does at every hand-off here (`docs/changes/261222/kernel-task-sched.md`). Three boots of 10 rounds of each build, booted side by side: `wait-queue-key/service-before-fair.csv` (the code of `a7243523f`) and `wait-queue-key/service-after-fair.csv`. No median moves by more than the spread, `hand-off` included (21 to 26 us for `k` = 0, 32 to 26 for `k` = 1).

The tail of `h after release` looked longer, 13 rows of 120 before and 26 after, so it was sampled again alone, three boots of 30 rounds of each build (`service-tail-before-fair.csv`, `service-tail-after-fair.csv`). Rows that wait one section more:

| case | before, of 90 | after, of 90 |
|---|---|---|
| best-k4-c1ms | 11 | 6 |
| best-k4-c10ms | 3 | 3 |
| best-k16-c1ms | 41 | 41 |
| best-k16-c10ms | 8 | 17 |
| all, of 360 | 63 | 67 |

- **The tail does not move.** Between boots of one build the count varies from 16 to 24 of 120.
- `best-k16-c10ms` has more such rows after the change in both sets, 12 of 120 before and 26 after in all. With four cases to look at that may be chance; it was not traced.

### Fair goes on with the request of a thread it places again

`d90becb0e` keeps a thread's request across a change of its weight (`docs/changes/261222/kernel-task-sched.md`). Three boots of 20 rounds of each build, side by side: `wait-queue-key/restore-before-fair.csv` (the code of `16e8fdec3`) and `wait-queue-key/restore-after-fair.csv`. No median moves by more than the spread.

The tail of `h after release`, from four more boots of 30 rounds of each build (`restore-tail-before-fair.csv`, `restore-tail-after-fair.csv`), does not move either. Rows that wait one section more:

| case | before, of 120 | after, of 120 |
|---|---|---|
| best-k4-c1ms | 15 | 13 |
| best-k4-c10ms | 3 | 4 |
| best-k16-c1ms | 75 | 78 |
| best-k16-c10ms | 37 | 40 |
| all, of 480 | 130 | 135 |

Both builds have more of them than the 67 of 360 of the subsection above, whose code is the control's here. The host was busier (load average 11 to 18 on 15 cores), which is the likely reason and was not tested. `best-k16-c10ms`, which had looked longer there, is level here.

### Fair runs the owner first and lets it pay later

`d3a9dda2b` reschedules for an owner that inherits weight and sets what it owes aside until it lets go (`docs/changes/261222/kernel-task-sched.md`). Three boots of 10 rounds of each build under both disciplines, the four builds side by side: `wait-queue-key/debt-before-fair.csv` (the kernel of `64615f816`), `debt-after-fair.csv`, `debt-before-rr.csv` and `debt-after-rr.csv`. The medians of `hand-off`, in us:

| discipline | case | before | after |
|---|---|---|---|
| fair | typical-k0-c100us | 32.7 | 35.4 |
| fair | typical-k1-c100us | 38.4 | 39.8 |
| rr | typical-k0-c100us | 26.2 | 27.8 |
| rr | typical-k1-c100us | 28.8 | 30.7 |

All four are within the spread, and all four are higher, in nearly every boot. Under round-robin the only work the change adds to a hand-off is a clock update at each change of weight. The cause was not measured apart.

These cases found a fault on the way. A first version lost the debt at the release, because the owner is alone in its queue until the waiter is woken. `typical-k0-c100us` then took 46 to 51 us by boot, though it switched threads 1.5 times a hand-off where it had 2.9. The owner kept the CPU after the release, and the waiter woke only to find the `Mutex` taken again: in one round of 1000 hand-offs, 96 went to the waiter right at the release, where 737 had. The counts are from scratch builds that logged every step of the threads, whose samples are not kept.

`h after release` in the `best` cases is 0.15 to 0.18 ms under Fair, where it was 0.20 to 0.37, and `h wait` falls by as much: the owner got lighter at the release and gives way. That too is within the spread case by case, and the same way in all seven. The `worst` cases and round-robin do not move.

In those boots 3 of the 210 waits after the change took over 10 ms, and 1 before. Six more boots of 30 rounds of each build (`debt-tail-before-fair.csv`, `debt-tail-after-fair.csv`) do not bear that out: over the seven `best` cases, 1 of 1260 took over 1 ms after the change, 10.5 ms, and 14 before, none over 10. What those few wait for was not traced.

## Conclusion

In the scenario the kernel produces today the key gains nothing and costs about 0.46 us a park in this emulator, most of it the clock read. It pays off only when a boosted holder is queued behind other waiters, where it saves `k` times `c`; the kernel has not yet produced more than one such waiter except in two parks of `ktest all`. Its price in the other direction is the light waiter it passes, `k` times `c`, a change under round-robin and not under Fair.

**Decision** (2026-12-22): the user keeps the key, on these numbers.

Not measured, and what the numbers do not say:
- Hardware. The clock read, most of the cost, is an emulated one.
- The cost of the re-key itself (98 requeues in 77,220 parks).
- A continuous stream of heavy arrivals, and an arrival gap past the window, which would show whether the scheduling period is a good `P`.
- A chain of more than one queue, where each queue adds its own `k` times `c`.
