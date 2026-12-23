# sched-slice: performance report

**Date**: 2026-12-22
**Status**: Done

## Question

Every thread's time slice was 64 ms, by a wrong constant (item 1 of `docs/repairs/260917/kernel-task-sched.md`, now in `docs/changes/261222/kernel-task-sched.md`). The user chose on 2026-12-22 to make it the 8 ms it was meant to be. What do threads that share a CPU gain, and what do eight times as many switches cost?

## Method

The debug kernel (`kernel.dev.dbg_1.obi`, `bringup` product, `sched_normal_discipline = "fair"`) under QEMU TCG with 4 CPUs on an Apple Silicon Mac: emulated, so no time here is a hardware number. Two images from one tree, one of them with `TARGETED_LATENCY` at 64 ms: the tree of `37c4fada6` without the test fix of `bf815f6b4` and with some comments worded otherwise. Three boots of each, the two always side by side, two pairs at a time, load average about 6 on 15 cores. Each boot runs two of the four:

```bash
python3 scripts/kshell_run.py --out <dir> 'slice.bench all csv' 'switch.bench all csv'
python3 scripts/kshell_run.py --out <dir> 'inversion.bench all csv' 'waitkey.bench all csv'
```

`slice.bench` (`benches/kernel/sched/slice_bench.cpp`) puts n threads of the default priority that never stop on one CPU, for a second:

| metric | what one sample is |
|---|---|
| turns | how many times a second the CPU went from one thread to another |
| longest wait | the longest any of the threads was without the CPU in the window |
| work | register-only chunks done by all of them, per ms. The cost of the switches is the difference to one thread. |
| late | `sleeper-n4`: beside four such threads, one that sleeps 5 ms and works 0.2 ms, for 5 s. How long after its time each of its wakes ran. |

The cases of the other three are described in `docs/perf/261215/priority-inversion.md` (`inversion.bench`), `docs/perf/261218/wait-queue-key.md` (`waitkey.bench`) and `benches/kernel/sched/switch_bench.cpp`. Raw samples: `sched-slice/baseline.csv` (64 ms) and `sched-slice/stage-1.csv` (8 ms). The tables leave out the rows that hold what others show; `scripts/perf_stats.py` prints them all.

The host adds up to 2 ms to a turn. macOS wakes a process that waits for a time late, measured apart: 1.07 ms at the median for a wait of 8 ms and 1.91 ms for one of 64, 2 ms at most. So a turn of 8 ms takes about 9.8 here and one of 64 takes 66.7.

## Baseline

`sched-slice/baseline.csv`, 64 ms:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair-n1 | work | chunks/ms | 15 | 1118 | 1136 | 1173 | 1178 | 1179 | 1144 | 19.4 |
| fair-n2 | work | chunks/ms | 15 | 1125 | 1148 | 1171 | 1175 | 1175 | 1149 | 16.9 |
| fair-n2 | turns | 1/s | 15 | 15.0 | 15.0 | 15.0 | 15.0 | 15.0 | 15.0 | 0.00971 |
| fair-n2 | longest wait | ms | 15 | 66.0 | 66.9 | 67.6 | 67.7 | 67.7 | 67.0 | 0.51 |
| fair-n4 | work | chunks/ms | 15 | 1121 | 1143 | 1171 | 1172 | 1172 | 1146 | 17.0 |
| fair-n4 | turns | 1/s | 15 | 15.0 | 15.0 | 15.0 | 15.0 | 15.0 | 15.0 | 0.00824 |
| fair-n4 | longest wait | ms | 15 | 259.2 | 326.5 | 328.1 | 382.5 | 391.3 | 309.3 | 38.6 |
| fair-n8 | work | chunks/ms | 15 | 1112 | 1142 | 1168 | 1175 | 1176 | 1143 | 18.3 |
| fair-n8 | turns | 1/s | 15 | 15.0 | 15.0 | 15.0 | 15.0 | 15.0 | 15.0 | 0.0125 |
| fair-n8 | longest wait | ms | 15 | 589.0 | 655.0 | 718.8 | 830.6 | 848.5 | 675.2 | 62.7 |
| fair-sleeper-n4 | late | us | 10235 | 32.0 | 1112 | 1379 | 16931 | 174129 | 1899 | 9126 |
| fair | yield | ns | 600 | 15300 | 18147 | 19445 | 20866 | 22582 | 18234 | 972.9 |
| 1-medium | l stretch | x | 30 | 1.29 | 1.32 | 1.33 | 1.34 | 1.35 | 1.32 | 0.0112 |
| 2-medium | l stretch | x | 30 | 1.41 | 1.44 | 1.45 | 1.46 | 1.46 | 1.44 | 0.0105 |
| 1-medium-elsewhere | l stretch | x | 30 | 1.21 | 1.36 | 1.44 | 1.46 | 1.46 | 1.34 | 0.078 |
| 1-medium-elsewhere | l resume | ms | 30 | 0.20 | 0.26 | 5.68 | 8.60 | 9.18 | 1.15 | 2.38 |
| 2-medium-elsewhere | l stretch | x | 30 | 1.38 | 1.53 | 1.64 | 1.65 | 1.65 | 1.53 | 0.0762 |
| 2-medium-elsewhere | l resume | ms | 30 | 0.20 | 0.26 | 12.2 | 23.6 | 27.4 | 2.60 | 6.13 |
| typical-k0-c100us | hand-off | us | 30 | 28.2 | 30.0 | 32.8 | 45.1 | 49.5 | 30.9 | 3.83 |
| typical-k1-c100us | hand-off | us | 30 | 30.6 | 33.1 | 35.8 | 41.0 | 42.2 | 33.5 | 2.41 |
| best-k0 | h wait | ms | 30 | 1.11 | 1.40 | 1.54 | 2.35 | 2.37 | 1.46 | 0.26 |
| best-k0 | h after release | ms | 30 | 0.063 | 0.12 | 0.21 | 0.25 | 0.26 | 0.13 | 0.0544 |
| best-k0 | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c10ms | h wait | ms | 30 | 1.20 | 1.37 | 2.11 | 2.37 | 2.37 | 1.50 | 0.32 |
| best-k4-c10ms | h after release | ms | 30 | 0.054 | 0.0845 | 0.12 | 0.20 | 0.20 | 0.0937 | 0.0324 |
| best-k4-c10ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c100us | h wait | ms | 30 | 1.11 | 1.37 | 1.49 | 2.15 | 2.41 | 1.40 | 0.21 |
| best-k16-c100us | h after release | ms | 30 | 0.059 | 0.0965 | 0.13 | 0.17 | 0.18 | 0.0997 | 0.0304 |
| best-k16-c100us | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c1ms | h wait | ms | 30 | 1.14 | 1.37 | 1.63 | 3.33 | 3.68 | 1.52 | 0.49 |
| best-k16-c1ms | h after release | ms | 30 | 0.063 | 0.0825 | 0.19 | 1.05 | 1.35 | 0.15 | 0.23 |
| best-k16-c1ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c10ms | h wait | ms | 30 | 1.13 | 1.35 | 1.50 | 1.92 | 2.06 | 1.36 | 0.19 |
| best-k16-c10ms | h after release | ms | 30 | 0.055 | 0.08 | 0.20 | 0.24 | 0.25 | 0.10 | 0.0503 |
| best-k16-c10ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| worst-k16-c100us | light wait | ms | 30 | 27.3 | 29.6 | 32.3 | 33.8 | 34.3 | 29.9 | 1.91 |
| worst-k16-c100us | light after release | ms | 30 | 3.17 | 3.59 | 3.91 | 4.07 | 4.09 | 3.58 | 0.24 |
| worst-k16-c100us | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |
| worst-k16-c10ms | light wait | ms | 30 | 185.3 | 187.9 | 190.6 | 192.8 | 193.1 | 188.1 | 2.17 |
| worst-k16-c10ms | light after release | ms | 30 | 161.3 | 161.9 | 162.6 | 163.1 | 163.1 | 162.0 | 0.48 |
| worst-k16-c10ms | threads before | threads | 30 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 16.0 | 0 |

Threads wait for as many turns as there are others, and the longest wait of a second is up to three turns more. Which rule makes a thread miss a turn was not traced. The thread that sleeps is seldom late by more than 1.4 ms, but when it is, by up to 174.

## Stages

### Stage 1: a slice of 8 ms

- **Commit**: `37c4fada6`
- **Decision and prediction**: the user's, "8 ms". None: the user has paused predictions.

`sched-slice/stage-1.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| fair-n1 | work | chunks/ms | 15 | 1142 | 1169 | 1175 | 1177 | 1177 | 1166 | 11.2 |
| fair-n2 | work | chunks/ms | 15 | 1148 | 1166 | 1173 | 1174 | 1174 | 1165 | 7.68 |
| fair-n2 | turns | 1/s | 15 | 100.8 | 101.9 | 102.9 | 103.8 | 103.9 | 102.0 | 0.98 |
| fair-n2 | longest wait | ms | 15 | 10.2 | 11.2 | 11.5 | 11.5 | 11.5 | 10.9 | 0.57 |
| fair-n4 | work | chunks/ms | 15 | 1138 | 1166 | 1173 | 1174 | 1174 | 1164 | 9.38 |
| fair-n4 | turns | 1/s | 15 | 100.7 | 101.9 | 102.9 | 103.6 | 103.7 | 102.1 | 0.99 |
| fair-n4 | longest wait | ms | 15 | 39.0 | 39.5 | 47.1 | 47.8 | 47.8 | 41.7 | 3.44 |
| fair-n8 | work | chunks/ms | 15 | 1117 | 1164 | 1175 | 1177 | 1177 | 1161 | 14.6 |
| fair-n8 | turns | 1/s | 15 | 100.8 | 102.0 | 102.9 | 103.7 | 103.8 | 102.3 | 0.74 |
| fair-n8 | longest wait | ms | 15 | 86.4 | 95.5 | 103.2 | 105.0 | 105.3 | 95.8 | 5.94 |
| fair-sleeper-n4 | late | us | 10441 | 24.0 | 1295 | 4428 | 11454 | 20377 | 1984 | 2271 |
| fair | yield | ns | 600 | 16054 | 18022 | 19377 | 20507 | 21573 | 18111 | 933.4 |
| 1-medium | l stretch | x | 30 | 1.11 | 1.20 | 1.22 | 1.25 | 1.25 | 1.20 | 0.0292 |
| 2-medium | l stretch | x | 30 | 1.31 | 1.39 | 1.41 | 1.44 | 1.45 | 1.38 | 0.0286 |
| 1-medium-elsewhere | l stretch | x | 30 | 1.12 | 1.20 | 1.22 | 1.25 | 1.26 | 1.20 | 0.0271 |
| 1-medium-elsewhere | l resume | ms | 30 | 0.001 | 0.23 | 0.28 | 1.52 | 2.02 | 0.28 | 0.33 |
| 2-medium-elsewhere | l stretch | x | 30 | 1.26 | 1.39 | 1.42 | 1.43 | 1.43 | 1.39 | 0.031 |
| 2-medium-elsewhere | l resume | ms | 30 | 0.001 | 0.23 | 0.30 | 3.28 | 4.49 | 0.37 | 0.78 |
| typical-k0-c100us | hand-off | us | 30 | 30.0 | 32.2 | 39.6 | 49.3 | 50.3 | 34.4 | 5.17 |
| typical-k1-c100us | hand-off | us | 30 | 32.6 | 35.0 | 43.2 | 53.3 | 54.0 | 37.1 | 5.54 |
| best-k0 | h wait | ms | 30 | 1.13 | 1.43 | 1.56 | 2.21 | 2.46 | 1.42 | 0.24 |
| best-k0 | h after release | ms | 30 | 0.068 | 0.12 | 0.21 | 0.32 | 0.33 | 0.14 | 0.0677 |
| best-k0 | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k4-c10ms | h wait | ms | 30 | 1.15 | 1.40 | 1.52 | 2.20 | 2.45 | 1.43 | 0.22 |
| best-k4-c10ms | h after release | ms | 30 | 0.059 | 0.10 | 0.16 | 0.19 | 0.19 | 0.11 | 0.0388 |
| best-k4-c10ms | threads before | threads | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| best-k16-c100us | h wait | ms | 30 | 3.64 | 4.84 | 6.37 | 7.62 | 8.05 | 4.93 | 1.06 |
| best-k16-c100us | h after release | ms | 30 | 2.35 | 3.55 | 4.17 | 5.76 | 5.94 | 3.50 | 0.86 |
| best-k16-c100us | threads before | threads | 30 | 11.0 | 11.0 | 12.0 | 13.0 | 13.0 | 11.5 | 0.63 |
| best-k16-c1ms | h wait | ms | 30 | 13.4 | 15.0 | 16.8 | 17.7 | 17.9 | 15.0 | 1.32 |
| best-k16-c1ms | h after release | ms | 30 | 12.2 | 13.8 | 14.9 | 16.2 | 16.2 | 13.6 | 1.19 |
| best-k16-c1ms | threads before | threads | 30 | 11.0 | 12.0 | 12.0 | 12.7 | 13.0 | 11.6 | 0.57 |
| best-k16-c10ms | h wait | ms | 30 | 112.4 | 114.6 | 127.3 | 135.8 | 135.8 | 119.4 | 7.54 |
| best-k16-c10ms | h after release | ms | 30 | 111.1 | 113.3 | 126.0 | 133.6 | 133.7 | 118.0 | 7.40 |
| best-k16-c10ms | threads before | threads | 30 | 11.0 | 11.0 | 12.1 | 13.0 | 13.0 | 11.6 | 0.68 |
| worst-k16-c100us | light wait | ms | 30 | 25.3 | 28.8 | 32.3 | 34.1 | 34.3 | 28.8 | 2.73 |
| worst-k16-c100us | light after release | ms | 30 | 0.80 | 1.18 | 1.50 | 1.70 | 1.70 | 1.20 | 0.22 |
| worst-k16-c100us | threads before | threads | 30 | 4.00 | 4.00 | 5.00 | 5.00 | 5.00 | 4.33 | 0.48 |
| worst-k16-c10ms | light wait | ms | 30 | 63.3 | 73.4 | 78.0 | 79.6 | 79.7 | 73.1 | 4.02 |
| worst-k16-c10ms | light after release | ms | 30 | 30.8 | 41.2 | 50.9 | 51.2 | 51.2 | 44.9 | 6.16 |
| worst-k16-c10ms | threads before | threads | 30 | 3.00 | 4.00 | 5.00 | 5.00 | 5.00 | 4.40 | 0.62 |

Against the baseline:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| fair-n1 | work | chunks/ms | 1136 | 1169 | 0.97x (within noise) | +2.9% |
| fair-n2 | work | chunks/ms | 1148 | 1166 | 0.99x (within noise) | +1.5% |
| fair-n2 | turns | 1/s | 15.0 | 101.9 | 0.15x | +580.4% |
| fair-n2 | longest wait | ms | 66.9 | 11.2 | 5.95x | -83.2% |
| fair-n4 | work | chunks/ms | 1143 | 1166 | 0.98x (within noise) | +2.0% |
| fair-n4 | turns | 1/s | 15.0 | 101.9 | 0.15x | +580.3% |
| fair-n4 | longest wait | ms | 326.5 | 39.5 | 8.26x | -87.9% |
| fair-n8 | work | chunks/ms | 1142 | 1164 | 0.98x (within noise) | +2.0% |
| fair-n8 | turns | 1/s | 15.0 | 102.0 | 0.15x | +580.6% |
| fair-n8 | longest wait | ms | 655.0 | 95.5 | 6.86x | -85.4% |
| fair-sleeper-n4 | late | us | 1112 | 1295 | 0.86x (within noise) | +16.5% |
| fair | yield | ns | 18147 | 18022 | 1.01x (within noise) | -0.7% |
| 1-medium | l stretch | x | 1.32 | 1.20 | 1.10x | -8.7% |
| 2-medium | l stretch | x | 1.44 | 1.39 | 1.04x | -3.6% |
| 1-medium-elsewhere | l stretch | x | 1.36 | 1.20 | 1.13x | -11.5% |
| 1-medium-elsewhere | l resume | ms | 0.26 | 0.23 | 1.10x (within noise) | -9.3% |
| 2-medium-elsewhere | l stretch | x | 1.53 | 1.39 | 1.10x | -9.0% |
| 2-medium-elsewhere | l resume | ms | 0.26 | 0.23 | 1.12x (within noise) | -10.6% |
| typical-k0-c100us | hand-off | us | 30.0 | 32.2 | 0.93x (within noise) | +7.5% |
| typical-k1-c100us | hand-off | us | 33.1 | 35.0 | 0.95x (within noise) | +5.7% |
| best-k0 | h wait | ms | 1.40 | 1.43 | 0.97x (within noise) | +2.7% |
| best-k0 | h after release | ms | 0.12 | 0.12 | 0.96x (within noise) | +4.3% |
| best-k0 | threads before | threads | 0 | 0 | - | - |
| best-k4-c10ms | h wait | ms | 1.37 | 1.40 | 0.98x (within noise) | +2.2% |
| best-k4-c10ms | h after release | ms | 0.0845 | 0.10 | 0.81x (within noise) | +23.1% |
| best-k4-c10ms | threads before | threads | 0 | 0 | - | - |
| best-k16-c100us | h wait | ms | 1.37 | 4.84 | 0.28x | +253.7% |
| best-k16-c100us | h after release | ms | 0.0965 | 3.55 | 0.03x | +3580.8% |
| best-k16-c100us | threads before | threads | 0 | 11.0 | - | - |
| best-k16-c1ms | h wait | ms | 1.37 | 15.0 | 0.09x | +994.3% |
| best-k16-c1ms | h after release | ms | 0.0825 | 13.8 | 0.01x | +16683.0% |
| best-k16-c1ms | threads before | threads | 0 | 12.0 | - | - |
| best-k16-c10ms | h wait | ms | 1.35 | 114.6 | 0.01x | +8394.9% |
| best-k16-c10ms | h after release | ms | 0.08 | 113.3 | 0.00x | +141508.8% |
| best-k16-c10ms | threads before | threads | 0 | 11.0 | - | - |
| worst-k16-c100us | light wait | ms | 29.6 | 28.8 | 1.03x (within noise) | -2.8% |
| worst-k16-c100us | light after release | ms | 3.59 | 1.18 | 3.05x | -67.2% |
| worst-k16-c100us | threads before | threads | 16.0 | 4.00 | 4.00x | -75.0% |
| worst-k16-c10ms | light wait | ms | 187.9 | 73.4 | 2.56x | -60.9% |
| worst-k16-c10ms | light after release | ms | 161.9 | 41.2 | 3.93x | -74.5% |
| worst-k16-c10ms | threads before | threads | 16.0 | 4.00 | 4.00x | -75.0% |

**What is better.** The longest wait falls to between a sixth and an eighth: 326 to 39.5 ms with four threads, 655 to 95.5 with eight. The owner of a contended `Mutex` that is made heavier on another CPU (`l resume`) ran more than 1 ms after it was asked in 2 of 60 rounds, at most 4.5 ms, where it was 10 of 60 and up to 27.4: that wait ends with the running thread's turn. `l stretch`, how much longer the owner takes beside medium threads, falls by 4 to 12 % in these cases.

**What it costs.** `work` is within the noise. By arithmetic, a switch takes about 18 us in this debug kernel (`yield`), so 102 of them a second are 0.18 % of the CPU, where 15 were 0.03 %. What a thread loses by finding its cache cold is not in these numbers: an emulator has no cache.

**What is only moved.** The thread that sleeps is late by about as much on average, 1.9 ms before and 2.0 after. It never sleeps off what it owes: it is charged for its work and has to wait its share of it out. With 64 ms that came as few long waits, with 8 ms it comes as many short ones: the p90 goes from 1.4 to 4.4 ms, and the largest from 174 to 20.4.

**What is worse, and follows from the design.** The key of a wait queue moves a heavier waiter forward by a period at its weight (`docs/perf/261218/wait-queue-key.md`), so that is an eighth of what it was as well: 7.9 ms and not 63 for eight levels. In the `k16` cases the waiters arrive over about 25 ms. A boosted holder queued behind 16 of them passed all 16 before and passes 4 or 5 now, so with waiters that hold the lock for 10 ms it runs 113 ms after the release and not at once. The other side gains the same: a light waiter that 16 heavier ones come after is passed by 4, and runs 41 ms after the release and not 162. With 4 waiters or fewer, which arrive within the window, nothing changes, and a whole `ktest` run was seen to have more than one waiter at a time in two parks only.

A hand-off (`typical`) is 2 us slower at the median, within the noise.

## Conclusion

The wait for a turn is what the slice was meant to make it, at a cost that does not show here. What does not follow: a thread that sleeps and works a little beside busy ones is not served sooner on average. That is Fair's rule for what a thread owes and not the slice's length.

The user kept the wait queue's key on numbers taken at 64 ms. At 8 ms its best case is there only for waiters that arrive within 8 ms of each other. Whether the key should have a length of its own is open.

Not measured:
- hardware, and with it the cache a switch costs;
- round-robin, whose turn is as long: out of scope by the user's decision;
- a debug kernel is all there is for the kernel shell, so the release kernel's switch is not measured.
