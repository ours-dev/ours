# sched-idle-checker: a periodic check for a CPU left idle beside a waiting thread

**Date**: 2026-12-27

## Delivered
On `feat/sched-idle-checker`, not merged and not pushed. `schedcheck on|off|status` on the kernel shell, off at boot.

| Commit | What |
|---|---|
| `d7b9cf4b3` | design and plan |
| `d5ee5409d` | `task::CountLog`, a log of a run queue's thread count |
| `1d61514af` | `Scheduler::watch_count()` |
| `ffbeaa250` | `Scheduler::waiter_for()`, sharing the steal's movable test |
| `8c7f64122` | `sched_checker::Evidence`, the verdict on one suspect |
| `00dc40ad3` | the checker: timer, suspects, counters |
| `117643f8a` | the `schedcheck` command |
| `99e220e17` | the cross-node kernel case |

## Verification

### Expected on two nodes, written before the run
Machine: `--numa 2`, CPU 1 alone on node 1, the others on node 0. Steal thresholds: 2 runnable threads on the same node, 3 across nodes. Spinners start on CPU 1 and may also run on CPU 2, which is idle.

| Case | Expected | Tolerance |
|---|---|---|
| stealing on, 2 spinners | one suspect each look, allowed by policy, none missed | of 5 suspects at least 4 allowed (another thread may run on CPU 2 inside a window), missed exactly 0 |
| stealing on, 3 spinners | CPU 2 takes one, nothing confirmed | missed and allowed exactly 0 |
| stealing off, 2 spinners | allowed by policy | missed exactly 0 |

### Measured
`SchedChecker.*` on that machine; the counts are the cases' own log lines.

| Case | Looks | Suspects | Dismissed | Missed | Allowed by policy |
|---|---|---|---|---|---|
| stealing on, 2 spinners | 5 | 5 | 0 or 1 | 0 | 5 or 4 |
| stealing on, 3 spinners | 3 | 0 | 0 | 0 | 0 |
| stealing off, 2 spinners | 1 | 1 | 0 | 0 | 1 |

All within the expected ranges. The two-spinner cross-node case ran 14 times and passed each time. One dismissal was traced with a temporary print: the idle CPU's highest count was 1, and the last thread to arrive on it was `page-aging`, node 0's ageing thread, which runs every 5 s. The dismissal is correct.

### Whole test run
- `./ours test --numa 2 --all`: both images boot, 244 host tests pass, kernel tests 326 passed, 1 failed, 3 skipped. The failure is `Balancer.AWokenThreadTakesAnIdleCpuOfItsNodeBeforeAnother`, which fails the same way on the baseline `dd7da751e` (T-0016).
- One node: each commit passed `./ours commit`. The cross-node case skips there.

### Not measured
Real hardware: only QEMU. A long run with `schedcheck on` under mixed load. The lines `schedcheck status` prints for each logged change: the only finding shown had none.

## Deviations from the design
- One watch per CPU; a second is refused, and the suspects of one look share a log.
- `waiter_for()` is a member, `Scheduler::of(victim).waiter_for(thief)`, and returns a copy (name and count), not a thread.
- A re-place is left out of the record as a pair: the `Save` dequeue and the `Restore` enqueue.
- "Holds at least `min_runnable`" is judged by the lowest count in the window.
- Counters and the latest finding accumulate from boot; turning the checker off and on keeps them.
- `CountLog` can be copied, for `status`; `ktl::Name`'s copy assignment is `noexcept`.
- `schedcheck` takes bare verbs, where the other commands take `verb=`.
- A cross-node kernel case was added in the last step.
- `./ours test --numa 2` does not pass whole (T-0016).

## Found along the way
| Ticket | Problem |
|---|---|
| T-0007 | `./ours worktree --help` takes `--help` as a branch name |
| T-0012 | the `lockup` command's comment and the verify skill quote a syntax the shell rejects |
| T-0016 | the `Balancer` case above fails on `--numa 2` |

T-0005 (`FairRunQueue::m_num_queued` leaks) does not reach the count the checker records.

## Not done
The open questions of `DESIGN.md`: Deadline balancing not compared with the four bugs; with `sched_delay_dequeue` on a blocked thread leaves the count late; a movable thread past `MAX_SCAN` is not seen.
