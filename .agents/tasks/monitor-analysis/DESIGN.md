# monitor-analysis: findings from a running kernel's counters, drawn before the charts

**Date**: 2026-12-29
**Status**: Accepted

## Problem
`./ours monitor` draws how fast each counter moves. The reader still has to
spot an optimization: an idle CPU that keeps looking for work, one CPU much
busier than the others, a timer held off, an error that fired. The page is a
chart wall, and the analysis is left to the eye.

## Goals and non-goals
Goals:

- From the samples the monitor already keeps, name the findings a USE reading
  and a comparison across CPUs can support.
- Hand those findings to the page, which draws them before the charts.
- Draw each chart on the time already collected, so a short run fills the plot.
- A modern dashboard page, written in Vue 3, that makes the findings and the
  charts easier to read than the current chart wall.

Non-goals:

- New kernel counters, a thread timeline, run-queue or lock state, real hardware.
- Allocator fast and slow paths: T-0011, those counters are never updated.
- Absolute thresholds for steal cost or timer hold-off, beyond a comparison
  across CPUs.
- Analysis written only in the page.
- A Node or Vite build. `./ours monitor` still serves static files.

## Design
`tools/ours/monitor/analysis.py` is the analysis module. Its interface is
`findings(snapshot) -> list[Finding]`. A finding is `{id, kind, title, detail}`:
`kind` is `error`, `utilization` or `saturation`. The page does not recompute
them.

The snapshot is the one `Monitor.snapshot()` already builds, plus `findings`.
Analysis reads the last 5 points, or every point when fewer exist. A missing
counter, a `None` rate, or a kernel that never offered the counter yields no
finding of that kind.

| id | kind | When it is raised |
|---|---|---|
| `error.arena_exhausted` | error | `object.handle.arena_exhausted` grew in the window |
| `error.timer_program_refused` | error | `timer.queue.program_refused` grew in the window |
| `error.tick_program_refused` | error | `tick.broadcast.program_refused` grew in the window |
| `utilization.busy_imbalance` | utilization | mean busy share of the busiest CPU minus the idlest is at least 30 points |
| `saturation.idle_steal` | saturation | a CPU whose mean busy share is under 5% keeps looking for work while threads wait on another CPU |
| `saturation.steal_cost_skew` | saturation | among CPUs with a steal-cost value, the highest is at least twice the lowest, or the lowest is 0 and the highest is not; and the CPU that pays most spends at least 10 ms a second on it |
| `saturation.timer_hold_skew` | saturation | the same comparison on timer hold-off per pass |
| `saturation.lock_wait` | saturation | all threads together wait for locks at least 50 ms a second |
| `saturation.object_cache_slow` | saturation | under 50% of object allocations take the fast path, with at least 100 a second |
| `saturation.tlb_shootdown` | saturation | waiting for shootdowns takes at least 1% of all CPUs' time |

Steal cost is `schedule.steal_ns` change over `schedule.steal_looks` change on
that CPU. Timer hold-off is `timer.queue.held_off_ns` over
`timer.queue.held_passes`. Errors come first, then utilization, then saturation.

The findings from a machine's live state, and what the page is made of since
2026-12-30, are in `.agents/tasks/monitor-workbench/DESIGN.md`. At first:

The page is Vue 3. `page.html` loads Vue and ECharts from files beside it under
`tools/ours/monitor/`, and `serve.py` serves those files to this host only.
The browser draws; it does not decide findings.

The page order is: findings, CPU busy dials and any totals the kernel has, the
charts that support a finding, then the remaining counters by module. The busy
share is not drawn again as a chart in 调度. The x-axis of a chart is the time
from the first collected point to the last, capped by the history the monitor
keeps.

No kernel change. The guest is still read through QMP.

The HTTP routes, the JSON of `GET /data`, polling, failure modes, and what
the page may compute are `.agents/tasks/monitor-analysis/INTERFACE.md`.

## Alternatives considered
- Prettier charts only, with the analysis left to the reader: the request is
  the analysis.
- Findings computed in `page.html`: the rules would have no host test.
- Flag steal cost or timer hold-off against a fixed nanosecond budget: idle
  and load need different budgets, and a comparison across CPUs does not.
- Keep the hand-drawn SVG page: the reader asked for a modern UI, and Vue
  with ECharts is the shorter way to a dashboard.
- React, or a Vite app: both work, and both add more machinery than this one
  page needs.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| What the page is for | prettier charts / findings that point at optimizations | findings first, charts as evidence | | findings first, 2026-12-29 |
| Where the rules live | `page.html` / `analysis.py` | `analysis.py`, tested on the host | | `analysis.py`, 2026-12-29 |
| How a cost is judged | fixed nanoseconds / skew across CPUs | skew, and any error that moved | | the recommendation, 2026-12-29 |
| What the page is made of | one HTML file / Vue 3 and ECharts as static files / a Node build | Vue 3 and ECharts as static files, served by `./ours monitor` | | the recommendation, 2026-12-29 |
| The data interface | implicit in the current snapshot / a written contract | INTERFACE.md | | accepted 2026-12-29 |

## Testing and verification
Host tests of `findings()` on constructed snapshots: each rule above, a missing
counter, an empty history. `Monitor.snapshot()` includes `findings`. The page
contains a findings region, and the server answers for the Vue and ECharts
files. After the page lands, look at it against a running machine: an idle
guest should raise `saturation.idle_steal`.

Allocator slow-path findings cannot be verified until T-0011.

## Open questions
- None
