# monitor-analysis: land findings, then the page that draws them

**Date**: 2026-12-29
**Status**: Accepted

## Request
Visualize the monitor's current data, and analyse it with USE and a comparison
across CPUs, so an optimization is visible on the page. The page is a Vue 3
dashboard. No new kernel counters, no thread timeline, no Node build.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| What the page is for | prettier charts / findings that point at optimizations | findings first | | findings first, 2026-12-29 |
| Where the rules live | `page.html` / `analysis.py` | `analysis.py` | | `analysis.py`, 2026-12-29 |
| What the page is made of | one HTML file / Vue 3 and ECharts as static files | Vue 3 and ECharts as static files | | the recommendation, 2026-12-29 |

## Steps
1. **Specify the findings.** Failing tests of `analysis.findings` and of
   `snapshot()["findings"]`. Verified by `python3 tools/ours/tests/test_monitor.py`
   failing on the new cases. No production code in this step.
2. **Compute the findings.** `analysis.py` and `snapshot()` make those tests
   pass. Commit with `Ticket: T-0021`.
3. **Draw the findings.** Vendor Vue 3 and ECharts beside the monitor, serve
   those files, and rewrite the page as a Vue dashboard: findings first, charts
   on the collected time, no second busy-share chart. Verified by the page
   test, the monitor tests, and a look at the live page.

## Files
- `.agents/tasks/monitor-analysis/DESIGN.md` — this design
- `.agents/tasks/monitor-analysis/PLAN.md` — this plan
- `tools/ours/tests/test_monitor.py` — findings, snapshot, page region
- `tools/ours/monitor/analysis.py` — the rules
- `tools/ours/monitor/serve.py` — `findings` on the snapshot
- `tools/ours/monitor/page.html` — Vue dashboard, findings first, chart window
- `tools/ours/monitor/vue.global.prod.js` — Vue 3, vendored
- `tools/ours/monitor/echarts.min.js` — ECharts, vendored
- `tools/ours/monitor/serve.py` — static files for the page

## Test plan
`python3 tools/ours/tests/test_monitor.py`: each finding id in DESIGN.md, no
finding when the counter is absent, `snapshot()["findings"]` matches
`analysis.findings`, the served page contains `id="findings"`, and the Vue and
ECharts files are served. Then `./ours monitor` against a running idle guest:
the page shows `saturation.idle_steal`.
