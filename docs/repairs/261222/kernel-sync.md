# kernel-sync outstanding repairs

## 1. A Mutex reserved for a woken waiter stands idle while that waiter's CPU does not run

**Severity**
Low: throughput only, and seen only on the emulator while the host got busier.

**Symptom**
`handlelookup.bench` still has slow rounds in some boots, far fewer and shorter than before the convoy was fixed: in 3 of 21 boots, 62 rounds over 20 ms, median 61 and 55 ms.

**Cause**
Most of that time is emulated CPUs that the host did not run, which no lock can help. The mutex adds to it in one way: once a woken waiter has found the mutex held it claims the next release, and until it takes it everybody else parks. In 3 of the 62 rounds those reservations were over a quarter of the round, up to 71 ms (`docs/perf/261222/mutex-convoy.md`, stage 2). On hardware a CPU does not stop for tens of milliseconds, unless it is itself a virtual one.

**Change**
The user's to decide; none is measured.

- a) Accept it: it is the price of bounding how often a waiter is passed over.
- b) Claim later, after a waiter has been passed over for some time: fewer reservations, a longer worst wait.

**Reference**
The claim is Linux's `MUTEX_FLAG_HANDOFF`, which has the same price on a virtual CPU. From memory, not re-read.

**Acceptance**
For (a), a measurement on hardware with no slow round. For (b), `handlelookup.bench` under a loaded host with reservations no longer a large share of any slow round.
