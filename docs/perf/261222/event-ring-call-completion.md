# event-ring-call-completion: performance report

**Date**: 2026-12-22
**Status**: Done

## Question
What it costs that every Send the kernel takes is answered (`docs/changes/261222/event-ring.md`): a Send now sets a completion slot aside on its reply ring, under that ring's lock, and a reply claims its pending record before writing the answer. The user chose this design on 2026-12-22 on condition that the cost be measured before and after.

## Method
QEMU x86_64 (Nehalem model, 4 CPUs) emulated on an arm64 macOS host, `out/bringup.x86`, dbg image, `//benches/kernel/ipc`:

```bash
python3 scripts/kshell_run.py --out out/bringup.x86 'ipc.bench mode=event-ring suite=standard all csv samples=30'
```

`ns/op` is elapsed time per operation and needs the processor's caches, so none of these is a hardware number; `all` ran it under the emulator. `transitions/op` is a count and holds anywhere. 30 samples per case. Raw samples: `event-ring-call-completion/baseline.csv`, `stage-1.csv`, `stage-2.csv`.

## Baseline
`4e1b4b48c`, from `baseline.csv`:

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 30 | 3199 | 3348 | 4209 | 4694 | 4762 | 3498 | 409.8 |
| 1-msg-rtt | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 1-msg-rtt | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 1-msg-rtt | kernel-footprint | bytes | 30 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 16-batch-rtt | ns/op | ns | 30 | 867.2 | 912.1 | 1118 | 1258 | 1270 | 953.4 | 108.2 |
| 16-batch-rtt | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 16-batch-rtt | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 16-batch-rtt | kernel-footprint | bytes | 30 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 32-client-fan-in | ns/op | ns | 30 | 867.2 | 906.2 | 1077 | 1220 | 1223 | 954.3 | 98.4 |
| 32-client-fan-in | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 32-client-fan-in | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-client-fan-in | kernel-footprint | bytes | 30 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |
| 4k-payload-rpc | ns/op | ns | 30 | 9797 | 10203 | 12084 | 16313 | 17500 | 10835 | 1562 |
| 4k-payload-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| 4k-payload-rpc | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 4k-payload-rpc | kernel-footprint | bytes | 30 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 30 | 5898 | 6238 | 7434 | 9520 | 9547 | 6531 | 906.0 |
| irq-wakeup-ack-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 30 | 4308 | 4308 | 4308 | 4308 | 4308 | 4308 | 0 |
| 32-session-lifecycle | ns/op | ns | 30 | 2766 | 2836 | 3337 | 4028 | 4125 | 2986 | 315.0 |
| 32-session-lifecycle | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 32-session-lifecycle | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-session-lifecycle | kernel-footprint | bytes | 30 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |

## Stages

### Stage 1: every call is answered

- Commit: the one that adds this report.
- The user's decision: reserve the slot at Send time. Prediction: None.

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 30 | 3266 | 3316 | 3465 | 3559 | 3570 | 3346 | 85.6 |
| 1-msg-rtt | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 1-msg-rtt | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 1-msg-rtt | kernel-footprint | bytes | 30 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 16-batch-rtt | ns/op | ns | 30 | 894.5 | 914.1 | 981.6 | 1009 | 1012 | 931.8 | 34.8 |
| 16-batch-rtt | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 16-batch-rtt | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 16-batch-rtt | kernel-footprint | bytes | 30 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 32-client-fan-in | ns/op | ns | 30 | 902.3 | 912.1 | 945.7 | 970.9 | 976.6 | 920.6 | 19.2 |
| 32-client-fan-in | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 32-client-fan-in | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-client-fan-in | kernel-footprint | bytes | 30 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |
| 4k-payload-rpc | ns/op | ns | 30 | 9719 | 9937 | 10392 | 10513 | 10531 | 9984 | 230.1 |
| 4k-payload-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| 4k-payload-rpc | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 4k-payload-rpc | kernel-footprint | bytes | 30 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 30 | 6148 | 6242 | 6745 | 7146 | 7266 | 6371 | 271.2 |
| irq-wakeup-ack-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 30 | 4308 | 4308 | 4308 | 4308 | 4308 | 4308 | 0 |
| 32-session-lifecycle | ns/op | ns | 30 | 3453 | 3500 | 3746 | 3800 | 3805 | 3550 | 108.5 |
| 32-session-lifecycle | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 32-session-lifecycle | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-session-lifecycle | kernel-footprint | bytes | 30 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |

Against the baseline:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 3348 | 3316 | 1.01x (within noise) | -0.9% |
| 1-msg-rtt | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 1-msg-rtt | heap-allocs/op | allocs | 0 | 0 | - | - |
| 1-msg-rtt | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| 16-batch-rtt | ns/op | ns | 912.1 | 914.1 | 1.00x (within noise) | +0.2% |
| 16-batch-rtt | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 16-batch-rtt | heap-allocs/op | allocs | 0 | 0 | - | - |
| 16-batch-rtt | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| 32-client-fan-in | ns/op | ns | 906.2 | 912.1 | 0.99x (within noise) | +0.6% |
| 32-client-fan-in | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 32-client-fan-in | heap-allocs/op | allocs | 0 | 0 | - | - |
| 32-client-fan-in | kernel-footprint | bytes | 6784 | 6784 | 1.00x (within noise) | +0.0% |
| 4k-payload-rpc | ns/op | ns | 10203 | 9937 | 1.03x (within noise) | -2.6% |
| 4k-payload-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| 4k-payload-rpc | heap-allocs/op | allocs | 0 | 0 | - | - |
| 4k-payload-rpc | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| irq-wakeup-ack-rpc | ns/op | ns | 6238 | 6242 | 1.00x (within noise) | +0.1% |
| irq-wakeup-ack-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 0 | 0 | - | - |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 4308 | 4308 | 1.00x (within noise) | +0.0% |
| 32-session-lifecycle | ns/op | ns | 2836 | 3500 | 0.81x | +23.4% |
| 32-session-lifecycle | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 32-session-lifecycle | heap-allocs/op | allocs | 0 | 0 | - | - |
| 32-session-lifecycle | kernel-footprint | bytes | 6784 | 6784 | 1.00x (within noise) | +0.0% |

`32-session-lifecycle` is the one case outside the noise. It revokes badged capabilities, and `revoke_handle` now scans every ring's pending replies when it reclaims a quota with nothing left under it, a path that until then touched no ring.

### Stage 2: without the scan at revocation, tried and not kept

- Commit: none, measured on the working tree.
- The user's decision: None yet. Prediction: None.

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 30 | 3352 | 3389 | 3555 | 3619 | 3641 | 3431 | 79.2 |
| 1-msg-rtt | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 1-msg-rtt | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 1-msg-rtt | kernel-footprint | bytes | 30 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 16-batch-rtt | ns/op | ns | 30 | 886.7 | 900.4 | 988.7 | 1060 | 1070 | 921.7 | 46.6 |
| 16-batch-rtt | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 16-batch-rtt | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 16-batch-rtt | kernel-footprint | bytes | 30 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 32-client-fan-in | ns/op | ns | 30 | 886.7 | 902.3 | 934.4 | 949.2 | 949.2 | 908.5 | 17.2 |
| 32-client-fan-in | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 32-client-fan-in | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-client-fan-in | kernel-footprint | bytes | 30 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |
| 4k-payload-rpc | ns/op | ns | 30 | 9906 | 10211 | 10600 | 12079 | 12609 | 10328 | 482.1 |
| 4k-payload-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| 4k-payload-rpc | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 4k-payload-rpc | kernel-footprint | bytes | 30 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 30 | 6281 | 6340 | 6642 | 6804 | 6852 | 6401 | 146.7 |
| irq-wakeup-ack-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 30 | 4308 | 4308 | 4308 | 4308 | 4308 | 4308 | 0 |
| 32-session-lifecycle | ns/op | ns | 30 | 2859 | 2910 | 3062 | 3185 | 3188 | 2946 | 87.2 |
| 32-session-lifecycle | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 32-session-lifecycle | heap-allocs/op | allocs | 30 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-session-lifecycle | kernel-footprint | bytes | 30 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |

Against the baseline:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 3348 | 3389 | 0.99x (within noise) | +1.2% |
| 1-msg-rtt | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 1-msg-rtt | heap-allocs/op | allocs | 0 | 0 | - | - |
| 1-msg-rtt | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| 16-batch-rtt | ns/op | ns | 912.1 | 900.4 | 1.01x (within noise) | -1.3% |
| 16-batch-rtt | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 16-batch-rtt | heap-allocs/op | allocs | 0 | 0 | - | - |
| 16-batch-rtt | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| 32-client-fan-in | ns/op | ns | 906.2 | 902.3 | 1.00x (within noise) | -0.4% |
| 32-client-fan-in | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 32-client-fan-in | heap-allocs/op | allocs | 0 | 0 | - | - |
| 32-client-fan-in | kernel-footprint | bytes | 6784 | 6784 | 1.00x (within noise) | +0.0% |
| 4k-payload-rpc | ns/op | ns | 10203 | 10211 | 1.00x (within noise) | +0.1% |
| 4k-payload-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| 4k-payload-rpc | heap-allocs/op | allocs | 0 | 0 | - | - |
| 4k-payload-rpc | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| irq-wakeup-ack-rpc | ns/op | ns | 6238 | 6340 | 0.98x (within noise) | +1.6% |
| irq-wakeup-ack-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 0 | 0 | - | - |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 4308 | 4308 | 1.00x (within noise) | +0.0% |
| 32-session-lifecycle | ns/op | ns | 2836 | 2910 | 0.97x (within noise) | +2.6% |
| 32-session-lifecycle | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 32-session-lifecycle | heap-allocs/op | allocs | 0 | 0 | - | - |
| 32-session-lifecycle | kernel-footprint | bytes | 6784 | 6784 | 1.00x (within noise) | +0.0% |

Against stage 1:

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 3316 | 3389 | 0.98x (within noise) | +2.2% |
| 1-msg-rtt | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 1-msg-rtt | heap-allocs/op | allocs | 0 | 0 | - | - |
| 1-msg-rtt | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| 16-batch-rtt | ns/op | ns | 914.1 | 900.4 | 1.02x (within noise) | -1.5% |
| 16-batch-rtt | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 16-batch-rtt | heap-allocs/op | allocs | 0 | 0 | - | - |
| 16-batch-rtt | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| 32-client-fan-in | ns/op | ns | 912.1 | 902.3 | 1.01x (within noise) | -1.1% |
| 32-client-fan-in | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 32-client-fan-in | heap-allocs/op | allocs | 0 | 0 | - | - |
| 32-client-fan-in | kernel-footprint | bytes | 6784 | 6784 | 1.00x (within noise) | +0.0% |
| 4k-payload-rpc | ns/op | ns | 9937 | 10211 | 0.97x (within noise) | +2.8% |
| 4k-payload-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| 4k-payload-rpc | heap-allocs/op | allocs | 0 | 0 | - | - |
| 4k-payload-rpc | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| irq-wakeup-ack-rpc | ns/op | ns | 6242 | 6340 | 0.98x (within noise) | +1.6% |
| irq-wakeup-ack-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 0 | 0 | - | - |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 4308 | 4308 | 1.00x (within noise) | +0.0% |
| 32-session-lifecycle | ns/op | ns | 3500 | 2910 | 1.20x | -16.9% |
| 32-session-lifecycle | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 32-session-lifecycle | heap-allocs/op | allocs | 0 | 0 | - | - |
| 32-session-lifecycle | kernel-footprint | bytes | 6784 | 6784 | 1.00x (within noise) | +0.0% |

## Conclusion
As committed (stage 1), five of the six cases are within the noise of the baseline and `32-session-lifecycle` is 23.4% slower, about 660 ns per session: the price of answering a revoked badge's pending calls at the moment of revocation. Stage 2 shows the scan is that price. It was not kept, because the path without it is the common one for a revocation and leaves such a call waiting until the server replies, closes the handle or goes, and `CoroServiceHost` does none of those for a coroutine it destroys on `BadgeRevoked`.

The noise on this emulator is large enough to hide a cost of a few percent, so the price of the extra lock acquisition per run of Sends is still to be measured on hardware. The reply path takes two lock holds per run where it took three.

Candidate for the next stage, not built: let the scan pass over rings that hold no pending reply without taking their locks. It is the user's decision.
