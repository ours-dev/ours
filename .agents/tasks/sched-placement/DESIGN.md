# sched-placement: place a woken thread near the CPU it was last on

**Date**: 2026-12-24
**Status**: Accepted

## Problem
`Scheduler::Balancer::select_target_cpu()` took the CPU holding the fewest threads, the lowest numbered of equals, whatever the thread had run on: on an idle machine every wake landed on CPU 0, and on a machine with every CPU as busy, too.

## Goals and non-goals
Keep a thread where its cache is warm, and on its node, without leaving a CPU idle while a thread waits. Not: a wake hint for a waker that sleeps at once, tiers for shared caches, or changes to a discipline.

## Design
From the CPU the thread was last on, or the calling CPU for one that never ran:

1. that CPU, if idle;
2. else the first idle CPU of its tiers, nearest first;
3. else the CPU holding the fewest threads, of equals that one and then the nearer, and one of another node only if it holds two fewer.

The counts are read without locks, as before, and `with_target_rq()` checks the answer under the lock. The counterpart is Zircon's `Scheduler::FindTargetCpu()`, which walks the last CPU's `CpuSearchSet`, stops at a candidate that is good enough and crosses a cluster only above a threshold of queue time.

## Alternatives considered
- From the waker's CPU: keeps two threads that hand work to each other near, but crowds a busy waker or the CPU taking an interrupt. Zircon does it only for a synchronous wake.
- Keeping the global minimum and breaking ties by distance: moves a thread across nodes for a difference of one.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Where the search starts | last CPU; waker's CPU | last CPU | None | last CPU, 2026-12-24 |

## Testing and verification
`Balancer.AWokenThread*` in `kernel/tests/balancer_test.cpp`; the two about nodes run on the four-node machine only (`NUMA=1 SMP=8`, a build with `mm_numa`). Not measured: how many wakes move a thread, or what that costs.

## Open questions
- Whether a synchronous wake should be placed from the waker.
