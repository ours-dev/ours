# benches-ipc outstanding repairs

## 1. The extended suite in `mode=both` fails on the two-worker fan-in

**Severity**
Low: the two implementations cannot be compared in one run for that case; `mode=event-ring` and `mode=baseline` run.

**Symptom**
`ipc.bench all suite=extended samples=1` ends with `checksum mismatch on 2-worker-mpmc-fan-in: 0x26 vs 0x3`, on one CPU and on four, before and after the send borrow.

**Cause**
Not established.

**Change**
Find which of the two checksums is wrong before changing either.

**Reference**
None, this project's own design.

**Acceptance**
`ipc.bench all suite=extended samples=1` answers `ipc.bench: ok`.
