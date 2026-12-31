# monitor-workbench: land B1 runtime inspection, B2 flame graph profiling, and the four-view UI

**Date**: 2026-12-29
**Status**: Implemented

## Request
Beautify the `./ours monitor` frontend on worktree `feat/monitor-page` as a four-view observability workbench (Vue 3 + ECharts, zero Node build) and integrate live kernel runtime inspection (B1: per-CPU threads, run queues, locks, NUMA nodes & PmZones via QMP + DWARF) plus on-demand sampling flame graphs (B2: user-space `examples/profile` + `prof-fold`), without modifying `kernel/` unless explicitly approved.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Analysis capabilities | Counter-only / B1 / B2 / B1+B2 | B1 + B2 | | B3 (B1 + B2), 2026-12-29 |
| B2 capture boundary | Host-only / Extend user-space `examples/profile` | Extend `examples/profile` | | Option 1, 2026-12-29 |
| Frontend layout | Single scrolling page / Four-view workbench | Four-view workbench | | Morphology A, 2026-12-29 |
| Kernel changes | Never / Only with prior user approval | Prefer host + user-space; ask before touching `kernel/` | | Approved, 2026-12-29 |

## Steps
1. **B1 live kernel runtime backend (test-first).** Add failing tests for `runtime.py`, the 4 runtime findings in `analysis.py`, and `Monitor.snapshot()["runtime"]` in `test_monitor.py`. Implement `runtime.py` (nm + dwarfdump parser and QMP reader), extend `analysis.py`, wire into `serve.py` and `run.py`. Verify unit tests pass and run a live read-only check against the running emulator.
2. **B2 on-demand sampler & flame graph backend (test-first).** Add failing tests for `profiler.py` and profiler HTTP endpoints in `test_monitor.py`. Extend `examples/profile/profile.cpp` with `--seconds`, `--targets`, `--period-us`, and `--exec` (keeping zero-arg `check_profile()` identical; format and clang-tidy via `cpp-write-and-verify`). Implement `profiler.py` and wire endpoints into `serve.py`/`run.py`. Verify unit tests and dev image build.
3. **Four-view workbench frontend.** Split and build `page.html`, `monitor.css`, `monitor.js`, and `flamegraph.js` (Overview & Diagnostics, Runtime Inspector, Flame Graph Profiler, Metrics Explorer) with refined light/dark themes, pause/resume, search/filter, and finding drill-downs. Verify static serving and page tests.
4. **End-to-end live verification and record.** Boot freshly built dev image in `.worktrees/feat-monitor-page`, attach `./ours monitor`, verify all four views in both light and dark themes in a real browser, verify live B1 runtime readout and live B2 on-demand flame graph capture, run `./ours check` and full monitor tests, and write `RESULT.md`.

5. **The page in React (2026-12-30).** Words, states and programs on the server, test-first; the four tabs in `tools/ours/monitor/web`, built into `dist/`; remove the Vue files of step 3; look at each tab in a browser against a running guest.

## Files
The files of step 5 are in DESIGN.md, and replace `page.html`, `monitor.css`, `monitor.js` and `flamegraph.js` below.
- `.agents/tasks/monitor-workbench/DESIGN.md` — design and contracts
- `.agents/tasks/monitor-workbench/PLAN.md` — implementation plan
- `.agents/tasks/monitor-workbench/RESULT.md` — final verification record
- `tools/ours/monitor/runtime.py` — DWARF layout extraction and QMP runtime reader
- `tools/ours/monitor/profiler.py` — on-demand capture, log scan, import, and `prof-fold` flame graph pipeline
- `tools/ours/monitor/analysis.py` — 4 runtime-backed USE findings
- `tools/ours/monitor/serve.py` — runtime snapshot, profiler HTTP endpoints, and allowlisted static assets
- `tools/ours/monitor/run.py` — wire runtime layout and profiler into `./ours monitor`
- `tools/ours/monitor/page.html` — four-view workbench markup
- `tools/ours/monitor/monitor.css` — refined light/dark workbench stylesheet
- `tools/ours/monitor/monitor.js` — Vue 3 workbench application and ECharts components
- `tools/ours/monitor/flamegraph.js` — interactive canvas/SVG flame graph renderer
- `examples/profile/profile.cpp` — on-demand `--seconds`, `--targets`, `--period-us`, and `--exec` modes
- `tools/ours/tests/test_monitor.py` — unit tests for runtime, findings, profiler, and HTTP contracts

## Test plan
- `python3 tools/ours/tests/test_monitor.py`: all existing + new unit tests pass.
- `./ours check`: formatting, clang-tidy, and doc checks pass.
- Dev image build + boot: `shell: profile checks passed` still succeeds, and `profile --seconds 2` dumps valid `PROF1`/`SAMPB` lines that `prof-fold` symbolizes.
- Live `./ours monitor` + browser inspection: all 4 views render cleanly in light and dark themes with zero console errors, live CPU threads/run queues/PmZones match the guest, and clicking capture renders an interactive flame graph.
