# monitor-workbench: live kernel runtime inspection, on-demand flame graphs, and a page in four tabs

**Date**: 2026-12-29
**Status**: Implemented

## Problem
`./ours monitor` (from `monitor-analysis`, `T-0021`) draws counter trends and seven USE/skew findings over a single scrolling page. When a finding fires—such as busy imbalance, idle steal, or rising faults—the reader still cannot tell from the monitor:

- which thread is actually running on each CPU, how deep each run queue is, which lock is held, or whether a thread has a structural anomaly;
- how full each NUMA node and physical memory `PmZone` is against its `min`/`low`/`high` watermarks;
- where hot CPU time is actually spent in call stacks (a flame graph).

The single vertical chart wall also makes it hard to focus on one diagnostic question at a time without pausing, filtering, or jumping directly from a finding to its evidence.

## Goals and non-goals
Goals:

- **B1 — Zero-intrusion live kernel runtime inspection (`runtime.py`)**: read per-CPU `Scheduler` + current `Thread` (Fair/Deadline queue depth, load/utilization, lock holders, kernel stack usage, structural alarms) and `PmNode` + `PmZone` capacity/watermarks via QMP `memsave`, using link symbols (`llvm-nm`) and DWARF struct/enum layouts (`dwarfdump` / `llvm-dwarfdump`) extracted once from `vmours` at startup. No guest halting, no gdbstub, no kernel changes.
- **B1 findings (`analysis.py`)**: add four runtime-backed USE findings (`error.thread_alarm`, `error.zone_below_min`, `saturation.zone_below_low`, `saturation.runqueue_backlog`), degrading cleanly to no findings when runtime data is absent.
- **B2 — On-demand sampling flame graph (`examples/profile` + `profiler.py`)**: extend user-space `examples/profile` with non-intrusive passive sampling (`--seconds N`, `--targets`, `--period-us`) and targeted workload execution (`--exec <program> [args...]`) while preserving zero-argument `check_profile()` compatibility; add host capture over the emulator's console FIFO (honoring `console.lock`), latest-log scan, local `.folded`/raw dump import, `prof-fold` symbolization, capture history, and interactive flame graph + hot functions tables.
- **A page anyone can read**: four tabs (总览, CPU 与内存, 火焰图, 全部指标) in light and dark, in plain words, for someone who does not know the kernel. It says first whether anything is slow, then where, then shows the numbers. It can run a program in the guest and compare the numbers while it runs with those before.

Non-goals:

- Modifying `kernel/` code (no new kernel counters, structs, or syscalls; any future kernel change requires explicit user approval and user-first design under `docs/goals.md`).
- Historical per-thread scheduling timelines (trace ring buffers).
- Halting QEMU or attaching gdbstub for live reads.
- Needing Node to run `./ours monitor`, or any external CDN. Node is needed only to change the page.

## Design

### Ownership and boundaries
- **ours (guest)**: runs untouched for counters and B1 runtime inspection; for B2 on-demand capture, user-space `/boot/bin/profile` calls existing `sampler_create/_start/_stop/_read` syscalls and prints `PROFP`/`PROF1`/`SAMPB` lines to the serial console.
- **Backend (`tools/ours/monitor/`)**:
  - `model.py`: unchanged counter & `HALT_CLOCK` QMP reader.
  - `runtime.py`: extracts `RuntimeSymbols` (`llvm-nm`) and `DwarfLayout` (`dwarfdump`/`llvm-dwarfdump`) once at startup; `RuntimeReader.sample(read)` reads per-CPU `Scheduler`, current `Thread`, `NODES`, and `PmZone::TABLE` with `gktl::Canary` verification. Degrades cleanly to `{"available": false, "reason": ...}` if DWARF tools or debug info are unavailable.
  - `analysis.py`: keeps all 7 counter USE/skew rules and adds 4 runtime-backed rules, ordered `error` -> `utilization` -> `saturation`.
  - `profiler.py`: manages single-flight capture state (`idle` / `capturing` / `folding` / `ready` / `error`), console FIFO locking (`<console>.lock`, matching `tools/ours/emu/attach.py`), serial log slicing, `prof-fold` invocation, folded stack tree & hot-function Top-N aggregation, and a 10-entry capture history.
  - `console.py`: the emulator's serial line. One user at a time, by the lock `./ours emu console` takes too; both the profiler and the runner type through it.
  - `programs.py`: the programs of the guest the page may start, a fixed list. The request names one of them and never a line to type. A program is typed again each time it ends until the seconds asked for are over.
  - `explain.py`: a title and a sentence for every counter and metric. A test fails when the kernel has a counter without one.
  - `health.py`: a sentence and a state for each of seven parts of the kernel. A state comes from the findings of `analysis.py` alone: an error is `bad`, a saturation `watch`.
  - `serve.py`: `/`, `/app.js`, `/app.css`, `/data`, `/profile*`, `/run`. A POST whose `Origin` is not this page is refused, since `/run` and `/profile/capture` type at the guest.
- **Frontend (`tools/ours/monitor/web/`)**: React and TypeScript, built by Vite into `tools/ours/monitor/dist/`, which is checked in. It draws; it decides no finding.
  - `pages/` one file a tab, `charts/` the dial, the sparkline and the line chart (ECharts), `flame/` the flame graph, `lib/` what has no markup and is tested with `node --test`.
  - Colours are variables of `styles.css`, one set for each theme. The series colours keep one order everywhere, so that neighbours stay apart for a colour-blind reader too.

### B1 runtime decoding invariants
- Every kernel object read from live guest memory without stopping CPUs (`Scheduler`, `Thread`, `PmNode`, `PmZone`) is validated by its `gktl::Canary` magic (`gktl::magic(type_name)`).
- A zero `Scheduler` canary with null `CpuLocal::Current<Thread*>` marks an offline CPU (matching `lldb_ours.py`), not an error.
- Because `CpuLocal::Current<Thread*>` and `Scheduler::m_curr_thread` update independently during a context switch, a mismatch is surfaced as a transient note (`curr_mismatch`) on the Runtime view rather than raising a fatal `error.thread_alarm`.
- Structural thread alarms (`Parked` with null `waitqueue`, non-idle runnable thread with zero Fair weight or Deadline utilization, non-Running thread with `sp` outside kernel stack bounds, or `Scheduler::m_which_cpu != cpu`) raise `error.thread_alarm`.

### B2 profiler state machine and safety
- Capture states: `idle` -> `capturing` -> `folding` -> `ready` (or `error`). Concurrent capture requests return HTTP 409.
- Console commands written to the FIFO are strictly constructed from validated modes (`watch`, `demo`, `exec`), integer durations (`1..30` s), allowlisted targets (`both`, `kernel`, `user`), and safe executable tokens (`[A-Za-z0-9._/-]+`), never arbitrary shell text.
- `examples/profile` with zero arguments executes the exact original self-check (`kernel_work` + `user_work` + `--worker`) and exit-code assertions so `shell`'s `check_profile()` stays intact.

### What each tab answers
| Tab | Question | How |
|---|---|---|
| 总览 | Is anything slow, and where? | a verdict in one sentence, a dial a CPU, four totals, a program to run with before and after, seven parts each with a state |
| CPU 与内存 | What is each CPU doing, and where is the memory? | the running thread and queue of each CPU, physical memory by use and by zone, live object counts |
| 火焰图 | Which functions take the time? | a capture of now, of one program, or a demonstration; programs by name, runs of one program added up |
| 全部指标 | What is the number of X? | every metric with its meaning, by module and by search; those that did not move are folded away |

A figure is shown with what it can bear: a ratio whose denominator is 0 now shows its last value and its age, and a capture with under 100 samples outside idle says so and names no hottest function.

## Alternatives considered
- **Using `lldb` / gdbstub to read runtime state**: halts the guest on every sample and requires `--debug` boot mode; QMP `memsave` + DWARF works against any `./ours emu start` guest with zero halting.
- **Hardcoding C++ struct offsets in Python**: silently breaks whenever a field is added or reordered in `Thread`, `Scheduler`, or `PmZone`; extracting offsets from `vmours` DWARF at startup stays in lockstep with the booted image and degrades cleanly when stripped.
- **Host-side register sampling over QMP `human-monitor-command`**: cannot unwind stacks reliably without halting and duplicates the kernel's CFI unwinder (`kernel/lib/sampler` + `prof-fold`), which already resolves both kernel and user stacks.
- **Vue from static files, without a build**: what the page was until 2026-12-30. `monitor.css`, `monitor.js`, `page.html` and `components.js` had grown to 400 KB in four files with no types and no tests of their own.
- **Building `dist/` when `./ours monitor` starts**: every machine that runs the monitor would need Node and the network once. `dist/` is checked in instead, and a test compares the hashes it was built from with the sources.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| System analysis scope | Counter rules only / Deeper kernel profiling & runtime state | Live runtime state (B1) + Sampling flame graph (B2) | | B3 (B1 + B2), 2026-12-29 |
| Flame graph capture boundary | Host-only demo & import / Lightweight user-space `examples/profile` on-demand mode | Extend user-space `examples/profile` (no `kernel/` change) | | Option 1 (user-space only; kernel changes require prior approval), 2026-12-29 |
| Frontend organization | Single scrolling page / Multi-view workbench | Four-view workbench (Vue 3 + ECharts, no Node build) | | Morphology A (four-view workbench), 2026-12-29 |
| What the page is written in | Vue without a build / React with Vite | React with Vite, all four tabs | | React and Vite, 2026-12-30 |
| How the old page is carried over | Move it as it is, then restyle / A new page | Move first | | A new page, the old one not to be followed, 2026-12-30 |

## Testing and verification
- Host unit tests (`python3 tools/ours/tests/test_monitor.py`):
  - `runtime.py`: symbol parsing, DWARF layout/enum/typedef parsing, graceful degradation on missing symbols/DWARF, `RuntimeReader` decoding of online/offline CPUs, Fair & Deadline threads, lock holders, stack bounds, structural alarms, `PmNode`/`PmZone` watermarks, and canary rejection.
  - `analysis.py`: all 4 new runtime findings, severity ordering, and clean no-op when runtime data is absent.
  - `profiler.py`: folded stack parsing, flame graph tree & Top-N Self/Total aggregation, console command validation, log dump extraction, `prof-fold` integration, import endpoint, and single-flight conflict handling.
  - `serve.py`: backward compatibility of `GET /data` (`schema: 1`), allowlisted static assets, 404 rejection of unknown/traversal paths, and profiler REST endpoints.
- `test_monitor_page.py`: the words for every counter and metric, the state of each part, the programs the page may run, program names in the flame graph, and `dist/` built from the sources there are.
- `npm test` in `tools/ours/monitor/web`: folding CPUs, before and after a run, formats, the flame graph's layout.
- Guest build & boot verification (`./ours check`, `./ours build`, dev image boot with `check_profile()` passing).
- Live end-to-end browser verification against a freshly booted dev emulator: inspect all 4 views in light and dark themes, verify live B1 thread/queue/zone readout, trigger real on-demand B2 flame graph capture (passive and workload), and confirm zero console errors.

## Open questions
- None
