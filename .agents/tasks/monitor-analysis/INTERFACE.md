# monitor-analysis: contract of the monitor's data, HTTP and page

**Date**: 2026-12-29
**Status**: Accepted; changed 2026-12-30 as the next section says

## Changes of 2026-12-30
Schema stays `1`: every field below keeps its name and type, and what follows
was added. Where the rest of this document differs, this section holds.

- **Static files.** `/` (`dist/index.html`), `/app.js`, `/app.css`. The Vue and
  ECharts files are gone.
- **Meanings.** A Counter has `title` and `meaning`, a Derived `label` and
  `meaning`, a Total `meaning`: what to show a reader who does not know the
  kernel's names. `name` and a Derived's `title` stay the keys.
- **`health`.** `{state, headline, areas}`; an area is `{key, title, meaning,
  state, line, findings}`. `key` is `cpu`, `schedule`, `memory`, `cache`,
  `locks`, `messages` or `timer`; `state` is `ok`, `watch`, `bad` or `unknown`.
  The page shows these states and derives none.
- **Finding ids.** The closed set is that of `AREA_OF` in `analysis.py`, which
  also names the area of each.
- **`/run`.** GET: `{now, can_run, programs, runs}`, `runs` by the program's
  name. POST `{program, arguments}`: 202, or 400 for a program that is not
  listed or a line the guest's shell would not take, or 409 while a program
  runs. A console somebody else holds is the `error` of the run. Times are
  seconds by the clock of `now`. The types are `Runs`, `Program` and `Run` in
  `tools/ours/monitor/web/src/api.ts`; what they mean is in the
  monitor-programs DESIGN.
- **`/tasks`.** GET: `{now, queued, pools, running, recent, active, ahead}`, the
  builds and tests of this machine, whether or not the emulator answers. Times
  are seconds by the clock of `now`. The types are `Tasks`, `Pool`, `Job` and
  `Stage` in `tools/ours/monitor/web/src/api.ts`; what they mean is in the
  monitor-tasks DESIGN.
- **`/profile`** and its POST paths are in the monitor-workbench DESIGN, and
  what its `history` says of a sampled program in the monitor-programs DESIGN.
- A POST whose `Origin` is another site is 403.

## Scope
This is the contract among three parties:

1. **ours**, the running kernel in an emulator started by `./ours emu start`.
   It is the data source. The guest runs no code for the monitor.
2. **The monitor backend**, `./ours monitor`: it reads guest memory through
   QMP, samples, computes rates, derived metrics, busy share, totals and
   findings, and serves HTTP on this host.
3. **The frontend**, the Vue 3 dashboard in the browser: it draws what
   `GET /data` returns.

Analysis rules stay in DESIGN.md. This document pins the bytes on the wire
and who may compute what, so a backend agent and a frontend agent can work
from it separately.

The kernel is read as kernel-monitor DESIGN.md already describes: QMP
`memsave`, descriptors, per-CPU counts, halt clocks. No new kernel counter
and no guest HTTP API.

## Parties and ownership
| Party | Owns | Hands on |
|---|---|---|
| ours | counter values, halt clocks, CPU count of the machine | guest memory, through the QMP socket of `./ours emu start` |
| backend | sampling, rates, derived metrics, busy share, totals, findings, HTTP, static files | `GET /data` JSON, `GET /` and the vendored scripts |
| frontend | drawing, folding past 8 CPUs, quiet charts, layout, polling, error banners | pixels in the browser |

The backend is the only reader of ours. The frontend talks only to the
monitor's HTTP server.

## Data source: ours to the backend
`./ours monitor [NAME] [--port N] [--interval SECONDS]` attaches to an
emulator of `./ours emu list`. Without a name, the only emulator of this
tree. The emulator record holds `qmp`, `smp` and `image`.

- CPU count `cpus` is the emulator's `smp`.
- The kernel ELF is the one `<image>.debug.json` names. Layout comes from
  its symbols, as `model.parse_symbols` already does.
- A reading is QMP `memsave` of guest virtual memory. The QMP connection is
  held for one sample or one halt look, then closed, so `emu add-disk` can
  use the socket.
- Sample interval defaults to 1.0 s and is at least 0.1 s. Halt looks run
  every 20 ms. History defaults to 120 points.
- The first successful sample is a baseline and yields no point. A point
  needs two samples. A growing count that fell has no rate: that CPU's
  value is JSON `null`.
- A failed reading (`OSError`, `ValueError`, `QmpError`, `model.Mismatch`,
  `model.NotReady`) sets `error` to the exception text, drops the reader
  and the previous sample, and keeps the points already taken. After the
  machine can be read again, the next successful sample is a new baseline,
  so no rate spans the gap. `times` may then jump by more than one interval.

The frontend never sees QMP, symbols or raw counts.

## HTTP
The server binds `127.0.0.1` only. `--port` chooses the port; the default is
any free port. `./ours monitor` prints
`http://127.0.0.1:<port>/`. The page uses same-origin relative URLs.

Only `GET` is defined. Any other method keeps the standard library's 501.
The request path is matched exactly: a query string or a trailing slash is
a different path and is 404. There is no directory listing and no path that
walks out of `tools/ours/monitor/`.

Every successful response sets `Content-Length` and `Cache-Control: no-store`.
Unknown paths are 404.

| Method | Path | Status | Content-Type | Body |
|---|---|---|---|---|
| GET | `/` | 200 | `text/html; charset=utf-8` | `page.html` |
| GET | `/data` | 200 | `application/json` | `Monitor.snapshot()` as JSON |
| GET | `/vue.global.prod.js` | 200 | `text/javascript; charset=utf-8` | Vue 3 global production build |
| GET | `/echarts.min.js` | 200 | `text/javascript; charset=utf-8` | ECharts minified build |

`GET /data` is 200 whenever the monitor process is answering, including when
`error` is set and when no point exists yet. The JSON is UTF-8, with `null`
for Python `None`, `true`/`false` for booleans, and no `NaN` or `Infinity`.
`json.dumps(..., allow_nan=False)` is the encoder.

`page.html` loads the two scripts with classic tags, Vue first:

```html
<script src="/vue.global.prod.js"></script>
<script src="/echarts.min.js"></script>
```

Vue 3 exposes the global `Vue`. ECharts exposes the global `echarts`. There
is no Node build and no CDN. The served page contains `id="findings"` and
`<title>ours monitor</title>`. The document language is `zh-CN`. Finding
`title` and `detail` strings are Chinese, as `analysis.py` already writes
them; the page shows them as given.

Vendored file names are those in PLAN.md. Patch versions are a vendoring
detail, as long as those two globals exist.

## `GET /data`
The body is one JSON object. Every top-level field below is always present.
A reader of this schema ignores unknown fields. Field order is not part of
the contract.

`schema` is the integer `1`. A page that sees any other number shows that
the page and the monitor disagree, and does not draw that body. A missing
`schema` is read as `1`, so a snapshot built for `analysis.findings` stays
usable.

### Top-level fields
| Field | Type | Meaning |
|---|---|---|
| `schema` | integer | `1` |
| `cpus` | integer | CPU count of the machine, at least 1 once a machine is attached |
| `interval` | number | seconds between samples; the page's poll period |
| `history` | integer | most points kept; default 120 |
| `error` | string or `null` | `null` while the last reading succeeded; otherwise the failure text |
| `counters` | array of Counter | descriptors of this kernel, in descriptor order; `[]` before the first successful sample |
| `derived` | array of Derived | metrics this kernel can offer, in catalogue order; `[]` when none |
| `times` | array of number | host `time.monotonic()` midpoint of each kept sample, oldest first |
| `points` | array | `[t][counter][cpu]` aligned with `times` and `counters` |
| `derived_points` | array | `[t][metric][...]` aligned with `times` and `derived` |
| `busy` | array | `[t][cpu]` aligned with `times` |
| `totals` | array of Total | machine-wide rates the kernel counts, in catalogue `TOTALS` order |
| `findings` | array of Finding | `analysis.findings` of this snapshot |

Alignment, once points exist:

- `len(times) == len(points) == len(derived_points) == len(busy)`
- `len(times) <= history`
- `len(points[t]) == len(counters)`
- `len(points[t][c]) == cpus`
- `len(derived_points[t]) == len(derived)`
- `len(busy[t]) == cpus`
- each `totals[i].values` has length `len(times)`

`times` are monotonic host seconds, not Unix time and not guest time. The
page treats them as relative: the x-axis runs from the first kept time to
the last.

### Counter
| Field | Type | Meaning |
|---|---|---|
| `name` | string | dotted counter name, unique in the array |
| `module` | string | one of `调度`, `内存`, `对象与端口`, `定时器与中断`, `系统调用`, `同步`, `其他` |
| `rate` | boolean | `true` when the point holds a change per second; `false` when it holds the count itself |
| `fold` | string | `sum`, `min` or `max`: how CPUs combine when the page folds them |

`points[t][c][cpu]` is a JSON number, or `null` when a rate is missing
because the count fell. A rate is a change per second of host time. A
non-rate value is the count read on that sample.

### Derived
| Field | Type | Meaning |
|---|---|---|
| `title` | string | catalogue title, unique in the array; also the chart key |
| `module` | string | same set as Counter `module` |
| `unit` | string | `个`, `ns` or `%` |
| `per_cpu` | boolean | `true`: one value a CPU; `false`: one value for the machine |

When `per_cpu` is `true`, `derived_points[t][m]` has length `cpus`. When it
is `false`, the length is 1. A ratio with a zero denominator, or with a
count that fell, is `null` for that CPU. A live count is an integer: created
less destroyed, over all CPUs.

The catalogue titles, in order, are:

- `每次偷任务查找拉到的线程` (`个`, per CPU)
- `每次偷任务查找耗时` (`ns`, per CPU)
- `本地节点命中率` (`%`, per CPU)
- `存活进程` (`个`, machine)
- `存活线程对象` (`个`, machine)
- `存活 VMO` (`个`, machine)
- `存活 VMA` (`个`, machine)
- `定时器每次推迟时长` (`ns`, per CPU)

A kernel that lacks a metric's counters omits that metric. The page draws
whatever `derived` lists.

### Busy
`busy[t][cpu]` is a percent from 0 to 100, or `null` when that interval had
no halt look. It is the share of looks since the previous sample that found
the CPU running. Chart key: `busy`. Unit: `%`.

### Total
| Field | Type | Meaning |
|---|---|---|
| `title` | string | `系统调用`, `上下文切换`, `中断` or `缺页` |
| `values` | array of number or `null` | sum of that counter's per-CPU rates at each kept time |

A total is present only when this kernel has the counter. A time in which
any CPU has no rate has `null` for that total. Unit of the latest value:
per second.

### Finding
A finding is exactly:

| Field | Type | Meaning |
|---|---|---|
| `id` | string | one of the closed set below |
| `kind` | string | `error`, `utilization` or `saturation` |
| `title` | string | short heading for the page |
| `detail` | string | one sentence of evidence |

The closed set of ids, and the kind of each:

| id | kind |
|---|---|
| `error.arena_exhausted` | error |
| `error.timer_program_refused` | error |
| `error.tick_program_refused` | error |
| `utilization.busy_imbalance` | utilization |
| `saturation.idle_steal` | saturation |
| `saturation.steal_cost_skew` | saturation |
| `saturation.timer_hold_skew` | saturation |

When each id is raised is DESIGN.md. At most one finding of each id.
Order: every `error`, then every `utilization`, then every `saturation`.
Within errors, the order of the table. An empty history yields `[]`. A
missing counter, a `null` rate, or a kernel that never offered the counter
yields no finding of that kind. Findings are computed from the points still
kept, including when `error` is set.

The page uses `id` to place supporting charts. It does not recompute the
rule. Supporting charts, for layout only:

| id | chart keys |
|---|---|
| `error.arena_exhausted` | `object.handle.arena_exhausted` |
| `error.timer_program_refused` | `timer.queue.program_refused` |
| `error.tick_program_refused` | `tick.broadcast.program_refused` |
| `utilization.busy_imbalance` | `busy` |
| `saturation.idle_steal` | `busy`, `schedule.steal_looks` |
| `saturation.steal_cost_skew` | `每次偷任务查找耗时` |
| `saturation.timer_hold_skew` | `定时器每次推迟时长` |

A key whose counter or metric is absent is skipped. `busy` is already on
the dials; the supporting-chart row still names it so the imbalance and
idle-steal findings sit next to that evidence. The busy share is not drawn
again as a chart in `调度`.

### Example
A 2-CPU snapshot after the second sample, one rate counter, no derived
metric, no finding:

```json
{
  "schema": 1,
  "cpus": 2,
  "interval": 1.0,
  "history": 120,
  "error": null,
  "counters": [
    {"name": "schedule.steals", "module": "调度", "rate": true, "fold": "sum"}
  ],
  "derived": [],
  "times": [100.5],
  "points": [[[2.0, 1.0]]],
  "derived_points": [[]],
  "busy": [[75.0, 0.0]],
  "totals": [],
  "findings": []
}
```

## Polling
The page fetches `GET /data` with `cache: "no-store"`. After each attempt it
waits `interval` seconds from the last body it parsed, or 1 second when it
has none. It keeps polling after every failure below.

The page holds the last body it parsed and the last drawing.

## Failure modes
| What happened | `GET /data` | Page |
|---|---|---|
| Monitor just started, first sample not yet a point | 200, `times` is `[]`, `findings` is `[]`, `error` is `null` | wait for the second reading; no charts yet |
| First sample succeeded, second not yet taken | 200, `counters` filled, `times` still `[]` | same wait |
| Kernel not ready, or QMP unreadable, and no point yet | 200, `error` a string, empty history | show `读不到虚拟机：` and the `error` text |
| A later reading failed | 200, `error` a string, earlier points kept, findings of those points | banner: reading stopped, charts are the last data; keep polling |
| Reading recovered | 200, `error` is `null`; a gap may appear in `times` | clear the banner; break a line where consecutive times differ by more than `3 * interval` |
| Monitor process ended, or `GET /data` is not 200 JSON | connection error or non-200 | `监视器进程已结束`; keep the last drawing; keep polling the same origin |
| `schema` is present and is not `1` | 200 | say the page and the monitor disagree; do not draw that body |
| Static file missing | 404 | the dashboard cannot start; backend must serve the four paths |

`error` is an opaque string. The page prefixes it and does not parse it.

While `times` is empty, `totals` is `[]` or holds titles whose `values` are
`[]`. The page draws totals only when a point exists.

## What the frontend may compute
The page may:

- Draw dials, totals, findings and charts with Vue and ECharts.
- Choose the x-axis as the time from the first kept point to the last.
- Fold CPUs when `cpus > 8`: one series, using Counter `fold` (`sum` of
  known values, `max` of known values, `min` of known non-zero values) or,
  for a per-CPU derived metric, the mean of known values. The tooltip still
  names each CPU. At 8 CPUs or fewer, one series a CPU, colours in CPU
  order.
- Treat a chart as quiet with the current page rules: a derived per-CPU
  metric whose every value is `null`; a rate counter whose every value is
  `null` or 0; a non-rate counter whose every value equals the first point.
  A machine-wide live count stays visible while it stands still. Quiet
  titles go in the folded list of unchanged metrics.
- Format numbers for display, including the last known non-null value of a
  ratio.
- Break a line on `null` and on a time gap greater than `3 * interval`.
- Lay out findings first, then busy dials and totals, then the supporting
  charts of the findings that are present, then the remaining counters by
  module. Module order: `调度`, `内存`, `对象与端口`, `定时器与中断`,
  `系统调用`, `同步`, `其他`.
- Show `title` and `detail` of each finding as given.

The page must not:

- Decide findings, or apply the USE or skew rules.
- Compute a rate from counts, a derived metric from counters, a busy share
  from halt clocks, or a total from per-CPU rates.
- Invent a finding id, or drop a finding the body lists.
- Read QMP or any URL other than the four paths above.

## Compatibility
These top-level fields stay, with the types and shapes above: `cpus`,
`interval`, `history`, `error`, `counters`, `derived`, `times`, `points`,
`derived_points`, `busy`, `totals`, `findings`. Counter objects keep
`name`, `module`, `rate`, `fold`. Derived objects keep `title`, `module`,
`unit`, `per_cpu`. Finding objects keep `id`, `kind`, `title`, `detail`.

The one addition on the wire is `schema`. Host tests that compare
`GET /data` with `Monitor.snapshot()` still hold when both include it.
`analysis.findings` ignores `schema` and any other extra field.

Current tests of findings, of `snapshot()["findings"]`, of the page title
and of `id="findings"` stay meaningful. Serving the Vue and ECharts files
is what PLAN.md already asks the page step to add.

A later schema increments the integer and records the change here. Schema
`1` is this document.

## Versioning
`schema` is the marker. Backend and frontend of this task both speak `1`.

## Open questions
- Accepting this Proposed contract, including `schema: 1` and the
  supporting-chart table used only for layout, before backend and frontend
  agents start.
