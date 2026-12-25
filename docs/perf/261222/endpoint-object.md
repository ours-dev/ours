# endpoint-object: performance report

**Date**: 2026-12-22
**Status**: Measuring

## Question
What a send through an endpoint costs now that the endpoint is a kernel object looked up in the sender's handle table (`.agents/tasks/capability-merge/DESIGN.md`, step 2a, which asks for `ipc.bench` before and after). Step 2b sends every ring send the same way, so the answer is wanted before it.

## Method
The release kernel under QEMU TCG on an Apple M5 Pro, four CPUs; none of these is a hardware number. The image was built into `out/bench.x86` with three lines of `kernel/products/image/dev/BUILD.gn` changed for the run and put back (`userboot.next=bin/shell`, `kernel.shell=true`, `kernel.debug_read=false`). `ipc.bench all mode=event-ring suite=standard csv samples=30`, then the same with `suite=extended`, one boot each, before and after `a6fa91103`. Only the last two cases send through an endpoint; the other six use ring capabilities and serve as the control. Raw samples: `docs/perf/261222/endpoint-object/`.

The benchmark's two domains are made up: their handle table is found under the broker's `m_lock`. A process submitting on its own ring does not take that lock, so the endpoint cases cost more here than they would in a process. That lock is separated out below.

## Baseline
| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 30 | 2777 | 2893 | 3071 | 3346 | 3441 | 2928 | 129.3 |
| 16-batch-rtt | ns/op | ns | 30 | 871.1 | 918.0 | 1071 | 1127 | 1133 | 939.8 | 71.3 |
| 32-client-fan-in | ns/op | ns | 30 | 871.1 | 914.1 | 953.5 | 1026 | 1043 | 918.9 | 34.1 |
| 4k-payload-rpc | ns/op | ns | 30 | 8859 | 9328 | 9767 | 10359 | 10531 | 9384 | 332.2 |
| irq-wakeup-ack-rpc | ns/op | ns | 30 | 5383 | 5570 | 5984 | 6859 | 7102 | 5676 | 347.0 |
| 32-session-lifecycle | ns/op | ns | 30 | 3195 | 3352 | 3682 | 5468 | 5984 | 3479 | 511.7 |
| 1-msg-channel-call | ns/op | ns | 30 | 2742 | 2828 | 2918 | 2954 | 2961 | 2840 | 54.6 |
| 2-worker-mpmc-fan-in | ns/op | ns | 30 | 1438 | 1484 | 1528 | 1657 | 1703 | 1496 | 46.2 |

## Stages

### Stage 1: the endpoint is a kernel object

- Commit: `a6fa91103`.
- The user's decision and prediction: decision D6 keeps the handle table's mutex; no prediction was asked for.

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 30 | 2723 | 2783 | 2822 | 3098 | 3195 | 2793 | 84.4 |
| 16-batch-rtt | ns/op | ns | 30 | 867.2 | 890.6 | 938.3 | 1044 | 1078 | 902.9 | 39.2 |
| 32-client-fan-in | ns/op | ns | 30 | 871.1 | 894.5 | 925.8 | 1046 | 1051 | 905.9 | 40.9 |
| 4k-payload-rpc | ns/op | ns | 30 | 8750 | 9000 | 9159 | 10255 | 10672 | 9035 | 331.8 |
| irq-wakeup-ack-rpc | ns/op | ns | 30 | 5352 | 5414 | 5527 | 5614 | 5625 | 5435 | 68.4 |
| 32-session-lifecycle | ns/op | ns | 30 | 3227 | 3297 | 3359 | 4567 | 5047 | 3359 | 321.1 |
| 1-msg-channel-call | ns/op | ns | 30 | 3125 | 3150 | 3451 | 3672 | 3711 | 3228 | 153.6 |
| 2-worker-mpmc-fan-in | ns/op | ns | 30 | 1984 | 2004 | 2077 | 2329 | 2414 | 2029 | 79.1 |

Against the baseline:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 2893 | 2783 | 1.04x (within noise) | -3.8% |
| 16-batch-rtt | ns/op | ns | 918.0 | 890.6 | 1.03x (within noise) | -3.0% |
| 32-client-fan-in | ns/op | ns | 914.1 | 894.5 | 1.02x (within noise) | -2.1% |
| 4k-payload-rpc | ns/op | ns | 9328 | 9000 | 1.04x (within noise) | -3.5% |
| irq-wakeup-ack-rpc | ns/op | ns | 5570 | 5414 | 1.03x (within noise) | -2.8% |
| 32-session-lifecycle | ns/op | ns | 3352 | 3297 | 1.02x (within noise) | -1.6% |
| 1-msg-channel-call | ns/op | ns | 2828 | 3150 | 0.90x | +11.4% |
| 2-worker-mpmc-fan-in | ns/op | ns | 1484 | 2004 | 0.74x | +35.0% |

The six control cases are within noise. A call through an endpoint costs about 0.32 us (11%) more, and the two-worker fan-in, where 32 clients each send through their own handle, about 0.52 us (35%) more per call. A lookup now takes the table's mutex and two reference counts (plus `m_lock` here), once for each run of entries through one handle, and a run ends where the handle changes.

#### Where the cost goes

Wall-clock numbers moved by hundreds of nanoseconds between runs while other sessions used the machine, so the cost was taken apart with guest time counted in instructions (`-icount shift=0`, one CPU). The two rounds gave identical medians. `scripts/qemu_boot.py` was changed for the run and put back, as were the temporary variants of the broker. Samples: `breakdown-*.csv`.

From before the change to the commit:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-channel-call | ns/op | ns | 2575 | 2837 | 0.91x | +10.2% |
| 2-worker-mpmc-fan-in | ns/op | ns | 1399 | 1775 | 0.79x | +26.8% |

Without the broker's lock, which only the benchmark's made-up domains take:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-channel-call | ns/op | ns | 2837 | 2788 | 1.02x | -1.7% |
| 2-worker-mpmc-fan-in | ns/op | ns | 1775 | 1727 | 1.03x | -2.7% |

With the target from a cache instead of the table:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-channel-call | ns/op | ns | 2788 | 2535 | 1.10x | -9.1% |
| 2-worker-mpmc-fan-in | ns/op | ns | 1727 | 1514 | 1.14x | -12.3% |

With a run no longer ended where the handle changes:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-channel-call | ns/op | ns | 2535 | 2535 | 1.00x (within noise) | +0.0% |
| 2-worker-mpmc-fan-in | ns/op | ns | 1514 | 1379 | 1.10x | -8.9% |

| Part, instructions per call | 1-msg-channel-call | 2-worker-mpmc-fan-in |
|---|---|---|
| all of it (A - base) | +262 | +376 |
| the broker's lock, benchmark only (A - B) | 49 | 48 |
| the lookup: table mutex and reference counts (B - C) | 253 | 213 |
| runs ended at a new handle (C - D) | 0 | 135 |
| the rest of the change (D - base) | -40 | -20 |

A process would pay B - base: about 210 and 330 instructions. These count instructions only: the cost of an atomic on real cores and of two threads meeting on one table's mutex are not in them.

## Conclusion
This is a cost added, not a gain. Nothing has been optimised; the candidates are in `docs/repairs/261222/event-ring.md` and wait for the user's decision.
