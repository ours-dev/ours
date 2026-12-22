# handle-lookup: performance report

**Date**: 2026-12-22
**Status**: Done

## Question

What finding an object by a handle costs, alone and with four CPUs at it. `.agents/tasks/capability-merge/DESIGN.md` moves a ring's lookups from `CapTable`, which takes no lock, to the handle table, which takes a mutex, and its decision D6 (table mutex, or a state word in each slot) waits for these numbers. The user started step 0 on 2026-12-22. No repair item.

## Method

`handlelookup.bench` (`benches/kernel/object/handle_lookup_bench.cpp`) in the kernel and `handle-lookup-host-bench` (`handle_lookup_host_bench.cpp`) on the build machine. Four schemes:

| scheme | What one lookup does |
|---|---|
| `private` | Two atomic writes to a line of the thread's own, no lookup: the control for threads taking turns |
| `cap` | `CapTable::resolve` and the quota check, what a ring does today; writes nothing and takes no reference |
| `table` | `HandleTable::get_dispatcher`: the mutex, the checks, a reference taken and dropped |
| `pinned` | A prototype slot (`pinned_slot.hpp`): pin by compare-exchange, check, take and drop a reference, unpin. The reader's side only |

Each scheme runs with one thread (`1t`), four threads on a handle each (`4t-own`) and four threads on one handle (`4t-same`). One sample is one round: the threads meet, each does its lookups back to back (2000 in the kernel, 100000 on the host), and the round's time over that count is the time of one thread's lookup. 30 rounds a run, three runs, 90 samples a case.

The host runs `CapTable` and the pinned slot as the kernel has them, but its `table` is a stand-in: a `std::mutex` and a `std::shared_ptr`, so it measures this shape of lock on real caches, not the kernel's `Mutex`. The kernel numbers are the real `HandleTable` and are emulated: none is a hardware number. The release kernel is the one to read; the debug kernel differs by assertions and verbose logging. Under the emulator `private` does not get slower with four threads, so its CPUs run in parallel.

The release kernel has no shell by default. Its image was built into `out/bench.x86` with three lines of `kernel/products/image/dev/BUILD.gn` changed for the run and put back (`userboot.next=bin/shell`, `kernel.shell=true`, `kernel.debug_read=false`):

```bash
python3 scripts/kshell_run.py --out out/bench.x86 --image rel 'handlelookup.bench all csv samples=30'
```

The debug kernel and the host:

```bash
python3 scripts/kshell_run.py --out out/bringup.x86 'handlelookup.bench all csv samples=30'
```

```bash
out/bringup.x86/host/obj/benches/kernel/object/handle-lookup-host-bench 30
```

Raw samples: `handle-lookup/baseline-host.csv`, `baseline-rel.csv`, `baseline-dbg.csv`.

## Baseline

The host, real processors (`baseline-host.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 90 | 3.25 | 3.26 | 3.31 | 3.40 | 3.46 | 3.28 | 0.0355 |
| private-4t-own | ns/lookup | ns | 90 | 3.27 | 3.38 | 3.51 | 4.20 | 4.26 | 3.41 | 0.18 |
| private-4t-same | ns/lookup | ns | 90 | 3.31 | 3.40 | 3.66 | 4.97 | 5.31 | 3.48 | 0.30 |
| cap-1t | ns/lookup | ns | 90 | 1.74 | 1.75 | 1.78 | 1.82 | 1.88 | 1.76 | 0.0187 |
| cap-4t-own | ns/lookup | ns | 90 | 1.77 | 1.78 | 2.19 | 2.44 | 2.63 | 1.91 | 0.18 |
| cap-4t-same | ns/lookup | ns | 90 | 1.77 | 1.79 | 2.26 | 3.15 | 4.53 | 1.99 | 0.36 |
| table-1t | ns/lookup | ns | 90 | 6.20 | 6.26 | 6.35 | 6.59 | 6.66 | 6.28 | 0.0902 |
| table-4t-own | ns/lookup | ns | 90 | 78.2 | 122.3 | 140.1 | 144.0 | 146.0 | 121.2 | 15.5 |
| table-4t-same | ns/lookup | ns | 90 | 71.0 | 108.3 | 117.5 | 127.1 | 128.0 | 107.3 | 8.86 |
| pinned-1t | ns/lookup | ns | 90 | 5.06 | 5.09 | 5.19 | 5.39 | 5.50 | 5.11 | 0.0767 |
| pinned-4t-own | ns/lookup | ns | 90 | 5.15 | 5.25 | 5.46 | 6.75 | 7.80 | 5.33 | 0.33 |
| pinned-4t-same | ns/lookup | ns | 90 | 359.8 | 426.7 | 440.7 | 522.7 | 545.0 | 429.3 | 22.1 |

The release kernel, emulated (`baseline-rel.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 90 | 17.0 | 18.0 | 21.6 | 29.6 | 30.5 | 18.7 | 2.75 |
| private-4t-own | ns/lookup | ns | 90 | 8.00 | 11.0 | 41.8 | 65.5 | 65.5 | 19.2 | 15.0 |
| private-4t-same | ns/lookup | ns | 90 | 8.00 | 10.0 | 31.6 | 40.3 | 43.0 | 14.4 | 9.17 |
| cap-1t | ns/lookup | ns | 90 | 25.5 | 26.0 | 26.5 | 28.0 | 28.0 | 26.0 | 0.50 |
| cap-4t-own | ns/lookup | ns | 90 | 27.0 | 28.0 | 32.0 | 35.4 | 38.5 | 29.0 | 2.10 |
| cap-4t-same | ns/lookup | ns | 90 | 27.0 | 29.0 | 32.5 | 35.2 | 36.5 | 29.4 | 2.07 |
| table-1t | ns/lookup | ns | 90 | 161.0 | 168.5 | 172.6 | 181.8 | 184.5 | 169.6 | 3.47 |
| table-4t-own | ns/lookup | ns | 90 | 811.0 | 826.2 | 839.0 | 851.8 | 854.0 | 827.2 | 9.09 |
| table-4t-same | ns/lookup | ns | 90 | 826.0 | 847.0 | 870.0 | 6543 | 52289 | 1421 | 5422 |
| pinned-1t | ns/lookup | ns | 90 | 84.5 | 85.5 | 88.1 | 92.3 | 94.5 | 86.0 | 1.70 |
| pinned-4t-own | ns/lookup | ns | 90 | 86.5 | 88.5 | 94.0 | 96.4 | 100.0 | 89.5 | 2.75 |
| pinned-4t-same | ns/lookup | ns | 90 | 424.0 | 432.0 | 510.4 | 673.4 | 721.5 | 450.5 | 52.6 |

The debug kernel, emulated (`baseline-dbg.csv`):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 90 | 9.00 | 11.0 | 20.6 | 36.0 | 36.0 | 14.2 | 6.41 |
| private-4t-own | ns/lookup | ns | 90 | 8.00 | 9.50 | 13.6 | 43.8 | 86.5 | 11.5 | 9.03 |
| private-4t-same | ns/lookup | ns | 90 | 8.00 | 9.50 | 15.4 | 49.6 | 82.5 | 12.1 | 9.34 |
| cap-1t | ns/lookup | ns | 90 | 25.0 | 26.5 | 28.1 | 57.2 | 95.0 | 28.0 | 7.99 |
| cap-4t-own | ns/lookup | ns | 90 | 27.0 | 31.5 | 47.1 | 70.3 | 76.5 | 35.2 | 9.47 |
| cap-4t-same | ns/lookup | ns | 90 | 27.0 | 29.0 | 33.1 | 51.0 | 123.5 | 31.0 | 10.3 |
| table-1t | ns/lookup | ns | 90 | 200.5 | 208.8 | 221.1 | 301.9 | 390.5 | 213.9 | 22.1 |
| table-4t-own | ns/lookup | ns | 90 | 966.5 | 985.5 | 1031 | 59948 | 222321 | 3889 | 23641 |
| table-4t-same | ns/lookup | ns | 90 | 998.0 | 1028 | 1072 | 147980 | 181157 | 5875 | 26698 |
| pinned-1t | ns/lookup | ns | 90 | 87.5 | 88.0 | 90.0 | 97.6 | 102.5 | 88.8 | 1.99 |
| pinned-4t-own | ns/lookup | ns | 90 | 89.0 | 93.5 | 132.1 | 183.0 | 199.0 | 107.3 | 23.1 |
| pinned-4t-same | ns/lookup | ns | 90 | 431.5 | 441.2 | 528.6 | 747.5 | 767.5 | 469.3 | 75.3 |

By the medians:

| Case | Host: `cap` / `table` / `pinned` | Release kernel: `cap` / `table` / `pinned` |
|---|---|---|
| One thread | 1.8 / 6.3 / 5.1 ns | 26 / 169 / 86 ns |
| Four threads, a handle each | 1.8 / 122 / 5.3 ns | 28 / 826 / 89 ns |
| Four threads, one handle | 1.8 / 108 / 427 ns | 29 / 847 / 432 ns |

- **Alone, the mutex costs little on real processors**: 1.2 ns over the state word. In the emulated kernel it is twice the state word.
- **On different handles the state word scales and the mutex does not.** The pinned slot is as fast with four threads as with one; the table's lookup is 20 times slower on the host and 5 times slower in the release kernel.
- **On one handle the state word is the worst of the three on real processors**, 4 times the mutex's time: every lookup writes the slot's word twice and the reference count twice, and all four CPUs do so at once, where the mutex puts the losers aside and lets one run. The emulator, which models no cache, shows the opposite, so the emulated `4t-same` comparison is not to be used.
- **`CapTable` is flat because it writes nothing**, not even a reference count, so it is not the same work as the other two.
- **A lock that sleeps stalls now and then.** Over the six kernel boots, 6 of the 360 rounds of `table-4t-own` and `table-4t-same` took 80 to 445 ms where 2 to 8 ms is usual, and no case without a mutex did (`docs/repairs/261222/kernel-sync.md`). They are why the `p99` and `max` of those cases are far from their medians.

For scale, in the same emulator one message there and back through a ring takes 3348 ns at the median with two system calls (`event-ring-call-completion.md`, debug kernel). Under D6 (a) the lookup is once for a run of entries in a `ring_enter`, not once a message.

## Stages

### Stage 1: a prototype of a reader that writes nothing

Nothing in the kernel changed; `handlelookup.bench` gained two cases, so this is a measurement of a candidate, not a gain.

- Commit: the one that adds this section.
- The user's decision and prediction: the user asked for the cost to be attacked at its root rather than cached over (2026-12-22), then for a prototype; no prediction was asked for.

`rcu` makes the table's checks on the live `Handle` (the arena slot, the table, revocation, the right, the object's type) inside an `IrqRcuReadGuard`, with no lock and no reference. `bare` makes the same checks with no guard: what each lookup costs when one guard covers many, as a run of sends would. `grace` is one `irq_rcu_synchronize()`, what releasing a closed handle would have to wait for. The reader is not safe by itself: nothing yet holds a slot's reuse or an object's release back for it.

In guest instructions (`-icount shift=0`, one boot, one thread; the guard and the checks do the same work in every round):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 30 | 2.33 | 2.33 | 2.33 | 2.33 | 2.33 | 2.33 | 0.00249 |
| private-4t-own | ns/lookup | ns | 30 | 9.60 | 9.60 | 9.60 | 15.6 | 18.1 | 9.88 | 1.55 |
| private-4t-same | ns/lookup | ns | 30 | 9.60 | 9.60 | 9.60 | 15.6 | 18.1 | 9.88 | 1.55 |
| cap-1t | ns/lookup | ns | 30 | 50.1 | 50.1 | 50.1 | 50.1 | 50.1 | 50.1 | 0 |
| cap-4t-own | ns/lookup | ns | 30 | 200.6 | 200.6 | 200.8 | 207.7 | 209.4 | 201.0 | 1.68 |
| cap-4t-same | ns/lookup | ns | 30 | 200.6 | 200.6 | 200.6 | 207.5 | 209.1 | 201.0 | 1.62 |
| table-1t | ns/lookup | ns | 30 | 158.1 | 158.1 | 158.1 | 158.1 | 158.1 | 158.1 | 0.00203 |
| table-4t-own | ns/lookup | ns | 30 | 632.6 | 632.6 | 680.6 | 20523 | 24600 | 1774 | 4674 |
| table-4t-same | ns/lookup | ns | 30 | 632.6 | 632.6 | 15546 | 22540 | 24302 | 3135 | 6317 |
| pinned-1t | ns/lookup | ns | 30 | 95.1 | 95.1 | 95.1 | 95.1 | 95.1 | 95.1 | 0.00249 |
| pinned-4t-own | ns/lookup | ns | 30 | 380.6 | 380.6 | 381.8 | 387.7 | 389.4 | 381.1 | 1.69 |
| pinned-4t-same | ns/lookup | ns | 30 | 380.6 | 380.6 | 380.9 | 387.5 | 389.1 | 381.1 | 1.67 |
| rcu-1t | ns/lookup | ns | 30 | 104.1 | 104.1 | 104.1 | 104.1 | 104.1 | 104.1 | 0.00203 |
| rcu-4t-own | ns/lookup | ns | 30 | 416.6 | 416.6 | 417.9 | 423.5 | 425.1 | 417.1 | 1.64 |
| rcu-4t-same | ns/lookup | ns | 30 | 416.6 | 416.6 | 417.1 | 423.8 | 425.4 | 417.1 | 1.75 |
| bare-1t | ns/lookup | ns | 30 | 41.1 | 41.1 | 41.1 | 41.1 | 41.1 | 41.1 | 0.00203 |
| bare-4t-own | ns/lookup | ns | 30 | 164.6 | 164.6 | 164.9 | 171.3 | 173.3 | 165.0 | 1.61 |
| bare-4t-same | ns/lookup | ns | 30 | 164.6 | 164.6 | 164.6 | 171.6 | 173.3 | 165.0 | 1.64 |
| grace | ns/grace | ns | 30 | 5178 | 5178 | 5178 | 22925 | 30174 | 6011 | 4564 |

The multi-thread rows of that file mean nothing, one CPU running at a time.

On the emulator's clock (three boots), with the machine loaded by other sessions' emulators (load average 14 to 18):

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| private-1t | ns/lookup | ns | 90 | 7.50 | 8.00 | 8.50 | 11.7 | 17.0 | 8.30 | 1.01 |
| private-4t-own | ns/lookup | ns | 90 | 11.5 | 35.5 | 45.1 | 61.6 | 62.5 | 34.7 | 9.93 |
| private-4t-same | ns/lookup | ns | 90 | 11.0 | 34.5 | 48.1 | 56.6 | 57.0 | 30.1 | 15.4 |
| cap-1t | ns/lookup | ns | 90 | 26.5 | 27.2 | 38.1 | 47.6 | 48.5 | 30.0 | 5.19 |
| cap-4t-own | ns/lookup | ns | 90 | 27.5 | 41.5 | 67.7 | 96.5 | 101.0 | 46.5 | 16.4 |
| cap-4t-same | ns/lookup | ns | 90 | 27.5 | 32.8 | 59.6 | 73.0 | 81.0 | 37.1 | 12.4 |
| table-1t | ns/lookup | ns | 90 | 180.0 | 209.8 | 251.8 | 280.3 | 290.5 | 211.1 | 26.8 |
| table-4t-own | ns/lookup | ns | 90 | 847.0 | 6272 | 111443 | 132911 | 132928 | 41903 | 47623 |
| table-4t-same | ns/lookup | ns | 90 | 831.0 | 35975 | 120040 | 137274 | 140046 | 44943 | 48612 |
| pinned-1t | ns/lookup | ns | 90 | 90.0 | 107.5 | 136.0 | 160.5 | 192.5 | 110.9 | 19.2 |
| pinned-4t-own | ns/lookup | ns | 90 | 118.5 | 185.8 | 211.1 | 230.6 | 231.5 | 178.6 | 31.3 |
| pinned-4t-same | ns/lookup | ns | 90 | 368.0 | 777.2 | 849.6 | 907.5 | 1016 | 766.0 | 84.6 |
| rcu-1t | ns/lookup | ns | 90 | 121.0 | 125.0 | 155.1 | 178.6 | 195.5 | 132.4 | 15.6 |
| rcu-4t-own | ns/lookup | ns | 90 | 125.0 | 165.5 | 218.0 | 474.3 | 1650 | 189.3 | 160.5 |
| rcu-4t-same | ns/lookup | ns | 90 | 149.0 | 172.2 | 204.2 | 234.1 | 247.0 | 177.5 | 20.2 |
| bare-1t | ns/lookup | ns | 90 | 38.5 | 45.0 | 63.6 | 85.2 | 107.0 | 49.7 | 12.3 |
| bare-4t-own | ns/lookup | ns | 90 | 43.0 | 58.8 | 80.8 | 120.0 | 128.5 | 63.9 | 16.3 |
| bare-4t-same | ns/lookup | ns | 90 | 39.0 | 50.0 | 79.2 | 137.8 | 156.5 | 56.7 | 20.3 |
| grace | ns/grace | ns | 90 | 43730 | 50625 | 56809 | 63006 | 64030 | 51512 | 4170 |

The controls moved as much as the cases under study: `private`, which looks nothing up, takes three times as long with four threads as with one, and `table-4t` reached tens of microseconds against 826 and 847 ns in the baseline. So the four-thread rows of this stage say only that `rcu` and `bare` stay near their one-thread time, as `cap` does, and nothing about their size. `pinned-4t-same` and `table-4t` are read from the baseline.

- **The guard is most of `rcu`'s cost**: 104 instructions against 41 for the checks alone. One guard per lookup saves a third of the mutex's lookup (158); one guard for a run of lookups saves three quarters, and is then below `CapTable` (50).
- **The mutex's lookup here takes one reference.** The send path takes three, and was measured at about 250 instructions (`endpoint-object.md`).
- **A grace period is about 5200 instructions**, an interrupt to each CPU and the wait for it: closes have to share one, not each wait for its own.


### Stage 2: a send borrows its endpoint from a table of one thread

- Commit: `b7330284e`, against its parent `5ad3dbc90`.
- The user's decision and prediction: the user chose to build this first, ahead of the deferred release (2026-12-22); no prediction was asked for.

`ipc.bench` in the release kernel, built and booted as for `endpoint-object.md`. Only the last two cases send through an endpoint; the other six are the control. The benchmark's domains are made up, so their table is still found under the broker's `m_lock` before and after. Raw samples: `handle-lookup/stage-2-*.csv`.

In guest instructions (`-icount shift=0`, one CPU, two boots a side, which gave identical medians). After:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 60 | 2596 | 2596 | 2596 | 2596 | 2596 | 2596 | 0.00879 |
| 16-batch-rtt | ns/op | ns | 60 | 848.1 | 848.1 | 848.1 | 848.1 | 848.1 | 848.1 | 0.00879 |
| 32-client-fan-in | ns/op | ns | 60 | 850.1 | 850.1 | 850.1 | 858.7 | 858.7 | 850.4 | 1.56 |
| 4k-payload-rpc | ns/op | ns | 60 | 8674 | 8674 | 8674 | 8674 | 8674 | 8674 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 60 | 4801 | 4801 | 4801 | 4801 | 4801 | 4801 | 0 |
| 32-session-lifecycle | ns/op | ns | 60 | 3426 | 3426 | 3426 | 3426 | 3426 | 3426 | 0.0176 |
| 1-msg-channel-call | ns/op | ns | 60 | 2812 | 2812 | 2812 | 2812 | 2812 | 2812 | 0.0161 |
| 2-worker-mpmc-fan-in | ns/op | ns | 60 | 1751 | 1751 | 1751 | 1751 | 1751 | 1751 | 0.0198 |

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 2564 | 2596 | 0.99x | +1.2% |
| 16-batch-rtt | ns/op | ns | 835.1 | 848.1 | 0.98x | +1.6% |
| 32-client-fan-in | ns/op | ns | 837.1 | 850.1 | 0.98x | +1.5% |
| 4k-payload-rpc | ns/op | ns | 8661 | 8674 | 1.00x | +0.1% |
| irq-wakeup-ack-rpc | ns/op | ns | 4729 | 4801 | 0.99x | +1.5% |
| 32-session-lifecycle | ns/op | ns | 3426 | 3426 | 1.00x (within noise) | -0.0% |
| 1-msg-channel-call | ns/op | ns | 2837 | 2812 | 1.01x | -0.9% |
| 2-worker-mpmc-fan-in | ns/op | ns | 1775 | 1751 | 1.01x | -1.3% |

On the emulator's clock (four CPUs, one boot a side), where every case is within the machine's noise:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 2723 | 2893 | 0.94x (within noise) | +6.2% |
| 16-batch-rtt | ns/op | ns | 861.3 | 918.0 | 0.94x (within noise) | +6.6% |
| 32-client-fan-in | ns/op | ns | 865.2 | 919.9 | 0.94x (within noise) | +6.3% |
| 4k-payload-rpc | ns/op | ns | 8836 | 8508 | 1.04x (within noise) | -3.7% |
| irq-wakeup-ack-rpc | ns/op | ns | 5324 | 5395 | 0.99x (within noise) | +1.3% |
| 32-session-lifecycle | ns/op | ns | 3211 | 3031 | 1.06x (within noise) | -5.6% |
| 1-msg-channel-call | ns/op | ns | 2994 | 3158 | 0.95x (within noise) | +5.5% |
| 2-worker-mpmc-fan-in | ns/op | ns | 1814 | 1898 | 0.96x (within noise) | +4.6% |

- **A call through an endpoint saves about 25 instructions**, 1%. The estimate from stage 1 for one lookup was over 100.
- **The six control cases cost 0 to 72 instructions more.** They send through ring capabilities and take no borrow. The send run's function grew by 355 bytes and its target structure gained a read guard, a pointer and a reference; which of these costs what was not taken apart. Allowing for that, the borrow itself saves about 40 to 60 instructions.
- **The guard eats most of what the lock cost.** Stage 1 had already shown it: 104 instructions with a guard against 41 for the checks alone. An uncontended mutex and two references cost little more than interrupts off and preemption off.
- **There is no contention to remove.** A table that may be borrowed from belongs to a process of one thread, whose lookups never meet.

## Conclusion

The numbers do not show the mutex costing anything that matters to a thread alone, and show it costing much when threads of one process do nothing but look handles up at the same time, which no program here does. The state word wins that case when the handles differ and loses it when they are the same, as threads of a process sending to one endpoint would be. The user chose D6 (a), the table mutex, on 2026-12-22.

Not measured: the closer's side of the state word, which the prototype does not have; a lookup between other work, where the four threads would seldom meet; more than four CPUs; x86 hardware; what 128 bytes a slot costs the arena.

Stage 2 built the borrow for processes of one thread and measured it end to end: about 1% on a call through an endpoint, and a little lost on the paths that do not use one. Whether to keep it is the user's to decide.
